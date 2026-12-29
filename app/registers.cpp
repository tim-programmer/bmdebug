#include "app/registers.h"

#include <QCollator>
#include <QLocale>
#include <QCoreApplication>
#include <QHash>
#include <QSet>
#include <QStringList>
#include <QXmlStreamReader>
#include <algorithm>
#include <optional>
#include <stdexcept>
#include <utility>

namespace {

constexpr size_t kMaxRegisters = 200'000;
constexpr int kMaxDepth = 16;

[[noreturn]] void fail(const QString &why) { throw std::runtime_error(why.toLocal8Bit().toStdString()); }
QString tr(const char *text) { return QCoreApplication::translate("Registers", text); }

// Decimal, 0x..., 0b... or #... for binary. A leading 0 does not make it octal.
std::optional<uint32_t> number(QStringView text)
{
    QString t = text.trimmed().toString().toLower();
    if (t.startsWith(u'+'))
        t.remove(0, 1);
    int base = 10;
    if (t.startsWith(QLatin1String("0x")))
        base = 16, t.remove(0, 2);
    else if (t.startsWith(QLatin1String("0b")))
        base = 2, t.remove(0, 2);
    else if (t.startsWith(u'#'))
        base = 2, t.remove(0, 1);
    bool ok = false;
    const qulonglong v = t.toULongLong(&ok, base);
    return ok && v <= 0xFFFFFFFF ? std::optional(uint32_t(v)) : std::nullopt;
}

// What registers, clusters and peripherals can say, and what they inherit if they do not.
struct Common {
    std::optional<uint32_t> size; // bits
    QString access;
};
struct Repeat {
    uint32_t count = 0, step = 0; // no count: just once
    QString index;
};
struct RawField {
    QString name, description, from, access, readAction, writes, valuesFrom;
    std::optional<uint32_t> bit, width;
    int values = -1;
    Repeat repeat;
};
struct Raw { // a peripheral, cluster or register
    QString name, description, from, readAction, writes;
    Common common;
    std::optional<uint32_t> at;
    Repeat repeat;
    bool cluster = false;
    std::vector<Raw> children;
    std::vector<RawField> fields;
};

class Reader {
public:
    explicit Reader(const QByteArray &svd) : m_xml(svd) { }

    RegisterMap read()
    {
        Common device{32, QStringLiteral("read-write")};
        std::vector<Raw> peripherals;
        if (!m_xml.readNextStartElement() || m_xml.name() != QLatin1String("device"))
            fail(m_xml.hasError() ? tr("the register description cannot be read: %1").arg(m_xml.errorString()) : tr("this is not a register description (SVD)"));
        while (m_xml.readNextStartElement()) {
            if (m_xml.name() == QLatin1String("peripherals")) {
                while (m_xml.readNextStartElement()) {
                    m_peripheral.clear();
                    peripherals.push_back(raw(0));
                }
            } else if (!common(device)) {
                m_xml.skipCurrentElement();
            }
        }
        if (m_xml.hasError())
            fail(tr("the register description cannot be read: %1").arg(m_xml.errorString()));

        QHash<QString, const Raw *> byName;
        for (const Raw &p : peripherals)
            byName.insert(p.name, &p);
        m_all = &byName;
        for (const Raw &p : peripherals)
            for (const auto &[name, offset] : repeated(p.name, p.repeat))
                add(p, name, offset, device);
        QCollator order(QLocale(QLocale::English)); // the language of the system may be "C", which knows no numbers
        order.setNumericMode(true);
        std::stable_sort(m_map.peripherals.begin(), m_map.peripherals.end(), [&](const auto &a, const auto &b) { return order.compare(a.name, b.name) < 0; });
        return std::move(m_map);
    }

private:
    // The same few texts come up again and again.
    QString text()
    {
        const QString t = m_xml.readElementText(QXmlStreamReader::SkipChildElements).simplified();
        const auto it = m_texts.constFind(t);
        return it != m_texts.cend() ? *it : *m_texts.insert(t);
    }
    bool is(const char *name) const { return m_xml.name() == QLatin1String(name); }
    bool common(Common &c)
    {
        if (is("size"))
            c.size = number(text());
        else if (is("access"))
            c.access = text();
        else
            return false;
        return true;
    }
    bool repeat(Repeat &r)
    {
        if (is("dim"))
            r.count = std::min(number(text()).value_or(0), 65536u);
        else if (is("dimIncrement"))
            r.step = number(text()).value_or(0);
        else if (is("dimIndex"))
            r.index = text();
        else
            return false;
        return true;
    }

