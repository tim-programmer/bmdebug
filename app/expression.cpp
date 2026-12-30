#include "app/expression.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <stdexcept>

static constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

class ExpressionParser {
    using Op = Expression::Op;

public:
    ExpressionParser(std::string_view text, const std::function<std::optional<probe::Variable>(const std::string &)> &find, Expression &out)
        : m_text(text), m_find(find), m_out(out) { }

    void run()
    {
        binary(0);
        space();
        if (m_at < m_text.size())
            fail("does not fit after what comes before it");
    }

private:
    struct Binary {
        std::string_view text;
        int level;
        Op op;
    };
    // The longer ones first, so that they are not taken for the shorter.
    static constexpr Binary kBinary[] = {
        {"<<", 6, Op::Left}, {">>", 6, Op::Right}, {"<=", 5, Op::LessEqual}, {">=", 5, Op::GreaterEqual}, {"==", 4, Op::Equal},
        {"!=", 4, Op::NotEqual}, {"<", 5, Op::Less}, {">", 5, Op::Greater}, {"|", 1, Op::Or}, {"^", 2, Op::Xor}, {"&", 3, Op::And},
        {"+", 7, Op::Add}, {"-", 7, Op::Subtract}, {"*", 8, Op::Multiply}, {"/", 8, Op::Divide}, {"%", 8, Op::Remainder}};
    struct Function {
        std::string_view name;
        int arguments;
        Op op;
    };
    static constexpr Function kFunctions[] = {
        {"abs", 1, Op::Abs}, {"sqrt", 1, Op::Sqrt}, {"sin", 1, Op::Sin}, {"cos", 1, Op::Cos}, {"exp", 1, Op::Exp},
        {"log", 1, Op::Log}, {"log2", 1, Op::Log2}, {"log10", 1, Op::Log10}, {"floor", 1, Op::Floor}, {"min", 2, Op::Min}, {"max", 2, Op::Max}, {"atan2", 2, Op::Atan2}, {"pow", 2, Op::Pow}};

    [[noreturn]] void fail(const std::string &why) const
    {
        const std::string rest(m_text.substr(m_at, 20));
        throw std::runtime_error(rest.empty() ? "something is missing at the end" : "\"" + rest + "\" " + why);
    }
    void space()
    {
        while (m_at < m_text.size() && std::isspace(uint8_t(m_text[m_at])))
            m_at++;
    }
    bool take(std::string_view s)
    {
        space();
        if (!m_text.substr(m_at).starts_with(s))
            return false;
        m_at += s.size();
        return true;
    }
    void emit(Op op) { m_out.m_steps.push_back({op}); }

    void binary(int least)
    {
        unary();
        for (;;) {
            space();
            const std::string_view rest = m_text.substr(m_at);
            if (rest.starts_with("&&") || rest.starts_with("||"))
                fail("cannot be used here. Multiply comparisons instead");
            const auto *b = std::find_if(std::begin(kBinary), std::end(kBinary), [&](const Binary &x) { return rest.starts_with(x.text); });
            if (b == std::end(kBinary) || b->level < least)
                return;
            m_at += b->text.size();
            binary(b->level + 1);
            emit(b->op);
        }
    }
    void unary()
    {
        if (++m_depth > 100)
            throw std::runtime_error("this is nested too deeply");
        if (take("-")) {
            unary();
            emit(Op::Negate);
        } else if (take("+")) {
            unary();
        } else {
            primary();
        }
        m_depth--;
    }
    static bool starts(char c) { return std::isalpha(uint8_t(c)) || c == '_' || c == '$' || uint8_t(c) >= 0x80; }
    static bool continues(char c) { return starts(c) || std::isdigit(uint8_t(c)); }

