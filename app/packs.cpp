#include "app/packs.h"

#include "app/zip_file.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QMap>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QVersionNumber>
#include <QXmlStreamReader>
#include <algorithm>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>

namespace {

[[noreturn]] void fail(const QString &why) { throw std::runtime_error(why.toLocal8Bit().toStdString()); }
QString tr(const char *text) { return QCoreApplication::translate("Packs", text); }

// A pack that is a zip file or a folder.
class Pack {
public:
    explicit Pack(const QString &path) : m_path(path)
    {
        if (QFileInfo(path).isDir())
            return;
        try {
            m_zip = std::make_unique<ZipFile>(path);
        } catch (const std::exception &e) {
            fail(tr("%1 is not a pack: %2").arg(path, QString::fromLocal8Bit(e.what())));
        }
    }
    QStringList top() const { return m_zip ? m_zip->names().filter(QRegularExpression(QStringLiteral("^[^/]+$"))) : QDir(m_path).entryList(QDir::Files); }
    QByteArray read(QString name) const
    {
        name.replace(QLatin1Char('\\'), QLatin1Char('/'));
        name = QDir::cleanPath(name);
        if (name.startsWith(QLatin1String("../")) || name.startsWith(QLatin1Char('/')))
            fail(tr("%1 refers to a file outside of itself").arg(m_path));
        if (m_zip) {
            if (!m_zip->contains(name))
                fail(tr("%1 has no %2").arg(m_path, name));
            try {
                return m_zip->read(name);
            } catch (const std::exception &e) {
                fail(tr("%1 in %2 cannot be read: %3").arg(name, m_path, QString::fromLocal8Bit(e.what())));
            }
        }
        QFile file(m_path + QLatin1Char('/') + name);
        if (!file.open(QIODevice::ReadOnly))
            fail(tr("%1 has no %2").arg(m_path, name));
        return file.readAll();
    }
    QByteArray description() const
    {
        for (const QString &name : top())
            if (name.endsWith(QLatin1String(".pdsc"), Qt::CaseInsensitive))
                return read(name);
        fail(tr("%1 is not a CMSIS pack").arg(m_path));
    }

private:
    QString m_path;
    std::unique_ptr<ZipFile> m_zip;
};

struct Algorithm {
    QString file, core;
    uint32_t start = 0, size = 0, ramStart = 0, ramSize = 0;
    bool standard = true;
};
struct Memory {
    uint32_t start = 0, size = 0;
};
// What a chip inherits from its family.
struct Level {
    QString vendor;
    QStringList cores;
    QList<Algorithm> algorithms;
    QList<Memory> ram;
    QList<QPair<QString, QString>> registers; // file and core
};

uint32_t number(const QXmlStreamAttributes &a, const char *name) { return a.value(QLatin1String(name)).toString().toUInt(nullptr, 0); }

// Calls `found` with every chip and all that applies to it.
void readChips(const QByteArray &xml, const std::function<void(const QString &, const Level &)> &found)
{
    using Chips = std::vector<std::pair<QString, Level>>;
    QXmlStreamReader r(xml);
    // What a level says applies to all chips in it, also if it says so after them.
    const std::function<Chips(const QString &, const QString &)> read = [&](const QString &chip, const QString &vendor) {
        Level own;
        own.vendor = vendor;
        Chips chips;
        bool divided = false;
        while (r.readNextStartElement()) {
            const auto name = r.name();
            const auto a = r.attributes();
            const auto is = [&](const char *s) { return name == QLatin1String(s); };
            const auto text = [&](const char *s) { return a.value(QLatin1String(s)).toString(); };
            if (is("family") || is("subFamily") || is("device") || is("variant")) {
                divided = divided || is("variant");
                auto below = read(is("device") ? text("Dname") : is("variant") ? text("Dvariant") : QString(), text("Dvendor").section(QLatin1Char(':'), 0, 0));
                std::move(below.begin(), below.end(), std::back_inserter(chips));
                continue;
            }
            if (is("processor") && a.hasAttribute(QLatin1String("Pname")))
                own.cores << text("Pname");
            if (is("algorithm") && (!a.hasAttribute(QLatin1String("style")) || text("style") == QLatin1String("Keil")))
                own.algorithms << Algorithm{text("name"), text("Pname"), number(a, "start"), number(a, "size"), number(a, "RAMstart"), number(a, "RAMsize"),
                                            text("default") == QLatin1String("1") || text("default") == QLatin1String("true")};
            if (is("memory") && (text("access").contains(QLatin1Char('w')) || text("id").contains(QLatin1String("RAM"))))
                own.ram << Memory{number(a, "start"), number(a, "size")};
            if (is("debug") && a.hasAttribute(QLatin1String("svd")))
                own.registers << qMakePair(text("svd"), text("Pname"));
            r.skipCurrentElement();
        }
        if (!chip.isEmpty() && !divided)
            return Chips{{chip, own}};
        for (auto &[name, level] : chips) {
            if (level.vendor.isEmpty())
                level.vendor = own.vendor;
            level.cores = own.cores + level.cores;
            level.algorithms = own.algorithms + level.algorithms;
            level.ram = own.ram + level.ram;
            level.registers = own.registers + level.registers;
        }
        return chips;
    };
    while (!r.atEnd() && !r.hasError())
        if (r.readNext() == QXmlStreamReader::StartElement && r.name() == QLatin1String("devices"))
            for (const auto &[name, level] : read({}, {}))
                found(name, level);
    if (r.hasError())
        fail(tr("the pack's description cannot be read: %1").arg(r.errorString()));
}

} // namespace

