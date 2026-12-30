#include "app/csv.h"

#include <QByteArray>
#include <QIODevice>
#include <algorithm>
#include <charconv>
#include <cmath>

bool writeCsv(const History &h, uint64_t begin, uint64_t end, QIODevice &out)
{
    const auto &vars = h.variables();
    QByteArray text = "time_s";
    for (const auto &v : vars) {
        QByteArray name = QByteArray::fromStdString(v.name);
        if (name.contains(',') || name.contains('"')) // C++ template arguments, for instance
            name = '"' + name.replace("\"", "\"\"") + '"';
        text += ',' + name;
    }
    text += '\n';

    // std::to_chars ignores the locale, so the decimal separator is always a point.
    char number[400];
    const auto put = [&](auto... args) {
        text.append(number, std::to_chars(number, number + sizeof number, args...).ptr - number);
    };
    for (uint64_t i = std::max(begin, h.begin()); i < std::min(end, h.end()); i++) {
        put(h.time(i), std::chars_format::fixed, 9);
        for (size_t v = 0; v < vars.size(); v++) {
            text += ',';
            const double value = h.value(v, i);
            if (std::isnan(value))
                continue;
            if (vars[v].type == probe::Type::F32)
                put(float(value));
            else if (vars[v].type == probe::Type::F64)
                put(value);
            else if (typeSize(vars[v].type) == 8)
                put(value, std::chars_format::fixed, 0);
            else
                put(int64_t(value));
        }
        text += '\n';
        if (text.size() > 1 << 20) {
            if (out.write(text) != text.size())
                return false;
            text.clear();
        }
    }
    return out.write(text) == text.size();
}
