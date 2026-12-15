#include "javascript.hpp"

#include "safe/quickjs.hpp"
#include "safe/safe.hpp"

#include <quickjs.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace amj::javascript {
namespace safe = amj::safe;
namespace {

JSValue jsonValueToJSValue(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    const JSONValue& jsonValue, int depth) {
    if (depth > 128) {
        return JS_ThrowRangeError(quickJSContext->nativeHandle, "JSON nesting exceeds 128 levels");
    }
    if (std::holds_alternative<std::nullptr_t>(jsonValue.value)) {
        return JS_NULL;
    }
    const bool* boolean = std::get_if<bool>(&jsonValue.value);
    if (boolean != nullptr) {
        return JS_NewBool(quickJSContext->nativeHandle, *boolean);
    }
    const double* number = std::get_if<double>(&jsonValue.value);
    if (number != nullptr) {
        if (!std::isfinite(*number)) {
            return JS_ThrowRangeError(quickJSContext->nativeHandle, "JSON numbers must be finite");
        }
        return JS_NewFloat64(quickJSContext->nativeHandle, *number);
    }
    const std::string* string = std::get_if<std::string>(&jsonValue.value);
    if (string != nullptr) {
        return JS_NewStringLen(quickJSContext->nativeHandle, string->data(), string->size());
    }
    const std::vector<JSONValue>* array = std::get_if<std::vector<JSONValue>>(&jsonValue.value);
    if (array != nullptr) {
        if (array->size() > std::numeric_limits<uint32_t>::max()) {
            return JS_ThrowRangeError(quickJSContext->nativeHandle,
                "JSON array exceeds the JS array length limit");
        }
        safe::QuickJSValue result(quickJSContext.borrow(),
            JS_NewArray(quickJSContext->nativeHandle));
        if (JS_IsException(result.get())) {
            return JS_EXCEPTION;
        }
        for (std::size_t index = 0; index < array->size(); index++) {
            const JSValue element =
                jsonValueToJSValue(quickJSContext.borrow(), array->at(index), depth + 1);
            if (JS_IsException(element)) {
                return JS_EXCEPTION;
            }
            if (JS_DefinePropertyValueUint32(quickJSContext->nativeHandle, result.get(),
                    static_cast<uint32_t>(index), element, JS_PROP_C_W_E) < 0) {
                return JS_EXCEPTION;
            }
        }
        return result.release();
    }
    const std::map<std::string, JSONValue>* object =
        std::get_if<std::map<std::string, JSONValue>>(&jsonValue.value);
    if (object != nullptr) {
        safe::QuickJSValue result(quickJSContext.borrow(),
            JS_NewObjectProto(quickJSContext->nativeHandle, JS_NULL));
        if (JS_IsException(result.get())) {
            return JS_EXCEPTION;
        }
        for (const std::pair<const std::string, JSONValue>& field : *object) {
            safe::QuickJSValue element(quickJSContext.borrow(),
                jsonValueToJSValue(quickJSContext.borrow(), field.second, depth + 1));
            if (JS_IsException(element.get())) {
                return JS_EXCEPTION;
            }
            const JSAtom key =
                JS_NewAtomLen(quickJSContext->nativeHandle, field.first.data(), field.first.size());
            if (key == JS_ATOM_NULL) {
                return JS_EXCEPTION;
            }
            const int status = JS_DefinePropertyValue(quickJSContext->nativeHandle, result.get(),
                key, element.release(), JS_PROP_C_W_E);
            JS_FreeAtom(quickJSContext->nativeHandle, key);
            if (status < 0) {
                return JS_EXCEPTION;
            }
        }
        return result.release();
    }
    return JS_ThrowInternalError(quickJSContext->nativeHandle,
        "JSON value has no active alternative");
}

} // namespace