    void primary()
    {
        if (take("(")) {
            binary(0);
            if (!take(")"))
                fail("should be a closing bracket");
            return;
        }
        space();
        if (m_at >= m_text.size())
            fail("");
        const char c = m_text[m_at];
        if (std::isdigit(uint8_t(c)) || c == '.')
            number();
        else if (starts(c))
            name();
        else
            fail("is not a number or variable");
    }
    void number()
    {
        const char *from = m_text.data() + m_at, *end = m_text.data() + m_text.size();
        double value = 0;
        std::from_chars_result r{};
        if (end - from > 2 && from[0] == '0' && (from[1] == 'x' || from[1] == 'X' || from[1] == 'b' || from[1] == 'B')) {
            uint64_t whole = 0;
            r = std::from_chars(from + 2, end, whole, from[1] == 'x' || from[1] == 'X' ? 16 : 2);
            value = double(whole);
        } else {
            r = std::from_chars(from, end, value);
        }
        if (r.ec != std::errc() || (r.ptr < end && (continues(*r.ptr) || *r.ptr == '.')))
            fail("is not a number");
        m_at = size_t(r.ptr - m_text.data());
        m_out.m_steps.push_back({Op::Number, value});
    }
    void name()
    {
        const size_t from = m_at;
        const auto word = [&] {
            while (m_at < m_text.size() && continues(m_text[m_at]))
                m_at++;
        };
        word();
        const std::string_view first = m_text.substr(from, m_at - from);
        if (take("(")) {
            const auto *f = std::find_if(std::begin(kFunctions), std::end(kFunctions), [&](const Function &x) { return x.name == first; });
            if (f == std::end(kFunctions))
                throw std::runtime_error("there is no function \"" + std::string(first) + "\"");
            for (int i = 0; i < f->arguments; i++) {
                if (i > 0 && !take(","))
                    fail("should be a comma");
                binary(0);
            }
            if (!take(")"))
                fail("should be a closing bracket");
            return emit(f->op);
        }
        m_at = from + first.size();
        // The rest of a path: members, elements and scopes.
        for (;;) {
            const std::string_view rest = m_text.substr(m_at);
            const size_t skip = rest.starts_with("::") ? 2 : rest.starts_with(".") ? 1 : 0;
            if (skip && rest.size() > skip && continues(rest[skip])) {
                m_at += skip;
                word();
                continue;
            }
            const size_t close = rest.starts_with("[") ? rest.find(']') : std::string_view::npos;
            if (close == std::string_view::npos || close == 1 || !std::all_of(rest.begin() + 1, rest.begin() + ptrdiff_t(close), [](char x) { return std::isdigit(uint8_t(x)); }))
                break;
            m_at += close + 1;
        }
        if (m_at + 1 < m_text.size() && m_text[m_at] == ':' && std::isdigit(uint8_t(m_text[m_at + 1]))) // a channel of a stream
            for (m_at++; m_at < m_text.size() && std::isdigit(uint8_t(m_text[m_at]));)
                m_at++;
        const std::string path(m_text.substr(from, m_at - from));
        const auto variable = m_find(path);
        if (!variable)
            throw std::runtime_error("there is no variable \"" + path + "\" that can be plotted");
        auto &inputs = m_out.m_inputs;
        const auto it = std::find(inputs.begin(), inputs.end(), *variable);
        m_out.m_steps.push_back({Op::Input, 0, size_t(it - inputs.begin())});
        if (it == inputs.end())
            inputs.push_back(*variable);
    }

    std::string_view m_text;
    const std::function<std::optional<probe::Variable>(const std::string &)> &m_find;
    Expression &m_out;
    size_t m_at = 0;
    int m_depth = 0;
};

Expression::Expression(std::string_view text, const std::function<std::optional<probe::Variable>(const std::string &)> &find)
{
    std::string tidy;
    for (const char c : text)
        if (!std::isspace(uint8_t(c)))
            tidy += c;
        else if (!tidy.empty() && tidy.back() != ' ')
            tidy += ' ';
    if (!tidy.empty() && tidy.back() == ' ')
        tidy.pop_back();
    ExpressionParser(tidy, find, *this).run();
    if (m_inputs.empty())
        throw std::runtime_error("there is no variable in it");
    m_result = {tidy, 0, probe::Type::F64};
}

