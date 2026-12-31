// An imitation GDB server that programs flash, for tests without hardware. It can do that in the
// different ways that real ones do.
#pragma once
#include "probe/rsp.h"
#include "probe/tcp_socket.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

struct FakeGdbServer {
    // Set these before start(). The flash has two banks of 64 KB from 0, with sectors of 4 and 8 KB.
    bool map = true;       // offers its flash
    bool puttingOff = false; // until vFlashDone, and keeps what it was not given, as pyOCD does
    bool refusing = false; // fails to write
    bool lying = false;    // says OK, and writes nothing
    bool readOnly = false; // knows no request to write to memory, as LinkServer with --attach
    uint32_t counter = 0;  // the address of a word in RAM that goes up at each read while it runs
    // As SEGGER's with -nohalt: takes the core for halted while it runs. Does "monitor halt" help?
    std::atomic<bool> loose = false;
    bool segger = false;     // has no map, but programs what is written to flash, at the next reset
    int busyMs = 0;          // for this long it answers nothing, while it programs that at the next request instead
    bool plainReset = false; // only knows "reset", and says OK to "reset halt" too
    uint32_t pc = 0, resetTo = 0; // the latter: where a reset takes it
    bool halts = true, resets = true; // the latter: a reset stops it
    bool noReset = false; // has no working command for it, as LinkServer. The chip can do it, and the server does not notice
    bool deaf = false;                // still does after it was told to let it run
    bool describes = false; // its registers: r0 to xpsr, primask, d0. Then "g" gives all of them,
    bool mixedUp = false;   // but with d0 before primask
    std::atomic<int> single = 0; // how often it was asked for one
    bool imagines = false;            // says that it stopped right after it was started
    size_t packetSize = 0x400;
    unsigned mostRead = 0xFFFF; // sends no more bytes than this at a time

    probe::Bytes flash = probe::Bytes(0x20000, 0xAA), ram = probe::Bytes(0x10000);
    std::atomic<int> erased = 0, written = 0, done = 0; // bytes, bytes, and how often
    std::atomic<bool> running = false;
    uint32_t cycles = 0; // counter
    uint32_t mainAt = 0; // it gets there so long after it was started
    int mainMs = 0;
    std::atomic<int> jumps = 0, flashRead = 0; // how often it was told where to go on, and bytes
    std::vector<std::string> commands, complaints;
    std::atomic<size_t> commandsBefore = 0; // it got busy

    ~FakeGdbServer() { stop(); }
    uint16_t start()
    {
        m_listener = probe::TcpSocket::listen(0);
        m_thread = std::thread([this] { serve(); });
        return m_listener.port();
    }
    void stop()
    {
        m_stop = true;
        if (m_thread.joinable())
            m_thread.join();
    }

private:
    uint8_t *at(uint32_t address, size_t size)
    {
        if (address + size <= flash.size())
            return &flash[address];
        if (address >= 0x20000000 && address - 0x20000000 + size <= ram.size())
            return &ram[address - 0x20000000];
        return nullptr;
    }