    Raw raw(int depth)
    {
        Raw r;
        r.cluster = is("cluster");
        r.from = m_xml.attributes().value(QLatin1String("derivedFrom")).toString();
        while (m_xml.readNextStartElement()) {
            if (is("name")) {
                r.name = text();
                if (m_peripheral.isEmpty())
                    m_peripheral = r.name;
            } else if (is("description"))
                r.description = text();
            else if (is("baseAddress") || is("addressOffset"))
                r.at = number(text());
            else if (is("readAction"))
                r.readAction = text();
            else if (is("modifiedWriteValues"))
                r.writes = text();
            else if (is("registers")) {
                while (m_xml.readNextStartElement())
                    child(r, depth);
            } else if (is("register") || is("cluster"))
                child(r, depth);
            else if (is("fields")) {
                while (m_xml.readNextStartElement())
                    r.fields.push_back(field());
            } else if (!common(r.common) && !repeat(r.repeat))
                m_xml.skipCurrentElement();
        }
        return r;
    }

    void child(Raw &parent, int depth)
    {
        if (depth < kMaxDepth && (is("register") || is("cluster")))
            parent.children.push_back(raw(depth + 1));
        else
            m_xml.skipCurrentElement();
    }

    RawField field()
    {
        RawField f;
        f.from = m_xml.attributes().value(QLatin1String("derivedFrom")).toString();
        std::optional<uint32_t> lsb, msb;
        while (m_xml.readNextStartElement()) {
            if (is("name"))
                f.name = text();
            else if (is("description"))
                f.description = text();
            else if (is("bitOffset"))
                f.bit = number(text());
            else if (is("bitWidth"))
                f.width = number(text());
            else if (is("lsb"))
                lsb = number(text());
            else if (is("msb"))
                msb = number(text());
            else if (is("bitRange")) { // [7:4]
                const QString t = text();
                msb = number(QStringView(t).mid(1).split(u':').first());
                lsb = number(QStringView(t).chopped(t.isEmpty() ? 0 : 1).split(u':').last());
            } else if (is("access"))
                f.access = text();
            else if (is("readAction"))
                f.readAction = text();
            else if (is("modifiedWriteValues"))
                f.writes = text();
            else if (is("enumeratedValues"))
                values(f);
            else if (!repeat(f.repeat))
                m_xml.skipCurrentElement();
        }
        if (lsb && msb && *msb >= *lsb) {
            f.bit = lsb;
            f.width = *msb - *lsb + 1;
        }
        return f;
    }

    void values(RawField &f)
    {
        const QString from = m_xml.attributes().value(QLatin1String("derivedFrom")).toString();
        QString name, usage;
        std::vector<RegisterMap::Value> list;
        while (m_xml.readNextStartElement()) {
            if (is("name"))
                name = text();
            else if (is("usage"))
                usage = text();
            else if (is("enumeratedValue")) {
                RegisterMap::Value v{0, {}, {}};
                std::optional<uint32_t> value;
                while (m_xml.readNextStartElement()) {
                    if (is("name"))
                        v.name = text();
                    else if (is("description"))
                        v.description = text();
                    else if (is("value"))
                        value = number(text()); // none if it has bits that do not matter
                    else
                        m_xml.skipCurrentElement();
                }
                if (value && !v.name.isEmpty()) {
                    v.value = *value;
                    list.push_back(std::move(v));
                }
            } else {
                m_xml.skipCurrentElement();
            }
        }
        // There can be one list for reading and one for writing. The former is what is shown.
        if (usage == QLatin1String("write") && f.values >= 0)
            return;
        if (!from.isEmpty()) {
            f.valuesFrom = from;
        } else if (!list.empty()) {
            f.values = int(m_map.values.size());
            m_map.values.push_back(std::move(list));
            if (!name.isEmpty())
                m_valueNames.insert(m_peripheral + QLatin1Char('.') + name, f.values);
        }
    }

