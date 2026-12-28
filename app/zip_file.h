// Reads files out of a zip file, as far as CMSIS packs need it: stored or deflated, no
// encryption, below 4 GB. Everything throws std::runtime_error if the file is damaged.
#pragma once
#include <QByteArray>
#include <QFile>
#include <QHash>
#include <QStringList>

class ZipFile {
public:
    explicit ZipFile(const QString &path);

    QStringList names() const { return m_entries.keys(); } // with their folders, in no order
    bool contains(const QString &name) const { return m_entries.contains(name); }
    QByteArray read(const QString &name) const; // up to 64 MB

private:
    struct Entry {
        quint16 flags, method;
        quint32 crc, packed, size, offset;
    };
    QByteArray bytes(qint64 at, qint64 size) const;

    mutable QFile m_file;
    QHash<QString, Entry> m_entries;
};