QStringList findPacks(const QStringList &extra)
{
    QMap<QString, QPair<QVersionNumber, QString>> newest; // by vendor and name
    const auto add = [&](const QString &key, const QString &version, const QString &path) {
        const auto v = QVersionNumber::fromString(version);
        if (auto &best = newest[key]; best.second.isEmpty() || best.first < v)
            best = {v, path};
    };
    // Both are VENDOR/NAME/VERSION, once as a file and once as a folder.
    const QString share = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
#ifdef Q_OS_WIN
    const QString data = share + QStringLiteral("/cmsis-pack-manager/cmsis-pack-manager"), usual = share + QStringLiteral("/Arm/Packs");
#else
    const QString data = share + QStringLiteral("/cmsis-pack-manager"), usual = QDir::homePath() + QStringLiteral("/.cache/arm/packs");
#endif
    const QString root = qEnvironmentVariable("CMSIS_PACK_ROOT", usual);
    for (const QString &top : {data, root})
        for (const QString &vendor : QDir(top).entryList(QDir::Dirs | QDir::NoDotAndDotDot))
            for (const QString &name : QDir(top + QLatin1Char('/') + vendor).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
                const QDir versions(top + QLatin1Char('/') + vendor + QLatin1Char('/') + name);
                for (const auto &v : versions.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot))
                    if (v.isFile() ? v.suffix() == QLatin1String("pack") : !QDir(v.filePath()).entryList({QStringLiteral("*.pdsc")}).isEmpty())
                        add(vendor + QLatin1Char('/') + name, v.isFile() ? v.completeBaseName() : v.fileName(), v.filePath());
            }
    QStringList packs = {QStringLiteral(":/bmdebug/packs/rp2350"), QStringLiteral(":/bmdebug/packs/esp32c6")}; // our own, in the program itself
    for (const auto &p : newest)
        packs << p.second;
    for (const QString &p : extra)
        if (QFileInfo::exists(p) && !packs.contains(p))
            packs << p;
    return packs;
}

std::vector<Chip> chipsIn(const QString &path)
{
    std::vector<Chip> chips;
    readChips(Pack(path).description(), [&](const QString &name, const Level &level) { chips.push_back({name, level.vendor, path}); });
    return chips;
}

namespace {

Level levelOf(const Chip &chip, const Pack &pack)
{
    std::optional<Level> level;
    readChips(pack.description(), [&](const QString &name, const Level &l) {
        if (name == chip.name)
            level = l;
    });
    if (!level)
        fail(tr("%1 is not in its pack any more").arg(chip.name));
    return *level;
}

} // namespace

Chip ownChip(const QString &name)
{
    const QString pack = QStringLiteral(":/bmdebug/packs/") + name.toLower().remove(QLatin1Char('-'));
    for (const Chip &c : chipsIn(pack))
        if (c.name == name)
            return c;
    fail(tr("%1 is not in its pack any more").arg(name));
}

QByteArray registerDescription(const Chip &chip)
{
    if (!chip.pack.endsWith(QLatin1String(".pack"), Qt::CaseInsensitive) && QFileInfo(chip.pack).isFile()) { // the description itself
        QFile file(chip.pack);
        if (!file.open(QIODevice::ReadOnly))
            fail(tr("cannot read %1: %2").arg(chip.pack, file.errorString()));
        return file.readAll();
    }
    const Pack pack(chip.pack);
    const Level level = levelOf(chip, pack);
    // The chip's own comes after that of its family.
    for (auto it = level.registers.crbegin(); it != level.registers.crend(); ++it)
        if (it->second.isEmpty() || level.cores.isEmpty() || it->second == level.cores.front())
            return pack.read(it->first);
    fail(tr("the pack has no description of the registers of %1").arg(chip.name));
}

std::vector<probe::FlashAlgorithm> flashAlgorithms(const Chip &chip)
{
    const Pack pack(chip.pack);
    const std::optional<Level> level = levelOf(chip, pack);
    // Those marked as the default ones, or all if none is.
    const bool marked = std::any_of(level->algorithms.begin(), level->algorithms.end(), [](const auto &a) { return a.standard; });
    std::vector<probe::FlashAlgorithm> list;
    QString problem;
    for (const Algorithm &a : level->algorithms) {
        if ((marked && !a.standard) || (!a.core.isEmpty() && !level->cores.isEmpty() && a.core != level->cores.front()))
            continue;
        try {
            const QByteArray flm = pack.read(a.file);
            auto algorithm = probe::readFlashAlgorithm({reinterpret_cast<const uint8_t *>(flm.data()), size_t(flm.size())});
            algorithm.start = a.start;
            if (a.size)
                algorithm.size = a.size;
            algorithm.ramStart = a.ramStart;
            algorithm.ramSize = a.ramSize;
            for (const Memory &m : level->ram) // the pack may set aside little or nothing
                if (!a.ramSize ? !algorithm.ramSize : a.ramStart >= m.start && a.ramStart - m.start < m.size) {
                    algorithm.ramStart = a.ramSize ? a.ramStart : m.start;
                    algorithm.ramSize = std::min<uint32_t>(m.size - (algorithm.ramStart - m.start), 64 * 1024);
                    // At the end of the RAM there can be less than it takes. The routines run anywhere, so go down then.
                    if (const uint32_t need = (algorithm.ramNeeded() + 7) & ~7u; algorithm.ramSize < need && need <= m.size) {
                        algorithm.ramStart = (m.start + m.size - need) & ~7u;
                        algorithm.ramSize = m.start + m.size - algorithm.ramStart;
                    }
                }
            if (algorithm.ramSize)
                list.push_back(std::move(algorithm));
        } catch (const std::exception &e) {
            problem = QString::fromLocal8Bit(e.what());
        }
    }
    if (list.empty())
        fail(problem.isEmpty() ? tr("the pack has no flash routines for %1").arg(chip.name) : problem);
    return list;
}