    static std::vector<std::pair<QString, uint32_t>> repeated(const QString &name, const Repeat &r)
    {
        if (!r.count)
            return {{name, 0}};
        QStringList index;
        for (const QString &part : r.index.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            const QString p = part.trimmed();
            const auto ends = p.split(QLatin1Char('-'));
            const auto from = number(ends.first()), to = number(ends.last());
            if (ends.size() == 2 && from && to && *to >= *from && *to - *from < r.count) {
                for (uint32_t i = *from; i <= *to; i++)
                    index << QString::number(i);
            } else if (ends.size() == 2 && ends[0].size() == 1 && ends[1].size() == 1) {
                for (char16_t c = ends[0][0].unicode(); c <= ends[1][0].unicode(); c++)
                    index << QString(QChar(c));
            } else {
                index << p;
            }
        }
        std::vector<std::pair<QString, uint32_t>> all;
        for (uint32_t i = 0; i < r.count; i++) {
            QString n = name;
            const QString at = i < uint32_t(index.size()) ? index[i] : QString::number(i);
            all.emplace_back(n.contains(QLatin1String("%s")) ? n.replace(QLatin1String("%s"), at) : n + at, i * r.step);
        }
        return all;
    }

    // Finds "NAME" next to it, or "PERIPHERAL.CLUSTER.NAME".
    const Raw *find(const QString &path, const std::vector<Raw> &siblings) const
    {
        for (const Raw &s : siblings)
            if (s.name == path)
                return &s;
        const QStringList parts = path.split(QLatin1Char('.'));
        const Raw *at = m_all->value(parts.first());
        for (qsizetype i = 1; i < parts.size() && at; i++) {
            const Raw *next = nullptr;
            for (const Raw &c : at->children)
                if (c.name == parts[i])
                    next = &c;
            at = next;
        }
        return at;
    }

    // What `own` says, and what it is derived from says about the rest.
    Raw complete(Raw own, const std::vector<Raw> &siblings, int depth = 0) const
    {
        if (own.from.isEmpty() || depth > kMaxDepth)
            return own;
        const Raw *found = find(own.from, siblings);
        if (!found)
            return own;
        const Raw base = complete(*found, siblings, depth + 1);
        const auto fill = [](auto &to, const auto &from, bool empty) {
            if (empty)
                to = from;
        };
        fill(own.description, base.description, own.description.isEmpty());
        fill(own.readAction, base.readAction, own.readAction.isEmpty());
        fill(own.writes, base.writes, own.writes.isEmpty());
        fill(own.common.size, base.common.size, !own.common.size);
        fill(own.common.access, base.common.access, own.common.access.isEmpty());
        fill(own.at, base.at, !own.at);
        fill(own.children, base.children, own.children.empty());
        fill(own.fields, base.fields, own.fields.empty());
        return own;
    }

    static Common inherit(Common own, const Common &from)
    {
        if (!own.size)
            own.size = from.size;
        if (own.access.isEmpty())
            own.access = from.access;
        return own;
    }

    void add(const Raw &p, const QString &name, uint32_t offset, const Common &device)
    {
        const Raw raw = complete(p, {});
        RegisterMap::Peripheral to;
        to.name = name;
        to.description = raw.description;
        to.base = raw.at.value_or(0) + offset;
        // Lists of values are named within the peripheral that they were read in.
        m_origin = p.name;
        int steps = 0;
        for (const Raw *at = &p; !at->from.isEmpty() && at->children.empty();) {
            at = m_all->value(at->from);
            if (!at || ++steps > kMaxDepth) // not in circles
                break;
            m_origin = at->name;
        }
        addRegisters(raw.children, {}, to.base, inherit(raw.common, device), to, 0);
        std::stable_sort(to.registers.begin(), to.registers.end(), [](const auto &a, const auto &b) { return a.address < b.address; });
        m_map.peripherals.push_back(std::move(to));
    }

    void addRegisters(const std::vector<Raw> &children, const QString &prefix, uint32_t base, const Common &above, RegisterMap::Peripheral &to, int depth)
    {
        if (depth > kMaxDepth)
            return;
        for (const Raw &c : children) {
            const Raw r = complete(c, children);
            const Common common = inherit(r.common, above);
            for (const auto &[name, offset] : repeated(r.name, r.repeat)) {
                const uint32_t at = base + r.at.value_or(0) + offset;
                if (r.cluster) {
                    addRegisters(r.children, prefix + name + QLatin1Char('.'), at, common, to, depth + 1);
                    continue;
                }
                if (++m_count > kMaxRegisters)
                    fail(tr("the register description has too many registers"));
                addRegister(r, prefix + name, at, common, to);
            }
        }
    }

