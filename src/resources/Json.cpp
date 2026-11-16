#include "vulkan-engine/resources/Json.hpp"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <stdexcept>

namespace vkeng {
namespace json {

// ============================================================================
// Value
// ============================================================================

const Value* Value::find(std::string_view key) const {
    if (m_type != Type::Object) return nullptr;
    for (size_t i = 0; i < m_keys.size(); ++i) {
        if (m_keys[i] == key) return &m_items[i];
    }
    return nullptr;
}

Value Value::makeBool(bool b) {
    Value v;
    v.m_type = Type::Bool;
    v.m_bool = b;
    return v;
}

Value Value::makeNumber(double n) {
    Value v;
    v.m_type = Type::Number;
    v.m_number = n;
    return v;
}

Value Value::makeString(std::string s) {
    Value v;
    v.m_type = Type::String;
    v.m_string = std::move(s);
    return v;
}

Value Value::makeArray(std::vector<Value> items) {
    Value v;
    v.m_type = Type::Array;
    v.m_items = std::move(items);
    return v;
}

Value Value::makeObject(std::vector<std::string> keys, std::vector<Value> values) {
    Value v;
    v.m_type = Type::Object;
    v.m_keys = std::move(keys);
    v.m_items = std::move(values);
    return v;
}

// ============================================================================
// Parser
// ============================================================================

namespace {

/// Thrown inside the parser only; parse() turns it into a Result error.
struct ParseError : std::runtime_error {
    size_t offset;
    ParseError(const std::string& msg, size_t at) : std::runtime_error(msg), offset(at) {}
};

/// Nesting limit, so a hostile file of 100k '[' cannot overflow the stack.
constexpr int kMaxDepth = 512;

class Parser {
public:
    explicit Parser(std::string_view text) : m_text(text) {}

    Value parseDocument() {
        // glTF says JSON must be UTF-8 without a BOM; skipping one costs nothing.
        if (m_text.substr(0, 3) == "\xEF\xBB\xBF") m_pos = 3;
        skipWhitespace();
        Value root = parseValue(0);
        skipWhitespace();
        if (m_pos != m_text.size()) fail("unexpected characters after the JSON value");
        return root;
    }

private:
    std::string_view m_text;
    size_t m_pos = 0;

    [[noreturn]] void fail(const std::string& msg) const { throw ParseError(msg, m_pos); }

    bool atEnd() const { return m_pos >= m_text.size(); }
    char peek() const { return atEnd() ? '\0' : m_text[m_pos]; }

    void skipWhitespace() {
        // JSON whitespace is exactly these four characters.
        while (!atEnd()) {
            const char c = m_text[m_pos];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
            ++m_pos;
        }
    }

    void expect(char c) {
        if (peek() != c) fail(std::string("expected '") + c + "'");
        ++m_pos;
    }

    void expectWord(std::string_view word) {
        if (m_text.substr(m_pos, word.size()) != word) fail("invalid literal");
        m_pos += word.size();
    }

    Value parseValue(int depth) {
        if (depth > kMaxDepth) fail("nesting deeper than 512 levels");
        switch (peek()) {
            case '{': return parseObject(depth);
            case '[': return parseArray(depth);
            case '"': return Value::makeString(parseString());
            case 't': expectWord("true"); return Value::makeBool(true);
            case 'f': expectWord("false"); return Value::makeBool(false);
            case 'n': expectWord("null"); return Value();
            case '\0':
                if (atEnd()) fail("unexpected end of input");
                fail("unexpected character");
            default:
                if (peek() == '-' || (peek() >= '0' && peek() <= '9')) return parseNumber();
                fail("unexpected character");
        }
    }

    Value parseObject(int depth) {
        expect('{');
        std::vector<std::string> keys;
        std::vector<Value> values;
        skipWhitespace();
        if (peek() == '}') {
            ++m_pos;
            return Value::makeObject(std::move(keys), std::move(values));
        }
        while (true) {
            skipWhitespace();
            if (peek() != '"') fail("expected a string key");
            const size_t keyStart = m_pos;
            std::string key = parseString();
            for (const auto& existing : keys) {
                if (existing == key) {
                    m_pos = keyStart;
                    fail("duplicate key \"" + key + "\"");
                }
            }
            skipWhitespace();
            expect(':');
            skipWhitespace();
            values.push_back(parseValue(depth + 1));
            keys.push_back(std::move(key));
            skipWhitespace();
            if (peek() == ',') { ++m_pos; continue; }   // a '}' after ',' fails as "expected a string key"
            if (peek() == '}') { ++m_pos; break; }
            fail("expected ',' or '}'");
        }
        return Value::makeObject(std::move(keys), std::move(values));
    }

