#include "app/path_map.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <algorithm>

static bool isWindows(const QString &tidied) { return tidied.size() >= 2 && tidied[0].isLetter() && tidied[1] == QLatin1Char(':'); }

static Qt::CaseSensitivity caseOf(const QString &tidied) { return isWindows(tidied) ? Qt::CaseInsensitive : Qt::CaseSensitive; }

QString PathMap::tidy(const QString &inElf)
{
    static const QRegularExpression drive(QStringLiteral(R"((?:^|[/\\])([A-Za-z]:(?:[/\\]|$)))"));
    static const QRegularExpression share(QStringLiteral(R"((?:^|/)(\\\\[^/\\]+[/\\]))"));
    QString path = inElf.trimmed();
    bool windows = false;
    for (const auto &start : {drive, share}) {
        qsizetype at = -1;
        for (auto it = start.globalMatch(path); it.hasNext();)
            at = it.next().capturedStart(1);
        if (at >= 0) {
            path = path.mid(at);
            windows = true;
        }
    }
    if (windows)
        path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    path = path.isEmpty() ? path : QDir::cleanPath(path);
    if (isWindows(path))
        path[0] = path[0].toUpper();
    return path;
}

// What comes after the folder, if the path is in it.
static std::optional<QString> below(const QString &folder, const QString &path)
{
    if (folder == QLatin1String(".")) // for paths that are relative to nowhere in particular
        return path.startsWith(QLatin1Char('/')) || isWindows(path) ? std::nullopt : std::optional(path);
    const QString start = folder.endsWith(QLatin1Char('/')) ? folder : folder + QLatin1Char('/');
    if (!path.startsWith(start, caseOf(folder)))
        return std::nullopt;
    return path.mid(start.size());
}

// Windows does not mind if a name is written in capitals or not, but here it matters.
static QString findAnyCase(const QString &folder, const QString &rest)
{
    QString path = folder;
    for (const QString &name : rest.split(QLatin1Char('/'))) {
        QString next = path + QLatin1Char('/') + name;
        if (!QFileInfo::exists(next)) {
            const auto entries = QDir(path).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
            const auto it = std::find_if(entries.begin(), entries.end(), [&](const QString &e) { return e.compare(name, Qt::CaseInsensitive) == 0; });
            if (it == entries.end())
                return {};
            next = path + QLatin1Char('/') + *it;
        }
        path = next;
    }
    return path;
}

static QString apply(const PathMap::Rule &rule, const QString &path)
{
    const QString rest = *below(rule.from, path), direct = QDir::cleanPath(rule.to + QLatin1Char('/') + rest);
    if (caseOf(path) == Qt::CaseInsensitive && !QFileInfo::exists(direct))
        if (const QString other = findAnyCase(QDir::cleanPath(rule.to), rest); !other.isEmpty())
            return other;
    return direct;
}

PathMap::PathMap(const std::vector<Rule> &rules, const QString &elf)
{
    for (Rule r : rules) {
        r.from = tidy(r.from);
        r.to = r.to.trimmed();
        if (r.to == QLatin1String("~") || r.to.startsWith(QLatin1String("~/")))
            r.to.replace(0, 1, QDir::homePath());
        if (!r.from.isEmpty() && !r.to.isEmpty() && (r.elf.isEmpty() || r.elf == elf))
            m_rules.push_back(r);
    }
    std::stable_sort(m_rules.begin(), m_rules.end(), [](const Rule &a, const Rule &b) {
        return std::pair(a.from.size(), !a.elf.isEmpty()) > std::pair(b.from.size(), !b.elf.isEmpty());
    });
}

std::optional<PathMap::Rule> PathMap::ruleFor(const QString &inElf) const
{
    const QString path = tidy(inElf);
    std::optional<Rule> first;
    for (const Rule &r : m_rules) {
        if (!below(r.from, path))
            continue;
        if (QFileInfo::exists(apply(r, path)))
            return r;
        if (!first)
            first = r;
    }
    return QFileInfo::exists(path) ? std::nullopt : first;
}