safe::QuickJSValue jsNewError(safe::Borrowed<safe::QuickJSContext> quickJSContext, std::string name,
    std::string message) {
    safe::QuickJSValue error(quickJSContext.borrow(), JS_NewError(quickJSContext->nativeHandle));
    if (JS_IsException(error.get())) {
        return safe::QuickJSValue(quickJSContext.borrow(),
            JS_GetException(quickJSContext->nativeHandle));
    }
    safe::QuickJSValue nameString(quickJSContext.borrow(),
        JS_NewStringLen(quickJSContext->nativeHandle, name.data(), name.size()));
    if (JS_IsException(nameString.get())) {
        return safe::QuickJSValue(quickJSContext.borrow(),
            JS_GetException(quickJSContext->nativeHandle));
    }
    int status = JS_DefinePropertyValueStr(quickJSContext->nativeHandle, error.get(), "name",
        nameString.release(), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    if (status < 0) {
        return safe::QuickJSValue(quickJSContext.borrow(),
            JS_GetException(quickJSContext->nativeHandle));
    }
    safe::QuickJSValue messageString(quickJSContext.borrow(),
        JS_NewStringLen(quickJSContext->nativeHandle, message.data(), message.size()));
    if (JS_IsException(messageString.get())) {
        return safe::QuickJSValue(quickJSContext.borrow(),
            JS_GetException(quickJSContext->nativeHandle));
    }
    status = JS_DefinePropertyValueStr(quickJSContext->nativeHandle, error.get(), "message",
        messageString.release(), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    if (status < 0) {
        return safe::QuickJSValue(quickJSContext.borrow(),
            JS_GetException(quickJSContext->nativeHandle));
    }
    return error;
}

JSValue JSONValue::toJSValue(safe::Borrowed<safe::QuickJSContext> quickJSContext) const {
    try {
        return jsonValueToJSValue(quickJSContext.borrow(), *this, 0);
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(quickJSContext->nativeHandle);
    } catch (const std::exception& exception) {
        return JS_ThrowInternalError(quickJSContext->nativeHandle, "%s", exception.what());
    } catch (...) {
        return JS_ThrowInternalError(quickJSContext->nativeHandle,
            "Unexpected JSON conversion failure");
    }
}

std::optional<std::string> jsstring(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    JSValueConst value) {
    std::size_t length = 0;
    const char* text = JS_ToCStringLen(quickJSContext->nativeHandle, &length, value);
    if (text == nullptr) {
        return std::nullopt;
    }
    const auto release = [&quickJSContext](const char* data) {
        JS_FreeCString(quickJSContext->nativeHandle, data);
    };
    const std::unique_ptr<const char, decltype(release)> ownedText(text, release);
    return std::string(text, length);
}

std::optional<std::string> jsToString(const safe::Borrowed<safe::QuickJSContext>& quickJSContext,
    JSValueConst jsValueConst) {
    if (JS_IsException(jsValueConst)) {
        return std::nullopt;
    }
    std::size_t len = 0;
    const char* cString = JS_ToCStringLen(quickJSContext->nativeHandle, &len, jsValueConst);
    if (cString == nullptr) {
        return std::nullopt;
    }
    const auto freeCString = [&quickJSContext](const char* cString) {
        JS_FreeCString(quickJSContext->nativeHandle, cString);
    };
    const std::unique_ptr<const char, decltype(freeCString)> ownedCString(cString, freeCString);
    return std::string(cString, len);
}

std::optional<uint32_t> jsToUint32(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    JSValueConst jsValueConst) {
    if (JS_IsException(jsValueConst)) {
        return std::nullopt;
    }
    uint32_t num = 0;
    const int status = JS_ToUint32(quickJSContext->nativeHandle, &num, jsValueConst);
    if (status < 0) {
        return std::nullopt;
    }
    return num;
}

bool setstringfield(safe::Borrowed<safe::QuickJSContext> quickJSContext, JSValueConst object,
    const char* key, std::string_view value) {
    const JSValue text = JS_NewStringLen(quickJSContext->nativeHandle, value.data(), value.size());
    if (JS_IsException(text)) {
        return false;
    }
    return JS_DefinePropertyValueStr(quickJSContext->nativeHandle, object, key, text,
               JS_PROP_C_W_E) >= 0;
}

bool equalFoldASCII(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); index++) {
        char leftChar = left.at(index);
        char rightChar = right.at(index);
        if (leftChar >= 'a' && leftChar <= 'z') {
            leftChar = static_cast<char>(leftChar - 'a' + 'A');
        }
        if (rightChar >= 'a' && rightChar <= 'z') {
            rightChar = static_cast<char>(rightChar - 'a' + 'A');
        }
        if (leftChar != rightChar) {
            return false;
        }
    }
    return true;
}

} // namespace amj::javascript
