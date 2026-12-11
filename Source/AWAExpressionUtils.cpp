#include "AWAExpressionUtils.h"

#include <atomic>
#include <cctype>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "AWAConfigLog.h"
#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace Expression {

    enum class NodeType { Number, Variable, Global, Add, Sub, Mul, Div, Negate, Call };

    struct Node {
        NodeType type = NodeType::Number;

        float number = 0.0f;         // Number
        std::string name;            // Variable name / function name (Call)
        std::string globalEditorID;  // Global

        // Resolved lazily on first Evaluate(), then reused: the actual value (->value) is still re-read every
        // time, so MCM changes take effect live; only the pointer lookup is cached. triedResolveGlobal stays true
        // after a failed lookup too (a Global's existence doesn't change mid-session, no point retrying).
        // Atomic because one compiled expression can be evaluated from several threads.
        mutable std::atomic<RE::TESGlobal*> cachedGlobal{nullptr};
        mutable std::atomic<bool> triedResolveGlobal{false};

        std::unique_ptr<Node> left;               // binary ops
        std::unique_ptr<Node> right;              // binary ops
        std::unique_ptr<Node> child;              // Negate
        std::vector<std::unique_ptr<Node>> args;  // Call
    };

}  // namespace Expression

namespace {

    using namespace Expression;

    //=========================================================
    // Tokenizer
    //=========================================================

    enum class TokenType { Number, Ident, GlobalRef, Plus, Minus, Star, Slash, LParen, RParen, Comma, End, Invalid };

    struct Token {
        TokenType type = TokenType::End;
        std::string text;
        float number = 0.0f;
    };

    bool IsIdentChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

    class Tokenizer {
    public:
        explicit Tokenizer(const std::string& text) : text_(text) {}

        Token Next() {
            SkipWhitespace();

            if (pos_ >= text_.size()) {
                return {TokenType::End, "", 0.0f};
            }

            char c = text_[pos_];

            switch (c) {
                case '+':
                    pos_++;
                    return {TokenType::Plus, "+", 0.0f};
                case '-':
                    pos_++;
                    return {TokenType::Minus, "-", 0.0f};
                case '*':
                    pos_++;
                    return {TokenType::Star, "*", 0.0f};
                case '/':
                    pos_++;
                    return {TokenType::Slash, "/", 0.0f};
                case '(':
                    pos_++;
                    return {TokenType::LParen, "(", 0.0f};
                case ')':
                    pos_++;
                    return {TokenType::RParen, ")", 0.0f};
                case ',':
                    pos_++;
                    return {TokenType::Comma, ",", 0.0f};
                default:
                    break;
            }

            if (std::isdigit(static_cast<unsigned char>(c)) || c == '.') {
                return ReadNumber();
            }

            if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
                return ReadIdentOrGlobal();
            }

            return {TokenType::Invalid, std::string(1, c), 0.0f};
        }

    private:
        void SkipWhitespace() {
            while (pos_ < text_.size() && std::isspace(static_cast<unsigned char>(text_[pos_]))) {
                pos_++;
            }
        }

        Token ReadNumber() {
            std::size_t start = pos_;

            while (pos_ < text_.size() &&
                   (std::isdigit(static_cast<unsigned char>(text_[pos_])) || text_[pos_] == '.')) {
                pos_++;
            }

            std::string numText = text_.substr(start, pos_ - start);

            try {
                std::size_t parsed = 0;
                float value = std::stof(numText, &parsed);

                if (parsed != numText.size()) {
                    // ex: "1.2.3": stof would silently stop at the second '.'
                    return {TokenType::Invalid, numText, 0.0f};
                }

                return {TokenType::Number, numText, value};
            } catch (...) {
                return {TokenType::Invalid, numText, 0.0f};
            }
        }

        // "Global" immediately followed by ':' becomes its own token (GlobalRef) here, so the parser never has to
        // know that ':' means anything.
        //
        Token ReadIdentOrGlobal() {
            std::size_t start = pos_;

            while (pos_ < text_.size() && IsIdentChar(text_[pos_])) {
                pos_++;
            }

            std::string ident = text_.substr(start, pos_ - start);

            if (ident == "Global" && pos_ < text_.size() && text_[pos_] == ':') {
                pos_++;  // skip ':'

                std::size_t globalStart = pos_;

                while (pos_ < text_.size() && IsIdentChar(text_[pos_])) {
                    pos_++;
                }

                std::string editorID = text_.substr(globalStart, pos_ - globalStart);

                if (editorID.empty()) {
                    return {TokenType::Invalid, "Global:", 0.0f};
                }

                return {TokenType::GlobalRef, editorID, 0.0f};
            }

            return {TokenType::Ident, ident, 0.0f};
        }

