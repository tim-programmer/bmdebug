#include "app/mi.h"

namespace {

struct Parser {
    const QByteArray &s;
    qsizetype i;

    char peek() const { return i < s.size() ? s[i] : '\0'; }
    bool take(char c) { return peek() == c ? (i++, true) : false; }

    QByteArray word()
    {
        const qsizetype start = i;
        while (i < s.size() && (std::isalnum(static_cast<unsigned char>(s[i])) || s[i] == '-' || s[i] == '_'))
            i++;
        return s.mid(start, i - start);
    }

    QString string()
    {
        QByteArray out;
        take('"');
        while (i < s.size() && s[i] != '"') {
            if (s[i] != '\\' || i + 1 >= s.size()) {
                out += s[i++];
                continue;
            }
            const char c = s[i + 1];
            i += 2;
            if (c >= '0' && c <= '7') { // octal, which is how non-ASCII bytes arrive
                int v = c - '0';
                for (int n = 0; n < 2 && peek() >= '0' && peek() <= '7'; n++)
                    v = v * 8 + (s[i++] - '0');
                out += char(v);
            } else {
                out += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'a' ? '\a' : c == 'e' ? '\033' : c;
            }
        }
        take('"');
        return QString::fromUtf8(out);
    }

    QVariant value()
    {
        if (peek() == '"')
            return string();
        if (take('{')) {
            const QVariantMap m = results();
            take('}');
            return m;
        }
        if (take('[')) {
            QVariantList list;
            while (i < s.size() && !take(']')) {
                if (peek() != '"' && peek() != '{' && peek() != '[') {
                    word();
                    if (!take('='))
                        break; // not something GDB sends
                }
                list << value();
                take(',');
            }
            return list;
        }
        i = s.size();
        return {};
    }

    QVariantMap results()
    {
        QVariantMap map;
        while (i < s.size() && peek() != '}') {
            const QString key = QString::fromLatin1(word());
            if (key.isEmpty() || !take('='))
                break;
            map[key] = value();
            take(',');
        }
        return map;
    }
};

} // namespace

MiRecord parseMi(const QByteArray &line)
{
    MiRecord r;
    qsizetype i = 0;
    while (i < line.size() && line[i] >= '0' && line[i] <= '9')
        i++;
    if (i > 0)
        r.token = line.left(i).toInt();
    if (i >= line.size())
        return r;
    Parser p{line, i + 1};
    switch (line[i]) {
    case '^': r.kind = MiRecord::Kind::Result; break;
    case '*': r.kind = MiRecord::Kind::Exec; break;
    case '=': r.kind = MiRecord::Kind::Notify; break;
    case '~': r.kind = MiRecord::Kind::Console; r.text = p.string(); return r;
    case '&': r.kind = MiRecord::Kind::Log; r.text = p.string(); return r;
    default: return r;
    }
    r.name = QString::fromLatin1(p.word());
    if (p.take(','))
        r.data = p.results();
    return r;
}

QString miQuote(const QString &text)
{
    QString out = text;
    out.replace(QLatin1Char('\\'), QStringLiteral("\\\\")).replace(QLatin1Char('"'), QStringLiteral("\\\""));
    return QLatin1Char('"') + out + QLatin1Char('"');
}