double Expression::evaluate(std::span<const double> values) const
{
    if (std::any_of(values.begin(), values.end(), [](double v) { return std::isnan(v); }))
        return kNaN; // also where a comparison would hide it
    auto &s = m_stack;
    s.clear();
    const auto whole = [](double v) { return std::abs(v) < 0x1p63 ? std::optional(int64_t(v)) : std::nullopt; };
    for (const Step &step : m_steps) {
        if (step.op == Op::Number || step.op == Op::Input) {
            s.push_back(step.op == Op::Number ? step.number : values[step.input]);
            continue;
        }
        const double b = s.back();
        double &r = s.back();
        switch (step.op) {
        case Op::Negate: r = -b; continue;
        case Op::Abs: r = std::abs(b); continue;
        case Op::Sqrt: r = std::sqrt(b); continue;
        case Op::Sin: r = std::sin(b); continue;
        case Op::Cos: r = std::cos(b); continue;
        case Op::Exp: r = std::exp(b); continue;
        case Op::Log: r = std::log(b); continue;
        case Op::Log2: r = std::log2(b); continue;
        case Op::Log10: r = std::log10(b); continue;
        case Op::Floor: r = std::floor(b); continue;
        default: break;
        }
        s.pop_back();
        double &a = s.back();
        switch (step.op) {
        case Op::Add: a += b; break;
        case Op::Subtract: a -= b; break;
        case Op::Multiply: a *= b; break;
        case Op::Divide: a /= b; break;
        case Op::Remainder: a = std::fmod(a, b); break;
        case Op::Min: a = std::isnan(a) || std::isnan(b) ? kNaN : std::min(a, b); break;
        case Op::Max: a = std::isnan(a) || std::isnan(b) ? kNaN : std::max(a, b); break;
        case Op::Atan2: a = std::atan2(a, b); break;
        case Op::Pow: a = std::isnan(a) || std::isnan(b) ? kNaN : std::pow(a, b); break; // which has 1 for pow(NaN, 0)
        case Op::And: case Op::Or: case Op::Xor: case Op::Left: case Op::Right: {
            const auto x = whole(a), y = whole(b);
            const bool shift = step.op == Op::Left || step.op == Op::Right;
            if (!x || !y || (shift && (*y < 0 || *y > 62)))
                a = kNaN;
            else if (shift)
                a = step.op == Op::Left ? std::ldexp(double(*x), int(*y)) : double(*x >> *y);
            else
                a = double(step.op == Op::And ? *x & *y : step.op == Op::Or ? *x | *y : *x ^ *y);
            break;
        }
        default: // comparisons
            if (std::isnan(a) || std::isnan(b))
                a = kNaN;
            else
                a = step.op == Op::Less ? a < b : step.op == Op::LessEqual ? a <= b : step.op == Op::Greater ? a > b
                    : step.op == Op::GreaterEqual ? a >= b : step.op == Op::Equal ? a == b : a != b;
        }
    }
    return std::isfinite(s.back()) ? s.back() : kNaN; // such as after a division by zero
}

void addResults(const std::vector<Expression> &expressions, std::vector<probe::Variable> &variables, std::vector<double> &rows)
{
    if (expressions.empty())
        return;
    const size_t before = variables.size() + 1, after = before + expressions.size(), count = rows.size() / before;
    std::vector<std::vector<size_t>> columns; // of the inputs; empty if one is not there
    size_t most = 0;
    for (const auto &e : expressions) {
        auto &c = columns.emplace_back();
        for (const auto &v : e.inputs()) {
            const auto it = std::find(variables.begin(), variables.end(), v);
            if (it == variables.end()) {
                c.clear();
                break;
            }
            c.push_back(size_t(it - variables.begin()) + 1);
        }
        most = std::max(most, c.size());
    }
    std::vector<double> wide(count * after), values(most);
    for (size_t r = 0; r < count; r++) {
        const double *from = &rows[r * before];
        double *to = &wide[r * after];
        std::copy_n(from, before, to);
        for (size_t e = 0; e < expressions.size(); e++) {
            const auto &c = columns[e];
            for (size_t i = 0; i < c.size(); i++)
                values[i] = from[c[i]];
            to[before + e] = c.empty() ? kNaN : expressions[e].evaluate(std::span(values).first(c.size()));
        }
    }
    rows = std::move(wide);
    for (const auto &e : expressions)
        variables.push_back(e.result());
}
