#include "app/instructions.h"

#include <QRegularExpression>

std::vector<Instructions::Instruction> Instructions::parse(const QString &output)
{
    // "   0x20020124 <main+4>:\t08 b5\tpush\t{r3, lr}", with names that can have a > in them.
    static const QRegularExpression line(QStringLiteral("^(?:=>)?\\s*0x([0-9a-f]+)(?: <(.*)>)?:\\t([0-9a-f ]+)\\t(.+?)\\s*$"), QRegularExpression::MultilineOption);
    static const QRegularExpression offset(QStringLiteral("\\+\\d+$"));
    std::vector<Instruction> all;
    for (auto it = line.globalMatch(output); it.hasNext();) {
        const auto m = it.next();
        all.push_back({m.captured(1).toUInt(nullptr, 16), m.captured(2).remove(offset), m.captured(3).trimmed(), m.captured(4)});
    }
    return all;
}

void Instructions::read(const QString &gdb, const QString &elf, const Ranges &ranges, std::function<void(std::vector<Instruction>, QString)> then)
{
    QStringList arguments{QStringLiteral("-nx"), QStringLiteral("-q"), QStringLiteral("-batch"), QStringLiteral("-readnever"), // the symbols are enough
                          QStringLiteral("-ex"), QStringLiteral("set style enabled off")};
    for (size_t i = 0; i < ranges.size();) {
        // With what is close, as Windows allows only so much here.
        size_t last = i;
        while (last + 1 < ranges.size() && ranges[last + 1].first >= ranges[last].second && ranges[last + 1].first - ranges[last].second < 256)
            last++;
        arguments << QStringLiteral("-ex") << QStringLiteral("disassemble /r 0x%1,0x%2").arg(ranges[i].first, 0, 16).arg(ranges[last].second, 0, 16);
        i = last + 1;
    }
    auto *process = new QProcess(this);
    const auto done = [process, ranges, then = std::move(then)](const QString &failed) {
        process->disconnect();
        process->deleteLater();
        auto all = parse(QString::fromUtf8(process->readAllStandardOutput()));
        std::erase_if(all, [&](const Instruction &i) {
            return std::none_of(ranges.begin(), ranges.end(), [&](const auto &r) { return i.address >= r.first && i.address < r.second; });
        });
        const QString error = !failed.isEmpty() ? failed : QString::fromUtf8(process->readAllStandardError()).trimmed().section(QLatin1Char('\n'), -1);
        then(all, all.empty() ? error : QString());
    };
    connect(process, &QProcess::finished, this, [done] { done({}); });
    connect(process, &QProcess::errorOccurred, this, [done, process](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            done(process->errorString());
    });
    arguments << elf;
    process->start(gdb, arguments);
}
