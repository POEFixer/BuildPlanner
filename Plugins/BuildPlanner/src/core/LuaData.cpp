// BuildPlanner - the Lua data reader
// LuaData.cpp - see LuaData.h. One pass over the text: a tokenizer, and a parser that keeps every open
// table on its own stack (a vector, never the call stack). A table's entries wait in two maps (integer
// keys, string keys) until it closes; then it becomes a JSON list or object and moves into its parent.
#include "LuaData.h"

#include <charconv>
#include <cmath>
#include <map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace bp {
namespace {

using json = nlohmann::json;

constexpr size_t kMaxNameBytes = 256;
constexpr size_t kMaxNumberChars = 64;

enum class Tok : uint8_t { End, Name, String, Integer, Float, LBrace, RBrace, LBracket, RBracket, Equals, Comma, Semicolon };

struct Token {
    Tok kind = Tok::End;
    size_t at = 0;          // byte offset of its first character
    std::string text;       // Name: the name; String: the decoded bytes
    int64_t integer = 0;
    double number = 0.0;
};

struct Failure {
    LuaProblem problem = LuaProblem::None;
    size_t at = 0;
    std::string what;       // English, without the position
};

bool IsNameStart(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
bool IsDigit(char c) { return c >= '0' && c <= '9'; }
bool IsNameChar(char c) { return IsNameStart(c) || IsDigit(c); }

// Structurally valid UTF-8 (no overlong forms, no surrogates, nothing above U+10FFFF).
bool ValidUtf8(std::string_view s) {
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t n = 0;
        unsigned char lo = 0x80, hi = 0xBF;
        if (c >= 0xC2 && c <= 0xDF) n = 1;
        else if (c >= 0xE0 && c <= 0xEF) {
            n = 2;
            if (c == 0xE0) lo = 0xA0;
            if (c == 0xED) hi = 0x9F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            n = 3;
            if (c == 0xF0) lo = 0x90;
            if (c == 0xF4) hi = 0x8F;
        } else {
            return false;
        }
        if (s.size() - i <= n) return false;   // the sequence runs past the end
        for (size_t k = 1; k <= n; ++k) {
            const unsigned char d = static_cast<unsigned char>(s[i + k]);
            const unsigned char first = k == 1 ? lo : 0x80, last = k == 1 ? hi : 0xBF;
            if (d < first || d > last) return false;
        }
        i += n + 1;
    }
    return true;
}

class Lexer {
public:
    Lexer(std::string_view text, const LuaLimits& limits, size_t start) : m_s(text), m_pos(start), m_limits(limits) {}

    bool Next(Token& t, Failure& f) {
        if (!SkipSpaceAndComments(f)) return false;
        t = Token{};
        t.at = m_pos;
        if (m_pos >= m_s.size()) return true;   // End
        if (++m_tokens > m_limits.maxTokens)
            return Fail(f, LuaProblem::TooManyTokens, m_pos, "more than " + std::to_string(m_limits.maxTokens) + " tokens");
        const char c = m_s[m_pos];
        switch (c) {
        case '{': t.kind = Tok::LBrace; ++m_pos; return true;
        case '}': t.kind = Tok::RBrace; ++m_pos; return true;
        case '[': {
            size_t k = m_pos + 1;   // "[[" or "[=[": a long string the data never uses
            while (k < m_s.size() && m_s[k] == '=') ++k;
            if (k < m_s.size() && m_s[k] == '[') return Fail(f, LuaProblem::Syntax, m_pos, "a long string");
            t.kind = Tok::LBracket;
            ++m_pos;
            return true;
        }
        case ']': t.kind = Tok::RBracket; ++m_pos; return true;
        case '=': t.kind = Tok::Equals; ++m_pos; return true;
        case ',': t.kind = Tok::Comma; ++m_pos; return true;
        case ';': t.kind = Tok::Semicolon; ++m_pos; return true;
        case '"': return ReadString(t, f);
        default: break;
        }
        if (c == '-' || IsDigit(c)) return ReadNumber(t, f);
        if (IsNameStart(c)) {
            const size_t start = m_pos;
            while (m_pos < m_s.size() && IsNameChar(m_s[m_pos])) ++m_pos;
            if (m_pos - start > kMaxNameBytes) return Fail(f, LuaProblem::Syntax, start, "a name longer than 256 characters");
            t.kind = Tok::Name;
            t.text.assign(m_s.substr(start, m_pos - start));
            return true;
        }
        std::string shown;
        if (static_cast<unsigned char>(c) >= 0x20 && static_cast<unsigned char>(c) < 0x7F) shown = std::string("'") + c + "'";
        else {
            static constexpr char kHex[] = "0123456789ABCDEF";
            shown = std::string("byte 0x") + kHex[(static_cast<unsigned char>(c) >> 4) & 0xF] + kHex[static_cast<unsigned char>(c) & 0xF];
        }
        return Fail(f, LuaProblem::Syntax, m_pos, "an unexpected character " + shown);
    }

private:
    static bool Fail(Failure& f, LuaProblem p, size_t at, std::string what) {
        f.problem = p;
        f.at = at;
        f.what = std::move(what);
        return false;
    }

