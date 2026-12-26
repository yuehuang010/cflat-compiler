#pragma once
#include "platform/GeneratedParser.h" // antlr runtime + generated parser + kTokenEOF
#include "DiagnosticLocalization.h"
#include <string>
#include <vector>
#include <set>
#include <sstream>
#include <fstream>
#include <functional>
#include <string_view>
#include <utility>
#include <cctype>

struct ParseDiagnosticSourceMessage
{
    std::string value;
};

struct ParseDiagnostic
{
    std::string file;
    int line = 0;
    int col  = 0;
    std::string message;
    std::string sourceMessage;
    std::string hint;
};

// The lines of a source file, read again from its stream when a syntax error shows one.
class SourceLines
{
public:
    explicit SourceLines(std::ifstream& stream) : stream_(stream) {}
    const std::vector<std::string>& Get()
    {
        if (read_) return lines_;
        read_ = true;
        stream_.clear();
        stream_.seekg(0);
        for (std::string line; std::getline(stream_, line);) lines_.push_back(line);
        return lines_;
    }

private:
    std::ifstream& stream_;
    std::vector<std::string> lines_;
    bool read_ = false;
};

class CFlatErrorListener : public antlr4::BaseErrorListener
{
public:
    CFlatErrorListener(
        std::string filename, SourceLines& sourceLines,
        std::function<std::string(std::string, std::vector<std::string>)> localizeMessage = {})
        : filename_(std::move(filename)), sourceLines_(sourceLines)
    {
        if (localizeMessage)
            localizeMessage_ = std::move(localizeMessage);
        else
            localizeMessage_ = [](const std::string& englishTemplate,
                                  const std::vector<std::string>& arguments) {
                return DiagnosticLocalization::FormatSourceTemplate(englishTemplate, arguments);
            };
    }

    void syntaxError(antlr4::Recognizer* recognizer, antlr4::Token* offendingSymbol,
                     size_t line, size_t charPositionInLine,
                     const std::string& msg, std::exception_ptr e) override
    {
        if (!reservedKeywordPending_.empty())
        {
            bool reservedCascade = msg.find("cannot understand the code") != std::string::npos
                && msg.find(reservedKeywordPending_) != std::string::npos;
            reservedKeywordPending_.clear();
            if (reservedCascade)
            {
                seenLines_.insert(static_cast<int>(line));
                return;
            }
        }
        if (!seenLines_.insert(static_cast<int>(line)).second)
            return;

        antlr4::Token* diagnosticToken = offendingSymbol;
        ParseDiagnostic d;
        d.file    = filename_;
        d.line    = diagnosticToken ? static_cast<int>(diagnosticToken->getLine())
                                    : static_cast<int>(line);
        d.col     = diagnosticToken
            ? static_cast<int>(diagnosticToken->getCharPositionInLine())
            : static_cast<int>(charPositionInLine);
        static constexpr std::string_view lexerPrefix = "token recognition error at: ";
        int sourceReservedCol = -1;
        std::string reservedSourceMessage;
        std::string reserved = reservedWordFromSource(line, charPositionInLine, sourceReservedCol,
                                                       reservedSourceMessage, msg);
        if (sourceReservedCol >= 0)
            d.col = sourceReservedCol;
        const bool stringExpressionHint = isUnsupportedStringExpression(recognizer, offendingSymbol);
        if (stringExpressionHint)
        {
            const std::string message = "'string' is a type keyword, not an expression; use "
                "'(string)expr' for a NUL-terminated borrow or string_view(ptr, len) "
                "for an explicit-length borrow";
            d.message = localizeMessage_(message, {});
            d.sourceMessage = DiagnosticLocalization::FormatSourceTemplate(message, {});
        }
        else if (msg.rfind(lexerPrefix, 0) == 0)
        {
            std::vector<std::string> arguments{msg.substr(lexerPrefix.size())};
            d.message = localizeMessage_("unexpected character: {}", arguments);
            d.sourceMessage = DiagnosticLocalization::FormatSourceTemplate(
                "found an unexpected character: {}", arguments);
        }
        else if (msg == "unterminated raw string literal")
        {
            d.message = localizeMessage_("unterminated raw string literal", {});
            d.sourceMessage = DiagnosticLocalization::FormatSourceTemplate(
                "unterminated raw string literal", {});
        }
        else if (!reserved.empty())
        {
            d.message = reserved;
            d.sourceMessage = reservedSourceMessage;
        }
        else if (antlr4::Token* scope = scopeSeparatorBefore(recognizer, offendingSymbol))
        {
            // The failed statement names a type with '::': point at the separator.
            d.line = static_cast<int>(scope->getLine());
            d.col = static_cast<int>(scope->getCharPositionInLine());
            const std::string message = "'::' is not a CFlat name separator; spell a namespace "
                "or C++ name with '.', e.g. 'std.vector<int>'";
            d.message = localizeMessage_(message, {});
            d.sourceMessage = DiagnosticLocalization::FormatSourceTemplate(message, {});
        }
        else
        {
            d.message = humanizeMessage(msg);
            if (e)
            {
                try
                {
                    std::rethrow_exception(e);
                }
                catch (const ParseDiagnosticSourceMessage& source)
                {
                    d.sourceMessage = source.value;
                }
                catch (...)
                {
                }
            }
            if (d.sourceMessage.empty())
                d.sourceMessage = d.message;
        }
        d.hint    = reserved.empty() && !stringExpressionHint
            ? buildHint(recognizer, diagnosticToken, e, msg) : std::string();
        diagnostics_.push_back(std::move(d));
    }

