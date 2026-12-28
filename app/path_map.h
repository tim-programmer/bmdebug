// Finds source files that are somewhere else than where the ELF says, because it was built on
// another computer, in a container, or under WSL or Windows.
#pragma once
#include <QString>
#include <QStringList>
#include <optional>
#include <vector>

class PathMap {
public:
    struct Rule {
        QString from, to; // folders
        QString elf;      // only for this program, or for all if empty
        bool operator==(const Rule &) const = default;
    };

    PathMap() = default;
    // Leaves out rules for other programs, and those that are incomplete.
    PathMap(const std::vector<Rule> &rules, const QString &elf);

    // Where the file should be on this computer. Of several rules, the one with the longest
    // folder wins that leads to a file that exists.
    QString local(const QString &inElf) const;
    // Which rule that takes, if any.
    std::optional<Rule> ruleFor(const QString &inElf) const;

    // The path without "..", and with "/" throughout. Debug information has the build folder in
    // front of Windows paths, as in "C:\build/C:\src\main.c", and that is undone too.
    static QString tidy(const QString &inElf);
    static QString fileName(const QString &inElf) { return tidy(inElf).section(QLatin1Char('/'), -1); }
    // The rule that turns one into the other. Nothing if they are not the same file, or if
    // there is nothing to change.
    static std::optional<Rule> learn(const QString &inElf, const QString &local);

    static std::vector<Rule> load(); // from the settings
    static void save(const std::vector<Rule> &rules);

private:
    std::vector<Rule> m_rules; // tidied, longest first
};