    std::string answer(const std::string &p)
    {
        namespace rsp = probe::rsp;
        unsigned a = 0, n = 0;
        if (busyMs && !m_waiting.empty() && p[0] != 'M') {
            commandsBefore = commands.size();
            for (int i = 0; i < busyMs / 10 && !m_stop; i++)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            for (const auto &[address, value] : std::exchange(m_waiting, {}))
                flash[address] = value;
        }
        if (p.starts_with("qSupported"))
            return [&] { char s[100]; std::snprintf(s, sizeof s, "PacketSize=%zx;QStartNoAckMode+%s", packetSize, segger ? ";qXfer:memory-map:read-" : ""); return std::string(s); }();
        if (p == "QStartNoAckMode")
            return "OK";
        if (p == "?")
            return "S05";
        if (std::sscanf(p.c_str(), "qXfer:memory-map:read::%x,%x", &a, &n) == 2) {
            const std::string all = "<memory-map><memory type=\"ram\" start=\"0x20000000\" length=\"0x10000\"/>\n"
                                    "<memory type='flash' start='0x10000' length='0x10000'><property name='blocksize'>0x2000</property></memory>"
                                    "<memory type=\"flash\" start=\"0\" length=\"65536\"> <property name=\"blocksize\">4096</property></memory></memory-map>";
            if (!map || segger)
                return "";
            return (a + n < all.size() ? "m" : "l") + all.substr(std::min<size_t>(a, all.size()), n);
        }
        if (p.starts_with("qRcmd,")) {
            const auto text = rsp::unhex(p.substr(6));
            commands.emplace_back(text.begin(), text.end());
            if (commands.back().starts_with("reset") && segger)
                for (const auto &[address, value] : std::exchange(m_waiting, {}))
                    if (!lying)
                        flash[address] = value;
            if (commands.back().starts_with("reset") && noReset) {
                const std::string sorry = "Failed to reset";
                return rsp::hex({reinterpret_cast<const uint8_t *>(sorry.data()), sorry.size()});
            }
            if (commands.back() == "halt" && halts)
                loose = false;
            if (commands.back().starts_with("reset") && (!plainReset || commands.back() == "reset")) {
                loose = !resets;
                pc = resetTo;
            }
            return "OK";
        }
        if (std::sscanf(p.c_str(), "m%x,%x", &a, &n) == 2) {
            n = std::min(n, mostRead);
            if (counter && running)
                ++*reinterpret_cast<uint32_t *>(at(counter, 4));
            if (a == 0xE000EDF0 && n == 4)
                return loose || running ? "01000100" : "03000300";
            if (a == 0xE0001004 && segger && n == 4) // as the real one does
                return "0833666e";
            if (a == 0xE0001004 && segger) {
                const uint32_t values[] = {cycles += 1000, 0};
                return rsp::hex({reinterpret_cast<const uint8_t *>(values), std::min<size_t>(n, 8)});
            }
            if (a >= 0xE0000000)
                return std::string(2 * n, '0');
            const uint8_t *data = at(a, n);
            flashRead += a < flash.size() ? int(n) : 0;
            return data ? rsp::hex({data, n}) : "E01";
        }
        if (std::sscanf(p.c_str(), "M%x,%x:", &a, &n) == 2 && !readOnly) {
            const auto data = rsp::unhex(p.substr(p.find(':') + 1));
            if (a < flash.size() && segger) {
                if (refusing)
                    return "E01";
                for (size_t i = 0; i < data.size(); i++)
                    m_waiting[a + uint32_t(i)] = data[i];
                written += int(data.size());
                return "OK";
            }
            if (a < flash.size())
                complaints.push_back("a plain write to flash");
            if (a == 0xE000EDF0 && data == probe::Bytes{0x03, 0x00, 0x5F, 0xA0})
                loose = false;
            if (a == 0xE000ED0C && data == probe::Bytes{0x04, 0x00, 0xFA, 0x05})
                m_wasReset = true;
            if (uint8_t *to = at(a, n))
                std::copy(data.begin(), data.end(), to);
            return "OK";
        }
        const auto registerValue = [&](unsigned number) {
            const std::vector<uint8_t> value(number == 19 ? 1 : number == 20 ? 8 : 4, uint8_t(0x10 + number));
            return number == 15 ? rsp::hex({reinterpret_cast<const uint8_t *>(&pc), 4}) : rsp::hex(value);
        };
        if (describes && p.starts_with("qXfer:features:read:target.xml:0,")) {
            std::string all = "l<target>";
            for (int i = 0; i < 13; i++)
                all += "<reg name=\"r" + std::to_string(i) + "\" bitsize=\"32\"/>";
            return all + "<reg name='sp' bitsize='32'/><reg name='lr' bitsize='32'/><reg name='pc' bitsize='32'/><reg name='xpsr' bitsize='32'/>"
                         "<reg name='primask' bitsize='8' regnum='19'/><reg name='d0' bitsize='64'/></target>";
        }
        if (describes && p == "g") {
            std::string all;
            for (unsigned i = 0; i < 17; i++)
                all += registerValue(i);
            return all + registerValue(mixedUp ? 20 : 19) + registerValue(mixedUp ? 19 : 20);
        }
        if (describes && std::sscanf(p.c_str(), "p%x", &a) == 1 && p[0] == 'p') {
            single++;
            return registerValue(a);
        }
        jumps += p.starts_with("Pf=");
        if (p == "pf")
            return rsp::hex({reinterpret_cast<const uint8_t *>(&pc), 4});
        if (p[0] == 'p')
            return "00000000";
        if (std::sscanf(p.c_str(), "Z1,%x,", &a) == 1)
            m_breakpoints.insert(a);
        if (std::sscanf(p.c_str(), "z1,%x,", &a) == 1)
            m_breakpoints.erase(a);
        if (p[0] == 'P' || p[0] == 'Z' || p[0] == 'z')
            return "OK";
        if (std::sscanf(p.c_str(), "vFlashErase:%x,%x", &a, &n) == 2) {
            const uint32_t sector = a < 0x10000 ? 0x1000 : 0x2000;
            if (a % sector || n % sector || a + n > flash.size())
                complaints.push_back("erasing part of a sector");
            erased += int(n);
            if (!puttingOff && !lying)
                std::fill_n(flash.begin() + a, n, 0xFF);
            return "OK";
        }
        if (std::sscanf(p.c_str(), "vFlashWrite:%x:", &a) == 1) {
            const std::string data = p.substr(p.find(':', 12) + 1);
            written += int(data.size());
            if (p.size() > packetSize)
                complaints.push_back("too large a packet");
            if (refusing && !puttingOff)
                return "E.memtype";
            for (size_t i = 0; i < data.size(); i++) {
                if (m_waiting.contains(a + uint32_t(i)))
                    complaints.push_back("left from before");
                m_waiting[a + uint32_t(i)] = uint8_t(data[i]);
            }
            return "OK";
        }
        if (p == "vFlashDone") {
            done++;
            for (const auto &[address, value] : std::exchange(m_waiting, {}))
                if (!lying && !refusing)
                    flash[address] = value;
            return refusing ? "E01" : "OK";
        }
        return "";
    }

