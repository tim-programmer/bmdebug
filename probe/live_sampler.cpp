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
constexpr uint32_t CYCCNT = 0xE0001004, DWT_CTRL = 0xE0001000, DEMCR = 0xE000EDFC, CPUID = 0xE000ED00;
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
        m_streamBatches.clear();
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
    for (const auto &b : m_batches)
        m_queued -= b.rows.size();
    return std::exchange(m_batches, {});
}

std::vector<LiveSampler::Batch> LiveSampler::pollStream()
{
    const std::lock_guard lock(m_mutex);
    for (const auto &b : m_streamBatches)
        m_queued -= b.rows.size();
    return std::exchange(m_streamBatches, {});
}

void LiveSampler::setStream(std::optional<StreamSource> source)
{
    {
        const std::lock_guard lock(m_mutex);
        if (m_stream ? source && *m_stream == *source : !source)
            return;
        m_stream = source ? std::make_shared<const StreamSource>(std::move(*source)) : nullptr;
        m_streamBatches.clear();
        m_queued = 0;
        for (const auto &b : m_batches)
            m_queued += b.rows.size();
    }
    m_wake.notify_all();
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
            mem.read32(CPUID); // throws if the connection itself is gone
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

// Seconds since sampling started, by the target's cycle counter if it has a usable one.
struct LiveSampler::TimeLine {
    double hz; // 0: use the host's clock
    Clock::time_point start = Clock::now();
    double now = 0;
    uint32_t cycles = 0;
    double seen = -10;

    double host() const { return std::chrono::duration<double>(Clock::now() - start).count(); }
    double at(uint32_t count)
    {
        // The counter may have wrapped if nothing was read for long, so then rejoin the
        // time line by the host's clock.
        const double h = host();
        now = h - seen > 1 ? std::max(now, h) : now + double(count - cycles) / hz;
        cycles = count;
        seen = h;
        return now;
    }
};

// Called with m_mutex held.
void LiveSampler::queue(std::vector<Batch> &batches, const VariableList &vars, const std::vector<double> &rows)
{
    if (rows.empty())
        return;
    if (m_queued + rows.size() > kMaxQueued) {
        m_status.dropped += rows.size() / (vars->size() + 1);
        return;
    }
    if (batches.empty() || batches.back().variables != vars)
        batches.push_back({vars, {}});
    batches.back().rows.insert(batches.back().rows.end(), rows.begin(), rows.end());
    m_queued += rows.size();
}

void LiveSampler::sample(CmsisDap &dap, MemAp &mem)
{
    TimeLine time{status().coreHz};
    std::shared_ptr<const StreamSource> source;
    std::optional<StreamReader> reader; // outlives changes to the variables
    for (;;) {
        VariableList vars;
        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [&] { return m_stop || !m_variables->empty() || m_stream || source; });
            if (m_stop)
                return;
            vars = m_variables;
            if (source != m_stream) {
                source = m_stream;
                reader.reset();
                m_status.stream = Status::Stream::Off;
                m_status.streamError.clear();
                m_status.streamHz = m_status.streamNominalHz = 0;
                m_status.streamLost = 0;
                m_status.streamOverrun = false;
            }
        }
        if (source) {
            if (!reader)
                reader.emplace(*source);
            sampleWithStream(mem, vars, source, *reader, time);
        } else if (!vars->empty()) {
            sampleFast(dap, mem, vars, time);
        }
    }
}

namespace {

// The aligned words that hold `vars`, in address order, and where to find each variable.
struct Words {
    std::vector<uint32_t> addresses;
    std::vector<size_t> index;

    explicit Words(const std::vector<Variable> &vars)
    {
        for (const auto &v : vars)
            addresses.push_back(v.address & ~3u);
        std::sort(addresses.begin(), addresses.end());
        addresses.erase(std::unique(addresses.begin(), addresses.end()), addresses.end());
        for (const auto &v : vars)
            index.push_back(size_t(std::lower_bound(addresses.begin(), addresses.end(), v.address & ~3u) -
                                   addresses.begin()));
    }
};

} // namespace

// Repeats one prebuilt packet, which is the quickest way to poll.
void LiveSampler::sampleFast(CmsisDap &dap, MemAp &mem, const VariableList &vars, TimeLine &time)
{
    const Words words(*vars);
    std::vector<uint32_t> addresses = words.addresses;
    const size_t base = time.hz > 0 ? 1 : 0;
    if (base)
        addresses.insert(addresses.begin(), CYCCNT);
    const MemAp::ReadPlan plan = mem.plan(addresses, 0, true);

    std::vector<uint32_t> raw;
    std::vector<double> rows;
    double lastArrival = std::max(time.now, time.host());
    dap.stream(plan.request, dap.packetCount(), [&](std::span<const uint8_t> response) {
        raw.clear();
        rows.clear();
        MemAp::decode(plan, response, raw);
        const double arrival = time.host();
        for (size_t s = 0; s < plan.samples; s++) {
            const uint32_t *sample = &raw[s * plan.words];
            if (base)
                time.at(sample[0]);
            else // spread the packet's samples over the time it took
                time.now = lastArrival + (arrival - lastArrival) * double(s + 1) / double(plan.samples);
            rows.push_back(time.now);
            for (size_t v = 0; v < vars->size(); v++)
                rows.push_back(decodeWord((*vars)[v], sample[base + words.index[v]]));
        }
        lastArrival = arrival;

        const std::lock_guard lock(m_mutex);
        queue(m_batches, vars, rows);
        return !m_stop && m_variables == vars && !m_stream;
    });
}