    bool hasErrors() const { return !diagnostics_.empty(); }
    const std::vector<ParseDiagnostic>& getDiagnostics() const { return diagnostics_; }

private:
    std::string filename_;
    SourceLines& sourceLines_;
    std::vector<ParseDiagnostic> diagnostics_;
    std::set<int> seenLines_;
    std::string reservedKeywordPending_;
    std::function<std::string(std::string, std::vector<std::string>)> localizeMessage_;

    // `std::vector<int> v`: the '::' of a type-shaped `Identifier :: Identifier <|Identifier` run
    // earlier in the same statement, found by token type (`global::x` is CFlat and keeps its own error).
    static antlr4::Token* scopeSeparatorBefore(antlr4::Recognizer* recognizer,
                                               antlr4::Token* offendingSymbol)
    {
        auto* parser = dynamic_cast<antlr4::Parser*>(recognizer);
        if (parser == nullptr || parser->getTokenStream() == nullptr || offendingSymbol == nullptr)
            return nullptr;
        auto* tokens = parser->getTokenStream();
        const size_t offendingIndex = offendingSymbol->getTokenIndex();
        for (size_t back = 1; back <= 8 && back <= offendingIndex; ++back)
        {
            auto* sep = tokens->get(offendingIndex - back);
            const size_t type = sep->getType();
            if (type == CFlatParser::Semi || type == CFlatParser::LeftBrace || type == CFlatParser::RightBrace)
                return nullptr;
            if (type != CFlatParser::DoubleColon) continue;
            auto* head = offendingIndex - back >= 1 ? tokens->get(offendingIndex - back - 1) : nullptr;
            auto* name = tokens->get(offendingIndex - back + 1);
            // `Name::` at the end of the file has no second token after the separator.
            auto* after = back >= 2 || offendingIndex + 1 < tokens->size()
                ? tokens->get(offendingIndex - back + 2) : nullptr;
            const bool typeShaped = head != nullptr && head->getType() == CFlatParser::Identifier
                && head->getText() != "global"
                && name->getType() == CFlatParser::Identifier && after != nullptr
                && (after->getType() == CFlatParser::Less || after->getType() == CFlatParser::Identifier);
            return typeShaped ? sep : nullptr;
        }
        return nullptr;
    }

