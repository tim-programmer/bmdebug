#include "app/zip_file.h"

#include <QCoreApplication>
#include <algorithm>
#include <stdexcept>
#include <zlib.h>

namespace {

constexpr quint32 kLargest = 64'000'000;

[[noreturn]] void fail(const char *why)
{
    throw std::runtime_error(QCoreApplication::translate("ZipFile", why).toLocal8Bit().toStdString());
}
quint32 number(const QByteArray &b, qsizetype at, int size)
{
    if (at < 0 || at + size > b.size())
        fail("the zip file is damaged");
    quint32 n = 0;
    for (int i = 0; i < size; i++)
        n |= quint32(quint8(b[at + i])) << 8 * i;
    return n;
}
quint16 u16(const QByteArray &b, qsizetype at) { return quint16(number(b, at, 2)); }
quint32 u32(const QByteArray &b, qsizetype at) { return number(b, at, 4); }

} // namespace

QByteArray ZipFile::bytes(qint64 at, qint64 size) const
{
    if (at < 0 || size < 0 || at > m_file.size() - size || !m_file.seek(at))
        fail("the zip file is damaged");
    const QByteArray data = m_file.read(size);
    if (data.size() != size)
        fail("the zip file cannot be read");
    return data;
}

ZipFile::ZipFile(const QString &path) : m_file(path)
{
    if (!m_file.open(QIODevice::ReadOnly))
        throw std::runtime_error(m_file.errorString().toLocal8Bit().toStdString());
    // The list of files is found from the end, where a comment of up to 64 KB may follow.
    constexpr qsizetype kEnd = 22;
    const qint64 tailSize = std::min<qint64>(m_file.size(), kEnd + 0xFFFF);
    const QByteArray tail = bytes(m_file.size() - tailSize, tailSize);
    qsizetype end = tail.size() - kEnd;
    while (end >= 0 && !(u32(tail, end) == 0x06054b50 && end + kEnd + u16(tail, end + 20) <= tail.size()))
        end--;
    if (end < 0)
        fail("it is not a zip file");
    const quint16 count = u16(tail, end + 10);
    const quint32 size = u32(tail, end + 12), offset = u32(tail, end + 16);
    if (count == 0xFFFF || offset == 0xFFFFFFFF)
        fail("the zip file is too large");
    const QByteArray list = bytes(offset, size);
    qsizetype at = 0;
    for (int i = 0; i < count; i++) {
        if (at + 46 > list.size() || u32(list, at) != 0x02014b50)
            fail("the zip file is damaged");
        const quint16 name = u16(list, at + 28);
        const qsizetype next = at + 46 + name + u16(list, at + 30) + u16(list, at + 32);
        if (next > list.size())
            fail("the zip file is damaged");
        m_entries.insert(QString::fromUtf8(list.constData() + at + 46, name).replace(QLatin1Char('\\'), QLatin1Char('/')),
                         {u16(list, at + 8), u16(list, at + 10), u32(list, at + 16), u32(list, at + 20), u32(list, at + 24), u32(list, at + 42)});
        at = next;
    }
}

QByteArray ZipFile::read(const QString &name) const
{
    const auto it = m_entries.constFind(name);
    if (it == m_entries.constEnd())
        fail("the file is not in the zip file");
    const Entry &e = *it;
    if (e.flags & 1 || (e.method != 0 && e.method != 8))
        fail("the zip file is encrypted or packed in an unknown way");
    if (e.size > kLargest || e.packed > kLargest)
        fail("the file is too large");
    const QByteArray header = bytes(e.offset, 30);
    if (u32(header, 0) != 0x04034b50)
        fail("the zip file is damaged");
    QByteArray data = bytes(qint64(e.offset) + 30 + u16(header, 26) + u16(header, 28), e.packed);
    if (e.method == 8) {
        QByteArray out(qsizetype(e.size) + 1, Qt::Uninitialized); // one more, to notice if it is longer
        z_stream z{};
        z.next_in = reinterpret_cast<Bytef *>(data.data());
        z.avail_in = uInt(data.size());
        z.next_out = reinterpret_cast<Bytef *>(out.data());
        z.avail_out = uInt(out.size());
        if (inflateInit2(&z, -MAX_WBITS) != Z_OK) // without a zlib header
            fail("out of memory");
        const int result = inflate(&z, Z_FINISH);
        const auto size = z.total_out;
        inflateEnd(&z);
        if (result != Z_STREAM_END || size != e.size)
            fail("the zip file is damaged");
        out.chop(1);
        data = std::move(out);
    }
    if (quint32(data.size()) != e.size || crc32(0, reinterpret_cast<const Bytef *>(data.constData()), uInt(data.size())) != e.crc)
        fail("the zip file is damaged");
    return data;
}
