// Parser for the output of GDB's machine interface.
#pragma once
#include <QString>
#include <QVariantMap>

struct MiRecord {
    enum class Kind { Result, Exec, Notify, Console, Other };
    Kind kind = Kind::Other;
    int token = -1;
    QString name;      // "done", "error", "stopped", "breakpoint-modified", ...
    QVariantMap data;  // tuples are maps, lists are lists; "[a=1,a=2]" loses its keys
    QString text;      // Console
};

MiRecord parseMi(const QByteArray &line);
// Quotes a string for use in a command.
QString miQuote(const QString &text);