        const std::string& text_;
        std::size_t pos_ = 0;
    };

    //=========================================================
    // Recursive-descent parser
    //
    // expression := addsub
    // addsub     := muldiv (('+' | '-') muldiv)*
    // muldiv     := unary (('*' | '/') unary)*
    // unary      := ('-' | '+')? unary | primary
    // primary    := NUMBER | GLOBAL | IDENT | IDENT '(' addsub (',' addsub)* ')' | '(' addsub ')'
    //=========================================================

    class Parser {
    public:
        explicit Parser(const std::string& text) : tokenizer_(text) { Advance(); }

        std::unique_ptr<Node> ParseExpression(bool& ok) {
            ok = true;

            auto node = ParseAddSub(ok);

            if (!ok) {
                return nullptr;
            }

            if (current_.type != TokenType::End) {
                ConfigLog::Get()->error("Unexpected trailing text starting at '{}'", current_.text);
                ok = false;
                return nullptr;
            }

            return node;
        }

    private:
        void Advance() { current_ = tokenizer_.Next(); }

        std::unique_ptr<Node> ParseAddSub(bool& ok) {
            DepthGuard guard(depth_);

            if (depth_ > MAX_NESTING_DEPTH) {
                ConfigLog::Get()->error("Expression is nested too deeply (max {})", MAX_NESTING_DEPTH);
                ok = false;
                return nullptr;
            }

            auto left = ParseMulDiv(ok);

            if (!ok) {
                return nullptr;
            }

            while (current_.type == TokenType::Plus || current_.type == TokenType::Minus) {
                bool isAdd = current_.type == TokenType::Plus;
                Advance();

                auto right = ParseMulDiv(ok);

                if (!ok) {
                    return nullptr;
                }

                auto node = std::make_unique<Node>();
                node->type = isAdd ? NodeType::Add : NodeType::Sub;
                node->left = std::move(left);
                node->right = std::move(right);
                left = std::move(node);
            }

            return left;
        }

        std::unique_ptr<Node> ParseMulDiv(bool& ok) {
            auto left = ParseUnary(ok);

            if (!ok) {
                return nullptr;
            }

            while (current_.type == TokenType::Star || current_.type == TokenType::Slash) {
                bool isMul = current_.type == TokenType::Star;
                Advance();

                auto right = ParseUnary(ok);

                if (!ok) {
                    return nullptr;
                }

                auto node = std::make_unique<Node>();
                node->type = isMul ? NodeType::Mul : NodeType::Div;
                node->left = std::move(left);
                node->right = std::move(right);
                left = std::move(node);
            }

            return left;
        }

        std::unique_ptr<Node> ParseUnary(bool& ok) {
            DepthGuard guard(depth_);

            if (depth_ > MAX_NESTING_DEPTH) {
                ConfigLog::Get()->error("Expression is nested too deeply (max {})", MAX_NESTING_DEPTH);
                ok = false;
                return nullptr;
            }

            if (current_.type == TokenType::Minus) {
                Advance();

                auto operand = ParseUnary(ok);

                if (!ok) {
                    return nullptr;
                }

                auto node = std::make_unique<Node>();
                node->type = NodeType::Negate;
                node->child = std::move(operand);
                return node;
            }

            if (current_.type == TokenType::Plus) {
                Advance();
                return ParseUnary(ok);
            }

            return ParsePrimary(ok);
        }

        std::unique_ptr<Node> ParsePrimary(bool& ok) {
            if (current_.type == TokenType::Number) {
                auto node = std::make_unique<Node>();
                node->type = NodeType::Number;
                node->number = current_.number;
                Advance();
                return node;
            }

            if (current_.type == TokenType::GlobalRef) {
                auto node = std::make_unique<Node>();
                node->type = NodeType::Global;
                node->globalEditorID = current_.text;
                Advance();
                return node;
            }

            if (current_.type == TokenType::Ident) {
                std::string name = current_.text;
                Advance();

                if (current_.type == TokenType::LParen) {
                    return ParseCall(name, ok);
                }

                auto node = std::make_unique<Node>();
                node->type = NodeType::Variable;
                node->name = name;
                return node;
            }

            if (current_.type == TokenType::LParen) {
                Advance();

                auto inner = ParseAddSub(ok);

                if (!ok) {
                    return nullptr;
                }

                if (current_.type != TokenType::RParen) {
                    ConfigLog::Get()->error("Missing closing ')'");
                    ok = false;
                    return nullptr;
                }

                Advance();
                return inner;
            }

            ConfigLog::Get()->error("Unexpected token '{}'",
                                    current_.text.empty() ? "<end of expression>" : current_.text);
            ok = false;
            return nullptr;
        }

        std::unique_ptr<Node> ParseCall(const std::string& name, bool& ok) {
            Advance();  // skip '('

            auto node = std::make_unique<Node>();
            node->type = NodeType::Call;
            node->name = name;

            if (current_.type != TokenType::RParen) {
                while (true) {
                    auto arg = ParseAddSub(ok);

                    if (!ok) {
                        return nullptr;
                    }

                    node->args.push_back(std::move(arg));

                    if (current_.type == TokenType::Comma) {
                        Advance();
                        continue;
                    }

                    break;
                }
            }

            if (current_.type != TokenType::RParen) {
                ConfigLog::Get()->error("Missing ')' in call to '{}'", name);
                ok = false;
                return nullptr;
            }

            Advance();

            const bool isTwoArg = name == "max" || name == "min";
            const bool isOneArg = name == "round" || name == "floor" || name == "ceil";

            if (!isTwoArg && !isOneArg) {
                ConfigLog::Get()->error("Unknown function '{}' (supported: max, min, round, floor, ceil)", name);
                ok = false;
                return nullptr;
            }

            const std::size_t expectedArgs = isTwoArg ? 2 : 1;

            if (node->args.size() != expectedArgs) {
                ConfigLog::Get()->error("'{}' expects {} argument(s), got {}", name, expectedArgs, node->args.size());
                ok = false;
                return nullptr;
            }

            return node;
        }

        static constexpr int MAX_NESTING_DEPTH = 64;

        // Guards against stack overflow on absurd nesting ("((((..." or "-----...") coming from a .ini.
        struct DepthGuard {
            explicit DepthGuard(int& depth) : depth_(depth) { ++depth_; }
            ~DepthGuard() { --depth_; }
            int& depth_;
        };

        Tokenizer tokenizer_;
        Token current_;
        int depth_ = 0;
    };

    //=========================================================
    // Evaluator
    //=========================================================

    float EvaluateNode(const Node* node, const IVariableContext& context) {
        if (!node) {
            return 0.0f;
        }

        switch (node->type) {
            case NodeType::Number:
                return node->number;

            case NodeType::Variable: {
                float value = 0.0f;

                if (!context.GetVariable(node->name, value)) {
                    logger::warn("Unknown expression variable '{}', treating as 0", node->name);
                    return 0.0f;
                }

                return value;
            }

            case NodeType::Global: {
                auto* global = node->cachedGlobal.load();

                if (!global && !node->triedResolveGlobal.load()) {
                    // Two threads may both look it up the first time: harmless (same result), and only the
                    // first one to flip the flag logs the failure.
                    global = RE::TESForm::LookupByEditorID<RE::TESGlobal>(node->globalEditorID);
                    node->cachedGlobal.store(global);

                    if (!node->triedResolveGlobal.exchange(true) && !global) {
                        logger::error("Could not resolve Global '{}' referenced in an expression",
                                      node->globalEditorID);
                    }
                }

                return global ? global->value : 0.0f;
            }

            case NodeType::Add:
                return EvaluateNode(node->left.get(), context) + EvaluateNode(node->right.get(), context);

            case NodeType::Sub:
                return EvaluateNode(node->left.get(), context) - EvaluateNode(node->right.get(), context);

            case NodeType::Mul:
                return EvaluateNode(node->left.get(), context) * EvaluateNode(node->right.get(), context);

            case NodeType::Div: {
                float divisor = EvaluateNode(node->right.get(), context);

                if (divisor == 0.0f) {
                    logger::warn("Division by zero in expression, treating the result as 0");
                    return 0.0f;
                }

                return EvaluateNode(node->left.get(), context) / divisor;
            }

            case NodeType::Negate:
                return -EvaluateNode(node->child.get(), context);

            case NodeType::Call: {
                float a = EvaluateNode(node->args[0].get(), context);

                // 1 argument (validated in ParseCall): round/floor/ceil
                if (node->args.size() == 1) {
                    if (node->name == "round") {
                        return std::round(a);  // halves round away from zero: 2.5 -> 3, -2.5 -> -3
                    }

                    return node->name == "floor" ? std::floor(a) : std::ceil(a);
                }

                float b = EvaluateNode(node->args[1].get(), context);

                return node->name == "max" ? (a > b ? a : b) : (a < b ? a : b);
            }
        }

        return 0.0f;
    }

}  // namespace

Expression::CompiledExpression::CompiledExpression() = default;
Expression::CompiledExpression::CompiledExpression(CompiledExpression&&) noexcept = default;
Expression::CompiledExpression& Expression::CompiledExpression::operator=(CompiledExpression&&) noexcept = default;
Expression::CompiledExpression::~CompiledExpression() = default;

bool Expression::CompiledExpression::IsValid() const { return root != nullptr; }

bool Expression::Compile(const std::string& text, CompiledExpression& outExpression) {
    Parser parser(text);

    bool ok = true;
    auto root = parser.ParseExpression(ok);

    if (!ok || !root) {
        ConfigLog::Get()->error("Failed to compile expression '{}'", text);
        outExpression.root.reset();
        return false;
    }

    outExpression.root = std::move(root);
    return true;
}

float Expression::Evaluate(const CompiledExpression& expression, const IVariableContext& context) {
    return EvaluateNode(expression.root.get(), context);
}