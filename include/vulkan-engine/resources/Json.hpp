/**
 * @file Json.hpp
 * @brief A small, strict JSON parser (RFC 8259), written for the glTF loader
 *
 * Key Concepts:
 * - Recursive descent: one function per grammar rule (value, object, array,
 *   string, number), each consuming exactly the characters of its rule.
 * - Strict: no comments, no trailing commas, no leading zeros, no NaN/Infinity,
 *   no raw control characters inside strings, no lone UTF-16 surrogates, and
 *   no duplicate keys in one object (glTF requires unique keys).
 * - Errors carry a line and column, so a broken file points at its own mistake.
 * - Numbers are stored as double (what JSON numbers are), parsed with
 *   std::from_chars so the result does not depend on the C locale.
 */

#pragma once

#include "vulkan-engine/core/Result.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace vkeng {
namespace json {

/**
 * @class Value
 * @brief One JSON value: null, bool, number, string, array or object
 *
 * Objects keep their keys in file order, in two parallel vectors. Lookups are
 * linear, which is fine for glTF, whose objects have a handful of keys.
 */
class Value {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Value() = default;

    // ============================================================================
    // Type queries
    // ============================================================================

    Type type() const { return m_type; }
    bool isNull() const { return m_type == Type::Null; }
    bool isBool() const { return m_type == Type::Bool; }
    bool isNumber() const { return m_type == Type::Number; }
    bool isString() const { return m_type == Type::String; }
    bool isArray() const { return m_type == Type::Array; }
    bool isObject() const { return m_type == Type::Object; }

    // ============================================================================
    // Accessors (call only after checking the type)
    // ============================================================================

    bool asBool() const { return m_bool; }
    double asNumber() const { return m_number; }
    const std::string& asString() const { return m_string; }

    /// @brief Array elements, or object values (in key order)
    const std::vector<Value>& items() const { return m_items; }

    /// @brief Object keys in file order (empty for non-objects)
    const std::vector<std::string>& keys() const { return m_keys; }

    /// @brief Number of array elements or object members
    size_t size() const { return m_items.size(); }

    /**
     * @brief Looks up an object member
     * @param key Member name
     * @return The member, or nullptr if this is not an object or has no such key
     */
    const Value* find(std::string_view key) const;

    // ============================================================================
    // Construction (used by the parser and by tests)
    // ============================================================================

    static Value makeBool(bool b);
    static Value makeNumber(double n);
    static Value makeString(std::string s);
    static Value makeArray(std::vector<Value> items);
    static Value makeObject(std::vector<std::string> keys, std::vector<Value> values);

private:
    Type m_type = Type::Null;
    bool m_bool = false;
    double m_number = 0.0;
    std::string m_string;
    std::vector<std::string> m_keys;   ///< Object keys (objects only)
    std::vector<Value> m_items;        ///< Array elements, or object values matching m_keys
};

/**
 * @brief Parses a complete JSON text
 * @param text UTF-8 JSON; a leading byte-order mark is skipped
 * @return The root value, or an error naming the line and column of the problem
 */
Result<Value> parse(std::string_view text);

} // namespace json
} // namespace vkeng