    static bool isUnsupportedStringExpression(antlr4::Recognizer* recognizer,
                                             antlr4::Token* offendingSymbol)
    {
        auto* parser = dynamic_cast<antlr4::Parser*>(recognizer);
        if (parser == nullptr || parser->getTokenStream() == nullptr || offendingSymbol == nullptr)
            return false;
        auto* tokens = parser->getTokenStream();
        const size_t offendingIndex = offendingSymbol->getTokenIndex();
        antlr4::Token* keyword = nullptr;
        if (offendingSymbol->getType() == CFlatParser::String)
            keyword = offendingSymbol;
        else if (offendingSymbol->getType() == CFlatParser::Dot && offendingIndex > 0)
        {
            auto* previous = tokens->get(offendingIndex - 1);
            if (previous != nullptr && previous->getType() == CFlatParser::String)
                keyword = previous;
        }
        if (keyword == nullptr) return false;
        auto* next = tokens->get(keyword->getTokenIndex() + 1);
        if (next != nullptr && next->getType() == CFlatParser::LeftParen) return false;
        // `return string` is an expression position; ';' is also expected there (optional value).
        auto* before = keyword->getTokenIndex() > 0 ? tokens->get(keyword->getTokenIndex() - 1) : nullptr;
        const bool afterReturn = before != nullptr && before->getType() == CFlatParser::Return;
        // ';' expected at the keyword: the statement before it lacks its terminator, so `string`
        // starts a declaration, not an expression.
        if (!afterReturn && parser->getExpectedTokens().contains(static_cast<size_t>(CFlatParser::Semi)))
            return false;
        return true;
    }

    static bool isKnownReservedWord(const std::string& word)
    {
        static constexpr const char* words[] = {
            "alignas", "alignof", "annotation", "as", "atomic", "bool", "break", "case",
            "char", "class", "const", "continue", "default", "delete", "do", "double",
            "else", "enum", "extern", "false", "float", "for", "function", "goto", "if",
            "import", "in", "inline", "int", "interface", "is", "long", "move", "namespace",
            "nullptr", "register", "return", "short", "signed", "sizeof", "static", "struct",
            "switch", "true", "typedef", "typeof", "union", "unsigned", "void", "volatile", "while",
            "where"
        };
        for (const char* candidate : words)
            if (word == candidate) return true;
        return false;
    }

    std::string reservedWordFromSource(size_t line, size_t col, int& wordCol,
                                       std::string& sourceMessage, const std::string& parserMessage)
    {
        if (line == 0 || line > sourceLines_.Get().size()) return {};
        const std::string& source = sourceLines_.Get()[line - 1];
        static constexpr const char* typeWords[] = {
            "auto", "bool", "char", "double", "float", "int", "long", "short", "string",
            "signed", "unsigned", "void", "i8", "i16", "i32", "i64", "i128", "u8", "u16", "u32", "u64", "u128", "c8", "c16", "c32", "wchar", "char8_t", "char16_t", "char32_t", "wchar_t"
        };
        auto isTypeWord = [&](const std::string& candidate) {
            for (const char* typeWord : typeWords)
                if (candidate == typeWord) return true;
            return false;
        };
        std::string previousTypeWord;
        size_t previousTypeEnd = 0;
        // Only a declaration-shaped gap counts; delimiters such as ',' or ')' break it.
        auto gapIsDeclarationLike = [&](size_t from, size_t to) {
            if (to <= from) return false;
            for (size_t k = from; k < to; ++k)
                if (source[k] != ' ' && source[k] != '\t' && source[k] != '*'
                    && source[k] != '&' && source[k] != '?' && source[k] != '['
                    && source[k] != ']' && !std::isdigit(static_cast<unsigned char>(source[k])))
                    return false;
            return true;
        };
        for (size_t i = 0; i < source.size(); )
        {
            if (source[i] == '"' || source[i] == '\'')
            {
                char quote = source[i++];
                while (i < source.size())
                {
                    if (source[i] == '\\' && i + 1 < source.size()) { i += 2; continue; }
                    if (source[i++] == quote) break;
                }
                continue;
            }
            if (source[i] == '/' && i + 1 < source.size() && source[i + 1] == '/') break;
            while (i < source.size()
                   && !(std::isalnum(static_cast<unsigned char>(source[i])) || source[i] == '_')
                   && source[i] != '"' && source[i] != '\'')
                ++i;
            if (i == source.size()) break;
            size_t begin = i++;
            while (i < source.size()
                   && (std::isalnum(static_cast<unsigned char>(source[i])) || source[i] == '_'))
                ++i;
            std::string word = source.substr(begin, i - begin);
            if (isKnownReservedWord(word) && !isTypeWord(word) && !previousTypeWord.empty()
                && gapIsDeclarationLike(previousTypeEnd, begin))
            {
                wordCol = static_cast<int>(begin);
                reservedKeywordPending_ = word;
                std::vector<std::string> arguments{word};
                sourceMessage = DiagnosticLocalization::FormatSourceTemplate(
                    "'{}' is a reserved keyword and cannot be used as a name here",
                    arguments) + "; " + humanizeMessage(parserMessage);
                return localizeMessage_(
                    "'{}' is a reserved keyword and cannot be used as a name here",
                    arguments) + "; " + humanizeMessage(parserMessage);
            }
            if (isTypeWord(word))
            {
                previousTypeWord = word;
                previousTypeEnd = i;
            }
        }
        (void)col;
        return {};
    }

