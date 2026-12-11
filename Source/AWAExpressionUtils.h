#pragma once

#include <memory>
#include <string>

// Small arithmetic expression compiler/evaluator, built for Value's Rule= expressions
// (ex: "PotionMagnitude*Global:ToxicityMagnitudeMult") but generic (no dependency on
// AWAConfigManager or the Value system).
//
// Supports: + - * / with normal precedence, unary +/-, parentheses, numeric literals, named
// variables (supplied per evaluation via IVariableContext), Global:EditorID references (re-read
// from RE::TESGlobal on every Evaluate() so MCM sliders apply live), max(a,b)/min(a,b) and
// round(x)/floor(x)/ceil(x).
//
// Deliberately NOT a scripting language: no if/while/switch, assignment or custom functions.
// Anything more complex belongs in C++ or Papyrus, not in an expression string.
namespace Expression {

    // Supplies named variables for one evaluation (ex: "PotionMagnitude", "CurrentValue").
    // GetVariable() returns false for an unknown name; Evaluate() then uses 0 and logs a warning.
    class IVariableContext {
    public:
        virtual ~IVariableContext() = default;

        virtual bool GetVariable(const std::string& name, float& outValue) const = 0;
    };

    struct Node;

    // A parsed, ready-to-evaluate expression. Compile once and reuse for every Evaluate().
    // Move-only; a default-constructed instance is invalid until Compile() succeeds into it.
    class CompiledExpression {
    public:
        CompiledExpression();
        CompiledExpression(CompiledExpression&&) noexcept;
        CompiledExpression& operator=(CompiledExpression&&) noexcept;
        CompiledExpression(const CompiledExpression&) = delete;
        CompiledExpression& operator=(const CompiledExpression&) = delete;
        ~CompiledExpression();

        bool IsValid() const;

    private:
        friend bool Compile(const std::string& text, CompiledExpression& outExpression);
        friend float Evaluate(const CompiledExpression& expression, const IVariableContext& context);

        std::unique_ptr<Node> root;
    };

    // Parses text into outExpression. Returns false (logging why: unexpected token, unmatched
    // parentheses, unknown function, wrong argument count, trailing garbage) on malformed input,
    // leaving outExpression invalid; callers should drop that Rule=.
    bool Compile(const std::string& text, CompiledExpression& outExpression);

    // Evaluates a compiled expression. Returns 0.0f for an invalid/uncompiled one.
    float Evaluate(const CompiledExpression& expression, const IVariableContext& context);

}