    void serve()
    {
        while (!m_stop) {
            auto client = m_listener.accept(20);
            if (!client)
                continue;
            std::string buffer;
            char data[65536];
            try {
                while (!m_stop) {
                    if (const auto some = client.receive(data, sizeof data, 20))
                        buffer += *some;
                    if (running && m_breakpoints.contains(mainAt) && std::chrono::steady_clock::now() - m_started > std::chrono::milliseconds(mainMs)) {
                        running = false;
                        pc = mainAt;
                        client.send(probe::rsp::frame("S05"), 1000);
                    }
                    while (!buffer.empty()) {
                        if (buffer[0] == 3 && running.exchange(false))
                            client.send(probe::rsp::frame("S02"), 1000);
                        if (buffer[0] != '$') {
                            buffer.erase(0, 1);
                            continue;
                        }
                        std::string payload;
                        if (probe::rsp::unframe(buffer, payload) == probe::rsp::Parse::Incomplete)
                            break;
                        // Real ones acknowledge until told not to; more does no harm here.
                        client.send("+", 1000);
                        if (payload == "c") {
                            running = true;
                            m_started = std::chrono::steady_clock::now();
                            loose = false;
                            if (imagines)
                                client.send(probe::rsp::frame("T05thread:0;"), 1000);
                            if (deaf) { // to the request to halt
                                running = false;
                                loose = true;
                            }
                        }
                        else
                            client.send(probe::rsp::frame(answer(payload)), 1000);
                        if (running && std::exchange(m_wasReset, false) && m_breakpoints.contains(resetTo)) {
                            running = false;
                            pc = resetTo;
                            client.send(probe::rsp::frame("S05"), 1000);
                        }
                    }
                }
            } catch (const std::exception &) { // it has gone
            }
        }
    }

    std::map<uint32_t, uint8_t> m_waiting;
    std::set<unsigned> m_breakpoints;
    bool m_wasReset = false;
    std::chrono::steady_clock::time_point m_started;
    probe::TcpSocket m_listener;
    std::thread m_thread;
    std::atomic<bool> m_stop = false;
};