// Works in rounds of a few milliseconds. Samples of the variables are spread evenly
// between pieces of the stream's data, so that they stay evenly spaced in time.
void LiveSampler::sampleWithStream(MemAp &mem, const VariableList &vars,
                                   const std::shared_ptr<const StreamSource> &source, StreamReader &reader,
                                   TimeLine &time)
{
    const Words words(*vars);
    const size_t base = time.hz > 0 ? 1 : 0;
    std::vector<MemAp::Op> pollOps;
    if (base)
        pollOps.push_back({CYCCNT});
    for (size_t i = 0; i < words.addresses.size(); i++) {
        if (i > 0 && words.addresses[i] == words.addresses[i - 1] + 4)
            pollOps.back().words++;
        else
            pollOps.push_back({words.addresses[i]});
    }

    VariableList channels;
    const auto describe = [&] {
        std::vector<Variable> list;
        for (size_t i = 0; i < reader.channels().size(); i++)
            list.push_back({source->name + ":" + std::to_string(i), source->address, reader.channels()[i]});
        channels = std::make_shared<const std::vector<Variable>>(std::move(list));
    };
    if (reader.isOpen())
        describe();
    double nextTry = 0;
    bool failed = false;

    std::vector<MemAp::Op> ops;
    std::vector<double> rows, streamRows;
    std::vector<uint8_t> data;
    for (;;) {
        if (!reader.isOpen() && !failed && time.host() >= nextTry) {
            nextTry = time.host() + 0.1;
            std::string error;
            try {
                if (reader.open(mem))
                    describe();
            } catch (const std::exception &e) {
                mem.read32(CPUID); // throws if it is the connection that failed
                error = e.what();
                failed = true;
            }
            const std::lock_guard lock(m_mutex);
            m_status.streamNominalHz = reader.nominalRate();
            m_status.streamError = error;
            m_status.stream = failed ? Status::Stream::Failed : Status::Stream::Waiting;
        }

        // Lay out the round.
        std::vector<StreamReader::Range> ranges;
        ops.clear();
        if (reader.isOpen()) {
            if (const auto ack = reader.acknowledge())
                ops.push_back(*ack);
            ranges = reader.reads(8192);
        }
        size_t bytes = 0;
        for (const auto &r : ranges)
            bytes += r.bytes;
        const size_t polls = vars->empty() ? 0 : std::max<size_t>(8, (bytes + 127) / 128);
        const size_t piece = polls ? std::max<size_t>(4, (bytes / polls + 4) & ~size_t(3)) : 1024;
        struct Piece { size_t skip, bytes; }; // within the words read
        std::vector<Piece> pieces;
        size_t range = 0, done = 0;
        for (size_t i = 0; i < polls || range < ranges.size(); i++) {
            if (i < polls)
                ops.insert(ops.end(), pollOps.begin(), pollOps.end());
            size_t n = 0, skip = 0;
            if (range < ranges.size()) {
                const uint32_t address = ranges[range].address + uint32_t(done);
                skip = address & 3;
                n = std::min(piece, ranges[range].bytes - done);
                if (n > 4 && done + n < ranges[range].bytes) // end on a word, so none is read twice
                    n -= (address + n) & 3;
                ops.push_back({address & ~3u, uint32_t((skip + n + 3) / 4)});
                done += n;
                if (done == ranges[range].bytes) {
                    range++;
                    done = 0;
                }
            }
            pieces.push_back({skip, n});
        }
        if (reader.isOpen()) {
            if (base)
                ops.push_back({CYCCNT});
            ops.push_back(reader.status());
        }

        const double began = time.host();
        const std::vector<uint32_t> raw = ops.empty() ? std::vector<uint32_t>() : mem.batch(ops);
        const double ended = time.host();

        // Take it apart again.
        rows.clear();
        streamRows.clear();
        data.clear();
        const uint32_t *p = raw.data();
        for (size_t i = 0; i < pieces.size(); i++) {
            if (i < polls) {
                rows.push_back(base ? time.at(p[0]) : began + (ended - began) * double(i + 1) / double(polls));
                for (size_t v = 0; v < vars->size(); v++)
                    rows.push_back(decodeWord((*vars)[v], p[base + words.index[v]]));
                p += base + words.addresses.size();
            }
            if (pieces[i].bytes) {
                const auto *b = reinterpret_cast<const uint8_t *>(p) + pieces[i].skip;
                data.insert(data.end(), b, b + pieces[i].bytes);
                p += (pieces[i].skip + pieces[i].bytes + 3) / 4;
            }
        }
        if (reader.isOpen()) {
            const double t = base ? time.at(*p++) : ended;
            reader.finish(data, p, t, streamRows);
        }
        if (!base)
            time.now = ended;

        {
            std::unique_lock lock(m_mutex);
            queue(m_batches, vars, rows);
            if (m_stop || m_variables != vars || m_stream != source) {
                if (m_stream == source && channels)
                    queue(m_streamBatches, channels, streamRows);
                return;
            }
            if (channels)
                queue(m_streamBatches, channels, streamRows);
            if (reader.isOpen()) {
                m_status.streamHz = reader.rate();
                m_status.streamLost = reader.lost();
                m_status.streamOverrun = reader.overrun();
                m_status.stream = reader.rate() > 0 ? Status::Stream::Running : Status::Stream::Measuring;
            } else if (vars->empty()) { // nothing to do for now
                m_wake.wait_for(lock, std::chrono::milliseconds(failed ? 1000 : 50));
            }
        }
        // Leave the probe a little time off when there is next to nothing to read.
        if (vars->empty() && bytes < 256)
            std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

} // namespace probe