    Value parseArray(int depth) {
        expect('[');
        std::vector<Value> items;
        skipWhitespace();
        if (peek() == ']') {
            ++m_pos;
            return Value::makeArray(std::move(items));
        }
        while (true) {
            skipWhitespace();
            items.push_back(parseValue(depth + 1));
            skipWhitespace();
            if (peek() == ',') { ++m_pos; continue; }   // a ']' after ',' fails in parseValue
            if (peek() == ']') { ++m_pos; break; }
            fail("expected ',' or ']'");
        }
        return Value::makeArray(std::move(items));
    }

    /// Reads the 4 hex digits after "\u".
    uint32_t parseHex4() {
        if (m_pos + 4 > m_text.size()) fail("truncated \\u escape");
        uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = m_text[m_pos++];
            value <<= 4;
            if (c >= '0' && c <= '9') value |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') value |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') value |= static_cast<uint32_t>(c - 'A' + 10);
            else { --m_pos; fail("invalid hex digit in \\u escape"); }
        }
        return value;
    }

    static void appendUtf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    std::string parseString() {
        expect('"');
        std::string out;
        while (true) {
            if (atEnd()) fail("unterminated string");
            const char c = m_text[m_pos];
            if (c == '"') { ++m_pos; return out; }
            if (static_cast<unsigned char>(c) < 0x20) fail("raw control character in string (use an escape)");
            if (c != '\\') { out += c; ++m_pos; continue; }

            ++m_pos;   // the backslash
            if (atEnd()) fail("unterminated escape");
            const char e = m_text[m_pos++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    // \uXXXX is one UTF-16 code unit. Characters above U+FFFF are
                    // written as a surrogate pair: \uD8xx-\uDBxx then \uDCxx-\uDFxx.
                    uint32_t cp = parseHex4();
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (m_text.substr(m_pos, 2) != "\\u") fail("high surrogate without a low surrogate");
                        m_pos += 2;
                        const uint32_t low = parseHex4();
                        if (low < 0xDC00 || low > 0xDFFF) fail("high surrogate without a low surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        fail("low surrogate without a high surrogate");
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default:
                    --m_pos;
                    fail("invalid escape character");
            }
        }
    }

    Value parseNumber() {
        // Check the JSON number grammar by hand, because from_chars accepts
        // things JSON forbids (leading zeros, "inf", a missing integer part).
        const size_t start = m_pos;
        if (peek() == '-') ++m_pos;
        if (peek() == '0') {
            ++m_pos;
            if (peek() >= '0' && peek() <= '9') fail("leading zeros are not allowed");
        } else if (peek() >= '1' && peek() <= '9') {
            while (peek() >= '0' && peek() <= '9') ++m_pos;
        } else {
            fail("expected a digit");
        }
        if (peek() == '.') {
            ++m_pos;
            if (!(peek() >= '0' && peek() <= '9')) fail("expected a digit after '.'");
            while (peek() >= '0' && peek() <= '9') ++m_pos;
        }
        if (peek() == 'e' || peek() == 'E') {
            ++m_pos;
            if (peek() == '+' || peek() == '-') ++m_pos;
            if (!(peek() >= '0' && peek() <= '9')) fail("expected a digit in the exponent");
            while (peek() >= '0' && peek() <= '9') ++m_pos;
        }

        double value = 0.0;
        const char* first = m_text.data() + start;
        const char* last = m_text.data() + m_pos;
        const auto [ptr, ec] = std::from_chars(first, last, value);
        if (ec == std::errc::result_out_of_range) {
            m_pos = start;
            fail("number out of range");
        }
        if (ec != std::errc() || ptr != last) {
            m_pos = start;
            fail("malformed number");
        }
        return Value::makeNumber(value);
    }
};

} // namespace

Result<Value> parse(std::string_view text) {
    try {
        Parser parser(text);
        return Result<Value>(parser.parseDocument());
    } catch (const ParseError& e) {
        // Turn the byte offset into a 1-based line and column for the message.
        size_t line = 1, column = 1;
        for (size_t i = 0; i < e.offset && i < text.size(); ++i) {
            if (text[i] == '\n') { ++line; column = 1; } else { ++column; }
        }
        return Result<Value>(Error("JSON parse error at line " + std::to_string(line) + ", column " +
                                   std::to_string(column) + ": " + e.what()));
    }
}

} // namespace json
} // namespace vkeng