    static std::string humanizeMessage(const std::string& msg)
    {
        // Replace ANTLR internal names with readable tokens.
        static const std::pair<std::string, std::string> replacements[] = {
            { "<EOF>",      "end of file" },
            { "token recognition error at:", "unexpected character:" },
        };
        std::string result = msg;
        for (auto& [from, to] : replacements)
        {
            size_t pos = 0;
            while ((pos = result.find(from, pos)) != std::string::npos)
            {
                result.replace(pos, from.size(), to);
                pos += to.size();
            }
        }
        return result;
    }

    // True when the offending token's line already carries a ';' at or after the error column.
    bool statementIsTerminated(antlr4::Token* offendingSymbol) const
    {
        if (offendingSymbol == nullptr) return false;
        int lineIdx = static_cast<int>(offendingSymbol->getLine()) - 1;
        if (lineIdx < 0 || lineIdx >= static_cast<int>(sourceLines_.Get().size())) return false;
        const std::string& srcLine = sourceLines_.Get()[lineIdx];
        int col = static_cast<int>(offendingSymbol->getCharPositionInLine());
        if (col < 0 || col > static_cast<int>(srcLine.size())) return false;
        return srcLine.find(';', static_cast<size_t>(col)) != std::string::npos;
    }

    // The nearest token before the offending one on the default channel (nullptr at the start).
    static antlr4::Token* previousVisibleToken(antlr4::Recognizer* recognizer, antlr4::Token* offendingSymbol)
    {
        auto* parser = dynamic_cast<antlr4::Parser*>(recognizer);
        if (parser == nullptr || parser->getTokenStream() == nullptr || offendingSymbol == nullptr)
            return nullptr;
        auto* tokens = parser->getTokenStream();
        for (size_t i = offendingSymbol->getTokenIndex(); i-- > 0;)
            if (tokens->get(i)->getChannel() == antlr4::Token::DEFAULT_CHANNEL) return tokens->get(i);
        return nullptr;
    }

    // A missing ';' is the fix only when the offending token can begin a statement and the token
    // before it can end one. 'foreach (', 'for (a, b', 'if x:', 'case y =' fail both tests (hunt7 D1).
    static bool missingSemicolonHintFits(antlr4::Recognizer* recognizer, antlr4::Token* offendingSymbol)
    {
        static const std::set<std::string> cannotBegin = { ",", ":", "=>", ")", "]", "=", "==", "!=",
            "<", ">", "<=", ">=", "?", ".", "->", "+=", "-=", "*=", "/=", "%=", "&&", "||", "in", "is", "as", "{" };
        static const std::set<std::string> cannotEndWord = { "foreach", "for", "if", "elif", "while", "case",
            "else", "switch", "is", "as", "in", "do", "new", "delete", "sizeof", "typeof", "struct", "class",
            "enum", "import", "extern", "const", "unsigned", "signed", "int", "long", "char", "bool", "float",
            "double", "void", "byte" };
        if (offendingSymbol == nullptr) return true;
        if (cannotBegin.count(offendingSymbol->getText())) return false;
        antlr4::Token* before = previousVisibleToken(recognizer, offendingSymbol);
        if (before == nullptr) return true;
        const std::string prev = before->getText();
        if (prev.empty()) return true;
        // 'new int[3]' ends a statement at 'int' (h14): the '[' is the array-new suffix, not a new statement.
        if (offendingSymbol->getText() == "[" && cannotEndWord.count(prev) != 0)
            if (antlr4::Token* newToken = previousVisibleToken(recognizer, before);
                newToken != nullptr && newToken->getText() == "new")
                return true;
        const unsigned char first = static_cast<unsigned char>(prev[0]);
        if (std::isalpha(first) || first == '_') return cannotEndWord.count(prev) == 0;
        if (std::isdigit(first) || first == '"' || first == '\'') return true;
        return prev == ")" || prev == "]" || prev == "}" || prev == "++" || prev == "--";
    }