    static bool readable(const QString &access) { return !access.startsWith(QLatin1String("write")); }
    static bool writable(const QString &access) { return access != QLatin1String("read-only"); }

    void addRegister(const Raw &r, const QString &name, uint32_t at, const Common &common, RegisterMap::Peripheral &to)
    {
        RegisterMap::Register reg;
        reg.name = name;
        reg.description = r.description;
        reg.address = at;
        const uint32_t bits = common.size.value_or(32);
        reg.size = bits <= 8 ? 1 : bits <= 16 ? 2 : 4;
        if (at % reg.size || bits > 32)
            return; // there is no such access
        reg.readable = readable(common.access);
        reg.writable = writable(common.access);
        reg.readChanges = !r.readAction.isEmpty();
        for (const RawField &own : r.fields) {
            RawField f = own;
            if (!f.from.isEmpty())
                for (const RawField &other : r.fields)
                    if (other.name == f.from.section(QLatin1Char('.'), -1) && &other != &own) {
                        f = other;
                        f.name = own.name;
                        f.bit = own.bit ? own.bit : other.bit;
                        f.repeat = own.repeat;
                        if (!own.description.isEmpty())
                            f.description = own.description;
                    }
            for (const auto &[fieldName, offset] : repeated(f.name, f.repeat)) {
                RegisterMap::Field field;
                const uint32_t bit = f.bit.value_or(0) + offset, width = f.width.value_or(1);
                if (bit >= 32 || width == 0 || width > 32 - bit)
                    continue;
                field.name = fieldName;
                field.description = f.description;
                field.bit = uint8_t(bit);
                field.width = uint8_t(width);
                const QString access = f.access.isEmpty() ? common.access : f.access;
                field.readable = readable(access);
                field.writable = writable(access);
                const QString writes = f.writes.isEmpty() ? r.writes : f.writes;
                field.keep = writes.startsWith(QLatin1String("zeroTo")) ? RegisterMap::Field::Keep::One
                             : writes.isEmpty() || writes == QLatin1String("modify") ? RegisterMap::Field::Keep::AsRead
                                                                                    : RegisterMap::Field::Keep::Zero;
                field.values = f.values;
                if (field.values < 0 && !f.valuesFrom.isEmpty()) {
                    const QString last = f.valuesFrom.section(QLatin1Char('.'), -1), first = f.valuesFrom.section(QLatin1Char('.'), 0, 0);
                    field.values = m_valueNames.value(m_origin + QLatin1Char('.') + last, m_valueNames.value(first + QLatin1Char('.') + last, -1));
                }
                reg.readChanges = reg.readChanges || !f.readAction.isEmpty();
                reg.fields.push_back(std::move(field));
            }
        }
        // A register is as readable as any part of it.
        const auto any = [&](auto member) { return std::any_of(reg.fields.begin(), reg.fields.end(), [&](const auto &f) { return f.*member; }); };
        if (!reg.fields.empty() && r.common.access.isEmpty()) {
            reg.readable = any(&RegisterMap::Field::readable);
            reg.writable = any(&RegisterMap::Field::writable);
        }
        std::stable_sort(reg.fields.begin(), reg.fields.end(), [](const auto &a, const auto &b) { return a.bit < b.bit; });
        to.registers.push_back(std::move(reg));
    }

    QXmlStreamReader m_xml;
    RegisterMap m_map;
    QSet<QString> m_texts;
    QString m_peripheral, m_origin;
    QHash<QString, int> m_valueNames;
    const QHash<QString, const Raw *> *m_all = nullptr;
    size_t m_count = 0;
};

} // namespace

RegisterMap readRegisterMap(const QByteArray &svd) { return Reader(svd).read(); }

uint32_t withField(const RegisterMap::Register &r, const RegisterMap::Field &field, uint32_t now, uint32_t value)
{
    uint32_t to = now;
    for (const auto &f : r.fields)
        if (f.keep != RegisterMap::Field::Keep::AsRead)
            to = f.keep == RegisterMap::Field::Keep::One ? to | f.mask() : to & ~f.mask();
    return (to & ~field.mask()) | (value << field.bit & field.mask());
}
