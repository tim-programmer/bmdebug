// Programs the flash of an ESP32-C6, which overwrites what is in there.
// Usage: esp_flash_test ELF ROUTINES.FLM FOLDER, with the ELF of poc/espidf in its build folder, and a folder for copies of that
#include "probe/connection.h"
#include "probe/elf_symbols.h"
#include "probe/esp_image.h"
#include "probe/live_sampler.h"
#include "probe/log.h"
#include "probe/variables.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>

using namespace probe;
using State = RunControl::State;
using Reason = RunControl::Reason;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(x) \
    do { \
        const bool good = bool(x); \
        std::printf("%s  %s\n", good ? "ok  " : "FAIL", #x); \
        failures += !good; \
    } while (0)

static void pause(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

static std::string problem(const std::function<void()> &f)
{
    try {
        f();
    } catch (const std::exception &e) {
        return e.what();
    }
    return {};
}

static void change(const fs::path &file, size_t at)
{
    std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
    f.seekg(std::streamoff(at));
    const char c = char(f.get() ^ 1);
    f.seekp(std::streamoff(at));
    f.put(c);
}

int main(int argc, char **argv)
{
    if (argc < 4)
        return 2;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const std::string elf = argv[1];
    try {
        // What can be wrong with the files. None of this needs the chip.
        const fs::path copy = fs::path(argv[3]) / "esp-copy";
        const auto fresh = [&] {
            fs::remove_all(copy);
            for (const char *name : {"flasher_args.json", "espidf.elf", "espidf.bin", "bootloader/bootloader.bin", "partition_table/partition-table.bin"}) {
                fs::create_directories((copy / name).parent_path());
                fs::copy_file(fs::path(elf).parent_path() / name, copy / name);
            }
        };
        const auto said = [&](const char *text) {
            const std::string p = problem([&] { imageToProgram((copy / "espidf.elf").string()); });
            std::printf("      \"%s\"\n", p.c_str());
            return p.find(text) != std::string::npos;
        };
        fresh();
        const ProgramImage image = imageToProgram((copy / "espidf.elf").string());
        CHECK(image.segments.size() == 3 && image.chip == "ESP32-C6" && image.segments[2].address == kEspFlash + 0x10000 && image.main);
        change(copy / "espidf.bin", 0x1000);
        CHECK(said("made from this ELF"));
        fresh();
        fs::resize_file(copy / "espidf.bin", 100000);
        CHECK(said("espidf.bin is damaged"));
        fs::remove(copy / "espidf.bin");
        CHECK(said("cannot read espidf.bin"));
        fs::remove(copy / "flasher_args.json");
        CHECK(said("flasher_args.json"));
        fs::remove_all(copy);

        std::ifstream file(argv[2], std::ios::binary);
        const Bytes flm((std::istreambuf_iterator<char>(file)), {});
        FlashAlgorithm routines = readFlashAlgorithm(flm);
        routines.ramStart = 0x40800000;
        routines.ramSize = 0x10000;
        const auto variables = readVariables(elf);
        const auto find = [&](const char *name) { return variables.at(name).address; };
        uint32_t step = 0;
        for (const auto &f : readFunctions(elf))
            if (f.name == "step")
                step = f.address;
        const uint32_t counter = find("g_counter"), slow = find("g_slow"), crash = find("g_crash");

        Endpoint e;
        e.kind = Endpoint::Kind::EspJtag;
        e.swdHz = 16'000'000;
        {
            const auto c = connect(e);
            Memory &m = c->memory();
            RunControl &core = c->core();
            const auto counts = [&] {
                const uint32_t a = m.read32(counter);
                pause(100);
                const uint32_t n = m.read32(counter) - a;
                return n > 80 && n < 130;
            };
            const auto halts = [&](int ms) {
                for (int i = 0; i < ms / 2 && core.state() != State::Halted; i++)
                    pause(2);
                return core.state() == State::Halted;
            };
            ProgramProgress progress;
            auto began = std::chrono::steady_clock::now();
            const auto took = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(); };
            auto r = programTarget(m, core, {&routines, 1}, image, AfterProgram::StopAtMain, progress);
            std::printf("      %u bytes, %u of %u sectors written in %.1f s\n", r.bytes, r.written, r.sectors, took());
            CHECK(!r.mainAfter && core.state() == State::Halted && core.pc() == image.main);
            core.resume();
            pause(300);
            CHECK(core.state() == State::Running && counts() && m.read32(slow) > 0);

            began = std::chrono::steady_clock::now();
            r = programTarget(m, core, {&routines, 1}, image, AfterProgram::Run, progress);
            std::printf("      the same again: %u sectors written in %.1f s\n", r.written, took());
            pause(600);
            CHECK(r.written == 0 && core.state() == State::Running && counts());

            // One sector of the constants differs, and is put right.
            auto changed = image;
            changed.segments[2].data[0x3000] ^= 0xFF;
            r = programTarget(m, core, {&routines, 1}, changed, AfterProgram::Halt, progress);
            CHECK(r.written == 1);
            r = programTarget(m, core, {&routines, 1}, image, AfterProgram::Run, progress);
            pause(600);
            CHECK(r.written == 1 && core.state() == State::Running && counts());

            // Breakpoints in flash and in the program's tasks.
            core.setBreakpoint(step);
            CHECK(halts(100) && core.pc() == step && core.reason() == Reason::Breakpoint);
            core.clearBreakpoint(step);
            core.resume();
            CHECK(counts());

            // A crash halts the program where it happened, and its reason gets into the log.
            takeLog();
            m.write32(crash, 1);
            CHECK(halts(3000));
            std::string told;
            for (const auto &entry : takeLog())
                if (entry.problem)
                    told += entry.text;
            std::printf("      at 0x%08x: \"%s\"\n", core.pc(), told.c_str());
            CHECK(told.find("abort()") != std::string::npos);
            core.reset(false);
            pause(800);
            CHECK(core.state() == State::Running && counts());
            m.write32(crash, 2);
            CHECK(halts(3000) && m.read32(core.pc() & ~3u) == 0);
            core.reset(false);
            pause(800);
            CHECK(counts() && core.breakpoints() == 4);
            core.detach();
        }
        {
            LiveSampler s;
            LiveSampler::Config config;
            config.endpoint = e;
            s.start(config);
            for (int i = 0; i < 300 && s.status().state == LiveSampler::State::Connecting; i++)
                pause(10);
            s.setVariables({{"g_counter", counter, Type::U32}});
            pause(200);
            s.poll();
            pause(1000);
            size_t n = 0, wrong = 0;
            double first = 0, firstTime = 0, last = 0, lastTime = 0;
            for (const auto &b : s.poll())
                for (size_t i = 0; i + 1 < b.rows.size(); i += 2) {
                    if (!n++)
                        firstTime = b.rows[i], first = last = b.rows[i + 1];
                    wrong += b.rows[i + 1] < last || b.rows[i + 1] > last + 2;
                    lastTime = b.rows[i], last = b.rows[i + 1];
                }
            std::printf("      %.0f samples/s, counter at %.1f Hz, %zu wrong\n", double(n) / (lastTime - firstTime), (last - first) / (lastTime - firstTime), wrong);
            CHECK(n > 50000 && std::abs((last - first) / (lastTime - firstTime) - 1000) < 10 && wrong == 0);
            s.stop();
        }
        { // it noticed that the debugger has gone
            pause(300);
            const auto c = connect(e);
            CHECK(c->core().state() == State::Running && c->core().restarts() == 0 && c->memory().read32(counter) > 1000);
            c->core().detach();
        }
    } catch (const std::exception &error) {
        std::printf("FAIL  %s\n", error.what());
        failures++;
    }
    for (const auto &entry : takeLog())
        if (entry.problem)
            std::printf("      log: %s\n", entry.text.c_str());
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
