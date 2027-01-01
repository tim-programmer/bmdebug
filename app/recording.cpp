#include "app/recording.h"
#include "probe/swo.h"

#include <QDataStream>
#include <QIODevice>
#include <QtEndian>
#include <algorithm>
#include <bit>
#include <cmath>

namespace {

constexpr quint32 kVersion = 1, kMostBytes = 512 << 20;

void setUp(QDataStream &s)
{
    s.setVersion(QDataStream::Qt_6_0);
    s.setByteOrder(QDataStream::LittleEndian);
}

// Column by column, and in these all first bytes, then all second ones: that packs much better.
QByteArray shuffled(const std::vector<double> &rows, size_t width)
{
    const size_t count = rows.size() / width;
    QByteArray out(qsizetype(count * width * 8), Qt::Uninitialized);
    char *to = out.data();
    for (size_t c = 0; c < width; c++)
        for (int shift = 0; shift < 64; shift += 8)
            for (size_t r = 0; r < count; r++)
                *to++ = char(std::bit_cast<uint64_t>(rows[r * width + c]) >> shift);
    return out;
}

std::vector<double> unshuffled(const QByteArray &data, size_t width)
{
    const size_t count = size_t(data.size()) / 8 / width;
    std::vector<uint64_t> bits(count * width);
    const char *from = data.data();
    for (size_t c = 0; c < width; c++)
        for (int shift = 0; shift < 64; shift += 8)
            for (size_t r = 0; r < count; r++)
                bits[r * width + c] |= uint64_t(uint8_t(*from++)) << shift;
    std::vector<double> rows(bits.size());
    std::transform(bits.begin(), bits.end(), rows.begin(), [](uint64_t b) { return std::bit_cast<double>(b); });
    return rows;
}

void writeTable(QDataStream &s, const Recording::Table &t)
{
    s << quint32(t.variables.size());
    for (const auto &v : t.variables)
        s << QByteArray::fromStdString(v.name) << quint32(v.address) << quint8(v.type) << v.bitOffset << v.bitSize;
    s << shuffled(t.rows, t.variables.size() + 1);
}

bool readTable(QDataStream &s, Recording::Table &t, size_t most)
{
    quint32 count = 0;
    s >> count;
    if (count > most)
        return false;
    for (quint32 i = 0; i < count; i++) {
        QByteArray name;
        quint32 address = 0;
        quint8 type = 0;
        probe::Variable v;
        s >> name >> address >> type >> v.bitOffset >> v.bitSize;
        if (s.status() != QDataStream::Ok || type > quint8(probe::Type::I64) || v.bitOffset + v.bitSize > 32)
            return false;
        v.name = name.toStdString();
        v.address = address;
        v.type = probe::Type(type);
        t.variables.push_back(std::move(v));
    }
    QByteArray data;
    s >> data;
    const size_t width = count + 1;
    if (s.status() != QDataStream::Ok || size_t(data.size()) % (8 * width))
        return false;
    t.rows = unshuffled(data, width);
    double last = 0;
    for (size_t i = 0; i < t.rows.size(); i += width)
        if (!std::isfinite(t.rows[i]) || t.rows[i] < last)
            return false;
        else
            last = t.rows[i];
    return true;
}

} // namespace

Recording::Table::Table(const History &history, double from)
{
    if (history.empty() || history.variables().empty())
        return;
    variables = history.variables();
    const uint64_t first = std::max(history.begin(), history.find(from));
    rows.reserve(size_t(history.end() - first) * (variables.size() + 1));
    for (uint64_t i = first; i < history.end(); i++) {
        rows.push_back(history.time(i));
        for (size_t c = 0; c < variables.size(); c++)
            rows.push_back(history.value(c, i));
    }
}

void Recording::Table::fill(History &history) const
{
    history.clear();
    history.append(variables, rows);
}

QByteArray Recording::pack() const
{
    QByteArray out;
    QDataStream s(&out, QIODevice::WriteOnly);
    setUp(s);
    s << kVersion;
    for (const Table *t : {&samples, &stream, &tasks})
        writeTable(s, *t);
    for (const int slot : slots_)
        s << qint32(slot);
    s << quint32(resets.size());
    for (const double t : resets)
        s << t;
    events.write(s);
    writeTable(s, code);
    s << quint32(counts.size());
    for (auto it = counts.begin(); it != counts.end(); ++it)
        s << quint32(it.key()) << quint64(it.value());
    s << quint32(writes.size());
    for (size_t i = 0; i < writes.size(); i++) {
        writeTable(s, writes[i]);
        s << qint32(writeSlots[i]);
    }
    return qCompress(out);
}

std::optional<Recording> Recording::unpack(const QByteArray &data)
{
    if (data.size() < 5 || qFromBigEndian<quint32>(data.data()) > kMostBytes) // the size that it will have
        return std::nullopt;
    const QByteArray all = qUncompress(data);
    QDataStream s(all);
    setUp(s);
    quint32 version = 0, count = 0;
    s >> version;
    Recording r;
    if (version != kVersion || !readTable(s, r.samples, 8) || !readTable(s, r.stream, 4096) || !readTable(s, r.tasks, 1))
        return std::nullopt;
    for (size_t i = 0; i < r.samples.variables.size(); i++) {
        qint32 slot = 0;
        s >> slot;
        if (slot < 0 || slot >= 8 || std::find(r.slots_.begin(), r.slots_.end(), slot) != r.slots_.end())
            return std::nullopt;
        r.slots_.push_back(slot);
    }
    s >> count;
    for (quint32 i = 0; i < count && s.status() == QDataStream::Ok; i++) {
        double t = 0;
        s >> t;
        r.resets.push_back(t);
    }
    if (!r.events.read(s) || s.status() != QDataStream::Ok)
        return std::nullopt;
    if (s.atEnd()) // from before there was a profile in it
        return r;
    if (!readTable(s, r.code, 1))
        return std::nullopt;
    s >> count;
    for (quint32 i = 0; i < count && s.status() == QDataStream::Ok; i++) {
        quint32 address = 0;
        quint64 times = 0;
        s >> address >> times;
        r.counts[address] = times & 0xFFFFFFFFFFFF; // so that adding them up is safe
    }
    if (s.status() == QDataStream::Ok && s.atEnd()) // from before there were writes in it
        return r;
    s >> count;
    if (count > probe::SwoConfig::kMostTraced)
        return std::nullopt;
    for (quint32 i = 0; i < count; i++) {
        qint32 slot = 0;
        const bool good = readTable(s, r.writes.emplace_back(), 1);
        s >> slot;
        const auto taken = [&](const std::vector<int> &slots_) { return std::find(slots_.begin(), slots_.end(), slot) != slots_.end(); };
        if (!good || r.writes.back().variables.empty() || slot < 0 || slot >= 8 || taken(r.slots_) || taken(r.writeSlots))
            return std::nullopt;
        r.writeSlots.push_back(slot);
    }
    if (s.status() != QDataStream::Ok)
        return std::nullopt;
    return r;
}
