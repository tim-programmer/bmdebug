#include "app/profile.h"

#include <QElapsedTimer>
#include <QMap>
#include <algorithm>
#include <cmath>

const probe::Variable &Profile::counter()
{
    static const probe::Variable pcsr{"program counter", 0xE000101C, probe::Type::U32};
    return pcsr;
}

void Profile::count(Counts &counts, const History &h, uint64_t begin, uint64_t end)
{
    if (h.variables().empty())
        return;
    for (uint64_t i = std::max(begin, h.begin()); i < end; i++)
        if (const double pc = h.value(0, i); std::isfinite(pc) && pc != double(0xFFFFFFFF))
            counts[uint32_t(pc)]++;
}

void Profile::take(const History &h)
{
    if (m_next > h.end()) // it was cleared
        m_next = 0;
    count(m_counts, h, m_next, h.end());
    m_next = h.end();
}

void Profile::clear() { m_counts.clear(); }

void Profile::restore(Counts counts, uint64_t samples)
{
    m_counts = std::move(counts);
    m_next = samples;
}

Profile::Result Profile::between(const History &h, double from, double to)
{
    Counts counts;
    count(counts, h, h.find(from), h.find(to));
    return sum(counts);
}

Profile::Result Profile::sum(const Counts &counts)
{
    constexpr int kMostMs = 20; // for looking up addresses, as this is on the GUI's thread
    QElapsedTimer timer;
    timer.start();
    Result r;
    QHash<std::pair<QString, QString>, size_t> functions;
    std::vector<QMap<std::pair<QString, int>, size_t>> lines;
    for (auto it = counts.begin(); it != counts.end(); ++it) {
        r.samples += it.value();
        const uint32_t pc = it.key();
        auto place = m_places.constFind(pc);
        if (place == m_places.constEnd() && pc) {
            if (timer.elapsed() < kMostMs)
                place = m_places.insert(pc, m_find(pc));
            else
                r.complete = false;
        }
        const CodePlace at = place == m_places.constEnd() ? CodePlace() : *place;
        const auto [f, isNew] = functions.tryEmplace({at.function, at.file}, r.functions.size());
        if (isNew) {
            r.functions.push_back({at.function, {}, 0});
            lines.emplace_back();
        }
        auto &function = r.functions[*f];
        function.samples += it.value();
        // Without a line, each address stands for itself.
        const auto key = at.line ? std::pair(at.file, at.line) : std::pair(QStringLiteral("0x%1").arg(pc, 8, 16, QLatin1Char('0')), 0);
        auto &known = lines[*f];
        if (!known.contains(key)) {
            known[key] = function.lines.size();
            function.lines.push_back({at.line ? at.file : QString(), at.line, pc, 0, 0});
        }
        auto &line = function.lines[known[key]];
        line.samples += it.value();
        if (it.value() > line.most) {
            line.most = it.value();
            line.address = pc;
        }
    }
    r.unsupported = r.samples && counts.value(0) == r.samples;
    const auto more = [](const auto &a, const auto &b) { return a.samples > b.samples; };
    std::stable_sort(r.functions.begin(), r.functions.end(), more);
    for (auto &f : r.functions)
        std::stable_sort(f.lines.begin(), f.lines.end(), more);
    return r;
}