    bool SkipSpaceAndComments(Failure& f) {
        while (m_pos < m_s.size()) {
            const char c = m_s[m_pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') {
                ++m_pos;
                continue;
            }
            if (c != '-' || m_pos + 1 >= m_s.size() || m_s[m_pos + 1] != '-') return true;
            const size_t start = m_pos;
            m_pos += 2;
            if (m_s.substr(m_pos, 2) == "[[") {
                const size_t end = m_s.find("]]", m_pos + 2);
                if (end == std::string_view::npos) return Fail(f, LuaProblem::Syntax, start, "an unterminated comment");
                m_pos = end + 2;
                continue;
            }
            if (m_pos < m_s.size() && m_s[m_pos] == '[') {   // --[=[ ... ]=]: a long comment the data never uses
                size_t k = m_pos + 1;
                while (k < m_s.size() && m_s[k] == '=') ++k;
                if (k < m_s.size() && m_s[k] == '[') return Fail(f, LuaProblem::Syntax, start, "a long comment with a level");
            }
            while (m_pos < m_s.size() && m_s[m_pos] != '\n') ++m_pos;
        }
        return true;
    }

    bool ReadString(Token& t, Failure& f) {
        const size_t start = m_pos++;
        t.kind = Tok::String;
        std::string& out = t.text;
        while (true) {
            if (m_pos >= m_s.size()) return Fail(f, LuaProblem::BadString, start, "an unterminated string");
            const char c = m_s[m_pos];
            if (c == '"') {
                ++m_pos;
                break;
            }
            if (c == '\n' || c == '\r') return Fail(f, LuaProblem::BadString, m_pos, "a line break inside a string");
            if (static_cast<unsigned char>(c) < 0x20 && c != '\t')
                return Fail(f, LuaProblem::BadString, m_pos, "a control character inside a string");
            if (c != '\\') {
                out.push_back(c);
                ++m_pos;
            } else {
                const size_t esc = m_pos;
                if (m_pos + 1 >= m_s.size()) return Fail(f, LuaProblem::BadString, start, "an unterminated string");
                const char e = m_s[m_pos + 1];
                char v = 0;
                switch (e) {
                case 'n': v = '\n'; break;
                case 't': v = '\t'; break;
                case 'r': v = '\r'; break;
                case 'a': v = '\a'; break;
                case 'b': v = '\b'; break;
                case 'f': v = '\f'; break;
                case 'v': v = '\v'; break;
                case '\\': v = '\\'; break;
                case '"': v = '"'; break;
                case '\'': v = '\''; break;
                default: break;
                }
                if (v != 0) {
                    out.push_back(v);
                    m_pos += 2;
                } else if (IsDigit(e)) {
                    size_t k = m_pos + 1;
                    int value = 0;
                    while (k < m_s.size() && k < m_pos + 4 && IsDigit(m_s[k])) value = value * 10 + (m_s[k++] - '0');
                    if (value > 255) return Fail(f, LuaProblem::BadString, esc, "a decimal escape over 255");
                    out.push_back(static_cast<char>(value));
                    m_pos = k;
                } else {
                    std::string shown(1, e);
                    if (static_cast<unsigned char>(e) < 0x20 || static_cast<unsigned char>(e) >= 0x7F) shown = "?";
                    return Fail(f, LuaProblem::BadString, esc, "an escape the data never uses (\\" + shown + ")");
                }
            }
            if (out.size() > m_limits.maxStringBytes)
                return Fail(f, LuaProblem::BadString, start, "a string longer than " + std::to_string(m_limits.maxStringBytes) + " bytes");
        }
        if (!ValidUtf8(out)) return Fail(f, LuaProblem::BadString, start, "a string that is not UTF-8");
        return true;
    }