QString PathMap::local(const QString &inElf) const
{
    const QString path = tidy(inElf);
    if (const auto rule = ruleFor(inElf))
        return apply(*rule, path);
    // Windows would put a drive in front of what is absolute on Linux.
    return isWindows(path) || path.isEmpty() || path.startsWith(QLatin1Char('/')) ? path : QFileInfo(path).absoluteFilePath();
}

std::optional<PathMap::Rule> PathMap::learn(const QString &inElf, const QString &local)
{
    const QString path = tidy(inElf);
    QStringList from = path.split(QLatin1Char('/')), to = QDir::cleanPath(local).split(QLatin1Char('/'));
    int same = 0;
    while (!from.isEmpty() && !to.isEmpty() && from.back().compare(to.back(), caseOf(path)) == 0) {
        if (from.size() == 1 && from[0].isEmpty())
            break; // the root
        from.removeLast();
        to.removeLast();
        same++;
    }
    if (same == 0 || from == to)
        return std::nullopt;
    const auto folder = [](const QStringList &parts, bool relative) {
        const QString joined = parts.join(QLatin1Char('/'));
        return joined.isEmpty() ? relative ? QStringLiteral(".") : QStringLiteral("/") : joined;
    };
    return Rule{folder(from, !path.startsWith(QLatin1Char('/'))), folder(to, false), {}};
}

std::optional<QString> PathMap::findIn(const QString &folder, const QString &inElf, int parts)
{
    const QStringList names = tidy(inElf).split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (qsizetype i = 0; i + parts <= names.size(); i++) {
        if (isWindows(names[i]))
            continue;
        const QString path = folder + (folder.endsWith(QLatin1Char('/')) ? QString() : QStringLiteral("/")) + names.mid(i).join(QLatin1Char('/'));
        if (QFileInfo(path).isFile())
            return path;
    }
    return std::nullopt;
}

std::vector<PathMap::Rule> PathMap::suggest(const QStringList &files, const QString &elf, const std::vector<Rule> &known)
{
    QElapsedTimer timer;
    timer.start();
    // The folders around the ELF, but not a server without a share, which can take long.
    QStringList around;
    const QString start = QDir::cleanPath(QFileInfo(elf).absolutePath());
    const qsizetype least = start.startsWith(QStringLiteral("//")) ? 4 : 1;
    for (QStringList parts = start.split(QLatin1Char('/')); parts.size() >= least; parts.removeLast())
        around << (parts.size() == 1 && parts[0].isEmpty() ? QStringLiteral("/") : parts.join(QLatin1Char('/')));

    std::vector<Rule> rules = known, found;
    QSet<QString> tried;
    for (const QString &file : files) {
        const QString path = tidy(file), folder = path.section(QLatin1Char('/'), 0, -2);
        if (tried.contains(folder) || QFileInfo::exists(PathMap(rules, elf).local(file)))
            continue;
        tried << folder;
        for (const QString &place : std::as_const(around)) {
            if (timer.elapsed() > 1000 || found.size() >= 20)
                return found;
            // The name alone could be of another file.
            const auto local = findIn(place, file, 2);
            auto rule = local ? learn(file, *local) : std::nullopt;
            if (!rule)
                continue;
            rule->elf = elf;
            rules.push_back(*rule);
            found.push_back(*rule);
            break;
        }
    }
    return found;
}

std::vector<PathMap::Rule> PathMap::load()
{
    std::vector<Rule> rules;
    for (const QVariant &v : QSettings().value(QStringLiteral("sourcePaths")).toList())
        if (const QStringList r = v.toStringList(); r.size() == 3)
            rules.push_back({r[0], r[1], r[2]});
    return rules;
}

void PathMap::save(const std::vector<Rule> &rules)
{
    QVariantList list;
    for (const Rule &r : rules)
        list << QVariant(QStringList{r.from, r.to, r.elf});
    QSettings().setValue(QStringLiteral("sourcePaths"), list);
}