    std::string buildHint(antlr4::Recognizer* recognizer,
                          antlr4::Token* offendingSymbol,
                          std::exception_ptr /*e*/,
                          const std::string& msg)
    {
        // Check for struct-implements-interface before walking the context chain.
        // The parse error fires from ExternalDeclarationContext with the offending
        // token being the interface name (not ':'). Detect by checking whether the
        // source line starts with 'struct' and contains ':' before the error column.
        if (offendingSymbol)
        {
            int lineIdx = static_cast<int>(offendingSymbol->getLine()) - 1;
            int col     = static_cast<int>(offendingSymbol->getCharPositionInLine());
            if (lineIdx >= 0 && lineIdx < static_cast<int>(sourceLines_.Get().size()))
            {
                const std::string& srcLine = sourceLines_.Get()[lineIdx];
                size_t firstNonSpace = srcLine.find_first_not_of(" \t");
                if (firstNonSpace != std::string::npos &&
                    srcLine.substr(firstNonSpace, 6) == "struct")
                {
                    std::string before = srcLine.substr(0, std::min(col, static_cast<int>(srcLine.size())));
                    if (before.find(':') != std::string::npos)
                        return localizeMessage_(
                            "structs cannot implement interfaces; use 'class' instead", {});
                }
            }
        }

        // Walk the rule context chain looking for known grammar rules.
        auto* parser = dynamic_cast<antlr4::Parser*>(recognizer);
        if (!parser) return {};
        antlr4::RuleContext* ctx = parser->getContext();

        bool offendingIsEof = offendingSymbol &&
                              offendingSymbol->getType() == cflat::kTokenEOF;

        bool inHeader = false;
        while (ctx)
        {
            // Check inner (more specific) rules before outer ones.
            if (RuleAs<CFlatParser::SelectionStatementContext>(ctx) ||
                RuleAs<CFlatParser::IterationStatementContext>(ctx))
                inHeader = true;

            if (RuleAs<CFlatParser::ExpressionStatementContext>(ctx) ||
                RuleAs<CFlatParser::StatementContext>(ctx)           ||
                RuleAs<CFlatParser::DeclarationContext>(ctx)         ||
                RuleAs<CFlatParser::BlockItemContext>(ctx))
            {
                // Only when a ';' really is missing: ANTLR says so itself when its recovery
                // inserted one. Otherwise a line that already carries a ';' would send the
                // reader to the previous line looking for a semicolon that is not missing.
                if (msg.find("missing ';'") == std::string::npos
                    && statementIsTerminated(offendingSymbol)) return {};
                if (inHeader || !missingSemicolonHintFits(recognizer, offendingSymbol)) return {};
                return localizeMessage_("missing ';' at end of statement", {});
            }

            if (RuleAs<CFlatParser::ParameterTypeListContext>(ctx))
                return localizeMessage_("check parameter list - missing type or closing ')'?", {});

            if (offendingIsEof &&
                (RuleAs<CFlatParser::CompoundStatementContext>(ctx) ||
                 RuleAs<CFlatParser::BlockItemListContext>(ctx)))
                return localizeMessage_("unclosed '{{' - check for a missing closing brace", {});

            if (RuleAs<CFlatParser::StructDefinitionContext>(ctx)       ||
                RuleAs<CFlatParser::StructOrUnionSpecifierContext>(ctx) ||
                RuleAs<CFlatParser::ClassDefinitionContext>(ctx))
                return localizeMessage_("struct/class definitions require a trailing ';'", {});

            if (RuleAs<CFlatParser::ImportDeclarationContext>(ctx))
                return localizeMessage_("import statements require a trailing ';'", {});

            if (RuleAs<CFlatParser::ProgramDefinitionContext>(ctx))
                return localizeMessage_("program definitions require a trailing ';'", {});

            if (RuleAs<CFlatParser::FunctionDefinitionContext>(ctx))
                return localizeMessage_(
                    "check the function signature - missing return type or parameter type?", {});

            ctx = TreeAs<antlr4::RuleContext>(ctx->parent);
        }

        return {};
    }
};