    bool ReadNumber(Token& t, Failure& f) {
        const size_t start = m_pos;
        size_t p = m_pos;
        if (m_s[p] == '-') ++p;
        const size_t digitsFrom = p;
        while (p < m_s.size() && IsDigit(m_s[p])) ++p;
        if (p == digitsFrom) return Fail(f, LuaProblem::BadNumber, start, "a minus sign without a number");
        bool integral = true;
        if (p < m_s.size() && m_s[p] == '.') {
            integral = false;
            ++p;
            while (p < m_s.size() && IsDigit(m_s[p])) ++p;
        }
        if (p < m_s.size() && (m_s[p] == 'e' || m_s[p] == 'E')) {
            integral = false;
            ++p;
            if (p < m_s.size() && (m_s[p] == '+' || m_s[p] == '-')) ++p;
            const size_t expFrom = p;
            while (p < m_s.size() && IsDigit(m_s[p])) ++p;
            if (p == expFrom) return Fail(f, LuaProblem::BadNumber, start, "an exponent without digits");
        }
        if (p < m_s.size() && (IsNameChar(m_s[p]) || m_s[p] == '.'))
            return Fail(f, LuaProblem::BadNumber, start, "a number running into other characters (hex numbers are not read)");
        if (p - start > kMaxNumberChars) return Fail(f, LuaProblem::BadNumber, start, "a number longer than 64 characters");
        const char* first = m_s.data() + start;
        const char* last = m_s.data() + p;
        if (integral) {
            int64_t v = 0;
            const auto r = std::from_chars(first, last, v);
            if (r.ec != std::errc() || r.ptr != last) return Fail(f, LuaProblem::BadNumber, start, "an integer out of range");
            t.kind = Tok::Integer;
            t.integer = v;
        } else {
            double v = 0.0;
            const auto r = std::from_chars(first, last, v);
            if (r.ec != std::errc() || r.ptr != last || !std::isfinite(v))
                return Fail(f, LuaProblem::BadNumber, start, "a number that is not finite");
            t.kind = Tok::Float;
            t.number = v;
        }
        m_pos = p;
        return true;
    }

    std::string_view m_s;
    size_t m_pos = 0;
    size_t m_tokens = 0;
    const LuaLimits& m_limits;
};

// One open table: its entries so far and the key of the value being read.
struct Frame {
    std::map<int64_t, json> ints;
    json strs = json::object();
    int64_t next = 1;              // the next positional index
    bool atField = true;           // true: after "{" or a separator; false: after a field
    bool keyIsInt = true;
    int64_t keyInt = 0;
    std::string keyStr;

    void Store(json v, bool isNil) {
        if (keyIsInt) {
            if (isNil) ints.erase(keyInt);
            else ints[keyInt] = std::move(v);
        } else {
            if (isNil) strs.erase(keyStr);
            else strs[keyStr] = std::move(v);
        }
        atField = false;
    }

