// Takes a program's code apart into instructions, by way of a GDB of its own. That needs no target,
// and one that runs is left alone.
#pragma once
#include <QProcess>
#include <functional>
#include <vector>

class Instructions : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;

    struct Instruction {
        quint32 address = 0;
        QString function; // that it is in
        QString code, text;
    };
    using Ranges = std::vector<std::pair<quint32, quint32>>; // up to and without the second
    // `then` gets an error if there are none. It is not called any more once this is gone.
    void read(const QString &gdb, const QString &elf, const Ranges &ranges, std::function<void(std::vector<Instruction>, QString error)> then);

    static std::vector<Instruction> parse(const QString &output);
};
