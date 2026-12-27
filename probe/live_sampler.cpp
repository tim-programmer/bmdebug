#include "probe/live_sampler.h"
#include "probe/cmsis_dap.h"
#include "probe/mem_ap.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <span>
#include <utility>

namespace probe {
namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t CYCCNT = 0xE0001004, DWT_CTRL = 0xE0001000, DEMCR = 0xE000EDFC;
constexpr size_t kMaxQueued = 4'000'000; // doubles, so 32 MB

struct Mark {
    Clock::time_point host;
    uint32_t cycles;
};

// Pairs a host time with a cycle count, using the quickest of several reads.
Mark mark(MemAp &mem)
{
    Mark best{};
    auto shortest = Clock::duration::max();
    for (int i = 0; i < 20; i++) {
        const auto t0 = Clock::now();
        const uint32_t cycles = mem.read32(CYCCNT);
        const auto took = Clock::now() - t0;
        if (took < shortest) {
            shortest = took;
            best = {t0 + took / 2, cycles};
        }
    }
    return best;
}

double rate(const Mark &a, const Mark &b)
{
    return double(b.cycles - a.cycles) / std::chrono::duration<double>(b.host - a.host).count();
}

// Returns the cycle counter's frequency, or 0 if it is missing or not steady. It can stop
// while the core sleeps, which would make it useless as a time base.
double measureClock(MemAp &mem)
{
    mem.write32(DEMCR, mem.read32(DEMCR) | 1u << 24);
    mem.write32(DWT_CTRL, mem.read32(DWT_CTRL) | 1u);
    const Mark a = mark(mem);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const Mark b = mark(mem);
    std::this_thread::sleep_for(std::chrono::milliseconds(110));
    const Mark c = mark(mem);
    const double first = rate(a, b), second = rate(b, c);
    return first > 1e5 && std::abs(second / first - 1) < 0.01 ? rate(a, c) : 0;
}

} // namespace

void LiveSampler::start(Config config)
{
    stop();
    {
        const std::lock_guard lock(m_mutex);
        m_stop = false;
        m_status = {};
        m_status.state = State::Connecting;
        m_batches.clear();
        m_queued = 0;
    }
    m_thread = std::thread([this, c = std::move(config)] { run(c); });
}

void LiveSampler::stop()
{
    {
        const std::lock_guard lock(m_mutex);
        m_stop = true;
    }
    m_wake.notify_all();
    if (m_thread.joinable())
        m_thread.join();
}

void LiveSampler::setVariables(std::vector<Variable> variables)
{
    {
        const std::lock_guard lock(m_mutex);
        if (*m_variables == variables)
            return;
        m_variables = std::make_shared<const std::vector<Variable>>(std::move(variables));
    }
    m_wake.notify_all();
}

std::vector<LiveSampler::Batch> LiveSampler::poll()
{
    const std::lock_guard lock(m_mutex);
    m_queued = 0;
    return std::exchange(m_batches, {});
}

LiveSampler::Status LiveSampler::status() const
{
    const std::lock_guard lock(m_mutex);
    return m_status;
}

void LiveSampler::run(const Config &config)
{
    try {
        CmsisDap dap(config.serial);
        MemAp mem(dap, config.swdHz);

        bool mismatch = false;
        for (size_t i = 0; i < config.code.size() && !mismatch; i++)
            mismatch = mem.read32(config.codeAddress + uint32_t(4 * i)) != config.code[i];

        double hz = 0;
        try {
            hz = measureClock(mem);
        } catch (const std::exception &) {
            mem.read32(0xE000ED00); // CPUID: throws if the connection itself is gone
        }
        {
            const std::lock_guard lock(m_mutex);
            m_status.state = State::Running;
            m_status.probeName = dap.name();
            m_status.coreHz = hz;
            m_status.programMismatch = mismatch;
        }
        sample(dap, mem);
        const std::lock_guard lock(m_mutex);
        m_status.state = State::Stopped;
    } catch (const std::exception &e) {
        const std::lock_guard lock(m_mutex);
        m_status.state = State::Failed;
        m_status.error = e.what();
    }
}

void LiveSampler::sample(CmsisDap &dap, MemAp &mem)
{
    const double hz = status().coreHz;
    const auto start = Clock::now();
    const auto hostTime = [&] { return std::chrono::duration<double>(Clock::now() - start).count(); };
    double time = 0;

    for (;;) {
        VariableList vars;
        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [&] { return m_stop || !m_variables->empty(); });
            if (m_stop)
                return;
            vars = m_variables;
        }

        // Read each aligned word once. In address order, neighbours share an address write.
        std::vector<uint32_t> words;
        for (const auto &v : *vars)
            words.push_back(v.address & ~3u);
        std::sort(words.begin(), words.end());
        words.erase(std::unique(words.begin(), words.end()), words.end());
        std::vector<size_t> at;
        const size_t base = hz > 0 ? 1 : 0;
        for (const auto &v : *vars)
            at.push_back(base + size_t(std::lower_bound(words.begin(), words.end(), v.address & ~3u) - words.begin()));
        if (hz > 0)
            words.insert(words.begin(), CYCCNT);
        const MemAp::ReadPlan plan = mem.plan(words, 0, true);

        std::vector<uint32_t> raw;
        std::vector<double> rows;
        uint32_t lastCycles = 0;
        // The cycle counter may have wrapped while nothing was selected, so rejoin the
        // time line by the host's clock and count cycles from there.
        time = std::max(time, hostTime());
        double lastArrival = time;
        bool first = true;

        dap.stream(plan.request, dap.packetCount(), [&](std::span<const uint8_t> response) {
            raw.clear();
            rows.clear();
            MemAp::decode(plan, response, raw);
            const double arrival = hostTime();
            for (size_t s = 0; s < plan.samples; s++) {
                const uint32_t *sample = &raw[s * plan.words];
                if (hz > 0) {
                    if (!first)
                        time += double(sample[0] - lastCycles) / hz;
                    lastCycles = sample[0];
                    first = false;
                } else { // spread the packet's samples over the time it took
                    time = lastArrival + (arrival - lastArrival) * double(s + 1) / double(plan.samples);
                }
                rows.push_back(time);
                for (size_t v = 0; v < vars->size(); v++)
                    rows.push_back(decodeWord((*vars)[v], sample[at[v]]));
            }
            lastArrival = arrival;

            const std::lock_guard lock(m_mutex);
            if (m_queued + rows.size() > kMaxQueued) {
                m_status.dropped += plan.samples;
            } else {
                if (m_batches.empty() || m_batches.back().variables != vars)
                    m_batches.push_back({vars, {}});
                auto &queue = m_batches.back().rows;
                queue.insert(queue.end(), rows.begin(), rows.end());
                m_queued += rows.size();
            }
            return !m_stop && m_variables == vars;
        });
    }
}

} // namespace probe
