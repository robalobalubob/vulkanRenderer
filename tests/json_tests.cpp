// Unit tests for vkeng::json. Run through ctest (unit_json) or directly.
// Each failed check prints its line; the exit code is the number of failures.

#include "vulkan-engine/resources/Json.hpp"

#include <cmath>
#include <cstdio>
#include <string>

using vkeng::json::Value;
using vkeng::json::parse;

static int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::printf("FAIL line %d: %s\n", __LINE__, #cond);              \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

/// Parses text that must be valid and returns the root (a null Value on failure).
static Value ok(const std::string& text) {
    auto r = parse(text);
    if (!r) {
        std::printf("FAIL: expected success for %s\n  got: %s\n", text.c_str(), r.getError().message.c_str());
        ++g_failures;
        return Value();
    }
    return r.getValue();
}

/// Checks that text is rejected and that the message mentions `fragment`.
static void bad(const std::string& text, const std::string& fragment) {
    auto r = parse(text);
    if (r) {
        std::printf("FAIL: expected an error for %s\n", text.c_str());
        ++g_failures;
        return;
    }
    if (r.getError().message.find(fragment) == std::string::npos) {
        std::printf("FAIL: error for %s should mention \"%s\"\n  got: %s\n", text.c_str(), fragment.c_str(),
                    r.getError().message.c_str());
        ++g_failures;
    }
}

int main() {
    // ---- Scalars ---------------------------------------------------------------
    CHECK(ok("null").isNull());
    CHECK(ok("true").asBool() == true);
    CHECK(ok("false").asBool() == false);
    CHECK(ok(" \t\r\n 42 \n").asNumber() == 42.0);
    CHECK(ok("-0").asNumber() == 0.0);
    CHECK(ok("3.25").asNumber() == 3.25);
    CHECK(ok("-1.5e3").asNumber() == -1500.0);
    CHECK(ok("2E-2").asNumber() == 0.02);
    CHECK(ok("1e+2").asNumber() == 100.0);
    // 0.1 must round to the nearest double, exactly like a C++ literal
    CHECK(ok("0.1").asNumber() == 0.1);

    // ---- Strings and escapes ---------------------------------------------------
    CHECK(ok("\"\"").asString().empty());
    CHECK(ok("\"a\\\"b\\\\c\\/d\"").asString() == "a\"b\\c/d");
    CHECK(ok("\"\\b\\f\\n\\r\\t\"").asString() == "\b\f\n\r\t");
    CHECK(ok("\"\\u0041\"").asString() == "A");
    CHECK(ok("\"\\u00e9\"").asString() == "\xC3\xA9");            // é, 2 UTF-8 bytes
    CHECK(ok("\"\\u20AC\"").asString() == "\xE2\x82\xAC");        // €, 3 bytes
    CHECK(ok("\"\\uD83D\\uDE00\"").asString() == "\xF0\x9F\x98\x80");  // 😀 via a surrogate pair, 4 bytes
    CHECK(ok("\"caf\xC3\xA9\"").asString() == "caf\xC3\xA9");     // raw UTF-8 passes through

    // ---- Arrays and objects ----------------------------------------------------
    {
        Value v = ok("[1, [2, 3], [], {}]");
        CHECK(v.isArray() && v.size() == 4);
        CHECK(v.items()[1].isArray() && v.items()[1].items()[1].asNumber() == 3.0);
        CHECK(v.items()[2].size() == 0 && v.items()[3].isObject());
    }
    {
        Value v = ok("{\"b\": 1, \"a\": {\"x\": [true]}}");
        CHECK(v.isObject() && v.size() == 2);
        CHECK(v.keys()[0] == "b" && v.keys()[1] == "a");   // file order kept
        CHECK(v.find("b") && v.find("b")->asNumber() == 1.0);
        CHECK(v.find("a")->find("x")->items()[0].asBool());
        CHECK(v.find("missing") == nullptr);
        CHECK(v.find("a")->find("x")->find("y") == nullptr);  // find on an array
    }
    CHECK(ok("\xEF\xBB\xBF{}").isObject());   // byte-order mark skipped

    // ---- Rejected input, with the reason ----------------------------------------
    bad("", "end of input");
    bad("[1, 2,]", "unexpected character");      // trailing comma in array
    bad("{\"a\": 1,}", "expected a string key");  // trailing comma in object
    bad("{a: 1}", "expected a string key");
    bad("{\"a\" 1}", "expected ':'");
    bad("[1 2]", "expected ',' or ']'");
    bad("{\"a\": 1, \"a\": 2}", "duplicate key \"a\"");
    bad("01", "leading zeros");
    bad("1.", "after '.'");
    bad(".5", "unexpected character");
    bad("1e", "exponent");
    bad("+1", "unexpected character");
    bad("NaN", "unexpected character");
    bad("Infinity", "unexpected character");
    bad("1e999", "out of range");
    bad("tru", "invalid literal");
    bad("nul", "invalid literal");
    bad("\"abc", "unterminated string");
    bad("\"a\nb\"", "control character");
    bad("\"\\x\"", "invalid escape");
    bad("\"\\u12G4\"", "invalid hex digit");
    bad("\"\\uD83D\"", "without a low surrogate");
    bad("\"\\uDE00\"", "without a high surrogate");
    bad("// comment\n{}", "unexpected character");
    bad("{} {}", "after the JSON value");
    bad(std::string(600, '['), "nesting deeper");

    // ---- Error positions ---------------------------------------------------------
    {
        auto r = parse("{\n  \"a\": 1,\n  \"b\": tru\n}");
        CHECK(!r);
        if (!r) {
            const std::string& msg = r.getError().message;
            CHECK(msg.find("line 3, column 8") != std::string::npos);
            if (msg.find("line 3, column 8") == std::string::npos) std::printf("  got: %s\n", msg.c_str());
        }
    }

    if (g_failures == 0) std::printf("json_tests: all checks passed\n");
    return g_failures;
}
