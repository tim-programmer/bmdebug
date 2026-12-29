// Arithmetic on variables, such as "(g_a - g_b) * 0.1", to be plotted like one of them.
#pragma once
#include "probe/variables.h"

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Works with real numbers: 1 / 2 is 0.5, and an unsigned 1 - 2 is -1. The operators and their
// order are those of C, without && || ! ~ ?: and assignments.
class Expression {
public:
    // `find` gives the variable of that path, if there is one that can be sampled. Throws
    // std::runtime_error with a reason to show.
    Expression(std::string_view text, const std::function<std::optional<probe::Variable>(const std::string &)> &find);

    // What stands for the result in a History. Its name is the text, tidied up.
    const probe::Variable &result() const { return m_result; }
    const std::vector<probe::Variable> &inputs() const { return m_inputs; } // each once, at least one
    // `values` belong to inputs(). NaN if one of them is, or if there is no result.
    double evaluate(std::span<const double> values) const;

private:
    friend class ExpressionParser;
    enum class Op { Number, Input, Negate, Add, Subtract, Multiply, Divide, Remainder, And, Or, Xor, Left, Right,
                    Less, LessEqual, Greater, GreaterEqual, Equal, NotEqual,
                    Abs, Sqrt, Sin, Cos, Exp, Log, Log2, Log10, Floor, Min, Max, Atan2, Pow };
    struct Step { // works on a stack
        Op op;
        double number = 0;
        size_t input = 0;
    };
    std::vector<Step> m_steps;
    std::vector<probe::Variable> m_inputs;
    probe::Variable m_result;
    mutable std::vector<double> m_stack;
};

// Rows of time plus one value per variable get another column for each expression. Without its
// variables in `variables`, that is all NaN.
void addResults(const std::vector<Expression> &expressions, std::vector<probe::Variable> &variables, std::vector<double> &rows);
