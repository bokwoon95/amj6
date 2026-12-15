#pragma once

#include "safe/quickjs.hpp"

#include <cstdint>
#include <quickjs.h>

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace amj::javascript {
namespace safe = amj::safe;

safe::QuickJSValue jsNewError(safe::Borrowed<safe::QuickJSContext> quickJSContext, std::string name,
    std::string message);

// An in-memory JSON tree, not serialized JSON text. Numbers must be finite.
// MSVC map moves can allocate; implicit moves may throw and callers handle allocation failures.
struct JSONValue { // NOLINT(bugprone-exception-escape)
    JSONValue() = default;

    static JSONValue null() {
        return JSONValue();
    }

    static JSONValue boolean(bool boolean) {
        JSONValue jsonValue;
        jsonValue.value = boolean;
        return jsonValue;
    }

    static JSONValue number(double number) {
        JSONValue jsonValue;
        jsonValue.value = number;
        return jsonValue;
    }

    static JSONValue string(std::string string) {
        JSONValue jsonValue;
        jsonValue.value = std::move(string);
        return jsonValue;
    }

    static JSONValue string(const char* string) {
        if (string == nullptr) {
            return null();
        }
        return JSONValue::string(std::string(string));
    }

    static JSONValue array(std::vector<JSONValue> array) {
        JSONValue jsonValue;
        jsonValue.value = std::move(array);
        return jsonValue;
    }

    static JSONValue object(std::map<std::string, JSONValue> object) {
        JSONValue jsonValue;
        jsonValue.value = std::move(object);
        return jsonValue;
    }

    bool operator==(const JSONValue& jsonValue) const {
        return this->value == jsonValue.value;
    }

    // Creates an owned JS value. Objects have a null prototype. Returns JS_EXCEPTION
    // with a pending exception on failure, including nesting deeper than 128 levels.
    JSValue toJSValue(safe::Borrowed<safe::QuickJSContext> quickJSContext) const;

    std::variant<std::nullptr_t, bool, double, std::string, std::vector<JSONValue>,
        std::map<std::string, JSONValue>>
        value = nullptr;
};

// Converts to UTF-8 without type validation or size limits. Returns nullopt on
// failure with a pending JS exception. Check JS_IsString() first if coercion is unwanted.
std::optional<std::string> jsstring(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    JSValueConst value);

// Returns nullopt on failure with a pending JS exception. Conversion may run
// JavaScript; the caller's borrow must remain active even during callbacks.
std::optional<std::string> jsToString(const safe::Borrowed<safe::QuickJSContext>& quickJSContext,
    JSValueConst jsValueConst);

// Returns nullopt on failure with a pending JS exception.
std::optional<uint32_t> jsToUint32(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    JSValueConst jsValueConst);

// Defines an own, writable/enumerable/configurable string property.
// Returns false with a pending JS exception on failure.
bool setstringfield(safe::Borrowed<safe::QuickJSContext> quickJSContext, JSValueConst object,
    const char* key, std::string_view value);

bool equalFoldASCII(std::string_view left, std::string_view right);

} // namespace amj::javascript