    json Close() {
        if (strs.empty()) {
            if (ints.empty()) return json::array();
            if (ints.begin()->first == 1 && ints.rbegin()->first == static_cast<int64_t>(ints.size())) {
                json list = json::array();
                for (auto& [k, v] : ints) list.push_back(std::move(v));
                return list;
            }
        }
        json o = std::move(strs);
        for (auto& [k, v] : ints) {
            const std::string key = std::to_string(k);
            if (!o.contains(key)) o[key] = std::move(v);
        }
        return o;
    }
};

LuaJsonResult Convert(std::string_view text, const LuaLimits& limits) {
    LuaJsonResult out;
    Failure f;
    const auto failed = [&out](const Failure& why) {
        out.problem = why.problem;
        out.offset = why.at;
        out.detail = why.what + " at byte " + std::to_string(why.at);
        out.json.clear();
        return out;
    };
    if (text.size() > limits.maxBytes) {
        f.problem = LuaProblem::TooLarge;
        f.what = "a text of " + std::to_string(text.size()) + " bytes, over the limit of " + std::to_string(limits.maxBytes);
        return failed(f);
    }
    const size_t start = text.substr(0, 3) == "\xEF\xBB\xBF" ? 3 : 0;   // a UTF-8 byte order mark
    Lexer lx(text, limits, start);
    Token t;
    if (!lx.Next(t, f)) return failed(f);
    if (t.kind != Tok::Name || t.text != "return") {
        f.problem = LuaProblem::NotData;
        f.at = t.at;
        f.what = "the text does not start with `return`";
        return failed(f);
    }

    std::vector<Frame> stack;
    json root;
    bool haveRoot = false;
    // Places a finished value: into the open table under its key, or as the returned value.
    const auto deliver = [&](json v, bool isNil) {
        if (stack.empty()) {
            root = std::move(v);
            haveRoot = true;
        } else {
            stack.back().Store(std::move(v), isNil);
        }
    };
    // Starts a value at token `v`: opens a table or delivers a scalar. false with `f` set on failure.
    const auto startValue = [&](Token& v) {
        switch (v.kind) {
        case Tok::LBrace:
            if (stack.size() >= limits.maxDepth) {
                f.problem = LuaProblem::TooDeep;
                f.at = v.at;
                f.what = "tables nested deeper than " + std::to_string(limits.maxDepth);
                return false;
            }
            stack.emplace_back();
            return true;
        case Tok::String: deliver(json(std::move(v.text)), false); return true;
        case Tok::Integer: deliver(json(v.integer), false); return true;
        case Tok::Float: deliver(json(v.number), false); return true;
        case Tok::Name:
            if (v.text == "true" || v.text == "false") {
                deliver(json(v.text == "true"), false);
                return true;
            }
            if (v.text == "nil") {
                deliver(json(), true);
                return true;
            }
            break;
        default: break;
        }
        f.problem = LuaProblem::Syntax;
        f.at = v.at;
        f.what = v.kind == Tok::End ? "a value was expected before the end" : "a value was expected";
        return false;
    };
    const auto syntax = [&](const Token& at, const char* what) {
        f.problem = LuaProblem::Syntax;
        f.at = at.at;
        f.what = what;
    };

    if (!lx.Next(t, f)) return failed(f);
    if (!startValue(t)) return failed(f);
    while (!haveRoot) {
        if (!lx.Next(t, f)) return failed(f);
        Frame& top = stack.back();
        if (!top.atField) {
            if (t.kind == Tok::Comma || t.kind == Tok::Semicolon) {
                top.atField = true;
                continue;
            }
            if (t.kind != Tok::RBrace) {
                syntax(t, "`,` or `}` was expected");
                return failed(f);
            }
        }
        if (t.kind == Tok::RBrace) {
            json v = top.Close();
            stack.pop_back();
            deliver(std::move(v), false);
            continue;
        }
        if (t.kind == Tok::LBracket) {   // [key] = value
            Token key;
            if (!lx.Next(key, f)) return failed(f);
            if (key.kind == Tok::String) {
                top.keyIsInt = false;
                top.keyStr = std::move(key.text);
            } else if (key.kind == Tok::Integer) {
                top.keyIsInt = true;
                top.keyInt = key.integer;
            } else {
                f.problem = LuaProblem::BadKey;
                f.at = key.at;
                f.what = "a key that is neither a string nor an integer";
                return failed(f);
            }
            Token close, eq;
            if (!lx.Next(close, f)) return failed(f);
            if (close.kind != Tok::RBracket) {
                syntax(close, "`]` was expected");
                return failed(f);
            }
            if (!lx.Next(eq, f)) return failed(f);
            if (eq.kind != Tok::Equals) {
                syntax(eq, "`=` was expected");
                return failed(f);
            }
            if (!lx.Next(t, f)) return failed(f);
            if (!startValue(t)) return failed(f);
            continue;
        }
        if (t.kind == Tok::Name && t.text != "true" && t.text != "false" && t.text != "nil") {   // name = value
            Token eq;
            if (!lx.Next(eq, f)) return failed(f);
            if (eq.kind != Tok::Equals) {
                syntax(eq, "`=` was expected after a name");
                return failed(f);
            }
            top.keyIsInt = false;
            top.keyStr = std::move(t.text);
            if (!lx.Next(t, f)) return failed(f);
            if (!startValue(t)) return failed(f);
            continue;
        }
        // a positional value
        top.keyIsInt = true;
        top.keyInt = top.next++;
        if (!startValue(t)) return failed(f);
    }
    if (!lx.Next(t, f)) return failed(f);
    if (t.kind != Tok::End) {
        f.problem = LuaProblem::NotData;
        f.at = t.at;
        f.what = "text after the returned value";
        return failed(f);
    }
    out.json = root.dump(-1, ' ', false, json::error_handler_t::replace);
    return out;
}

} // namespace

LuaJsonResult LuaDataToJson(std::string_view text, const LuaLimits& limits) {
    try {
        return Convert(text, limits);
    } catch (const std::bad_alloc&) {
        LuaJsonResult r;
        r.problem = LuaProblem::TooLarge;
        r.detail = "out of memory while reading the data";
        return r;
    } catch (...) {
        LuaJsonResult r;
        r.problem = LuaProblem::Syntax;
        r.detail = "the data could not be read";
        return r;
    }
}

const char* LuaProblemName(LuaProblem problem) {
    switch (problem) {
    case LuaProblem::None: return "none";
    case LuaProblem::TooLarge: return "too large";
    case LuaProblem::NotData: return "not data";
    case LuaProblem::Syntax: return "syntax";
    case LuaProblem::TooDeep: return "too deep";
    case LuaProblem::TooManyTokens: return "too many tokens";
    case LuaProblem::BadString: return "bad string";
    case LuaProblem::BadNumber: return "bad number";
    case LuaProblem::BadKey: return "bad key";
    }
    return "?";
}

} // namespace bp
