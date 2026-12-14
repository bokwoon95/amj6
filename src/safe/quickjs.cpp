#include "quickjs.hpp"

#include "safe.hpp"

#include <quickjs.h>

#include <array>
#include <exception>
#include <expected>
#include <iostream>
#include <memory>
#include <new>
#include <optional>
#include <source_location>
#include <system_error>
#include <utility>

namespace amj::safe {

std::expected<Owned<QuickJSRuntime>, std::error_code> QuickJSRuntime::create() noexcept {
    try {
        Owned<QuickJSRuntime> quickJSRuntime(std::unique_ptr<QuickJSRuntime>(new QuickJSRuntime()));
        quickJSRuntime->selfPtr = Any(quickJSRuntime.weak());
        quickJSRuntime->nativeHandle = JS_NewRuntime();
        if (quickJSRuntime->nativeHandle == nullptr) {
            return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
        }
        JS_SetRuntimeOpaque(quickJSRuntime->nativeHandle, &quickJSRuntime->selfPtr);
        return quickJSRuntime;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

void QuickJSRuntime::destroy(QuickJSRuntime* quickJSRuntime) noexcept {
    if (quickJSRuntime->closing) {
        print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                             ": reentrant QuickJSRuntime.destroy\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    quickJSRuntime->closing = true;
    // Finalizers may still access application userdata, but cannot obtain borrows.
    if (quickJSRuntime->nativeHandle != nullptr) {
        JS_FreeRuntime(quickJSRuntime->nativeHandle);
    }
    // Owned transfers the wrapper to destroy(); native cleanup is complete above.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    delete quickJSRuntime;
}

std::expected<Owned<QuickJSContext>, std::error_code>
QuickJSContext::create(Borrowed<QuickJSRuntime> quickJSRuntime) noexcept {
    try {
        Owned<QuickJSContext> quickJSContext(std::unique_ptr<QuickJSContext>(new QuickJSContext()));
        quickJSContext->selfPtr = Any(quickJSContext.weak());
        quickJSContext->nativeHandle = JS_NewContext(quickJSRuntime->nativeHandle);
        if (quickJSContext->nativeHandle == nullptr) {
            return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
        }
        quickJSContext->quickJSRuntime = std::move(quickJSRuntime);
        JS_SetContextOpaque(quickJSContext->nativeHandle, &quickJSContext->selfPtr);
        return quickJSContext;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

void QuickJSContext::destroy(QuickJSContext* quickJSContext) noexcept {
    if (quickJSContext->closing) {
        print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                             ": reentrant QuickJSContext.destroy\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    quickJSContext->closing = true;
    if (quickJSContext->nativeHandle != nullptr) {
        // Internal references can keep the native context alive after our reference
        // is freed. Do not leave its opaque slot pointing into deleted storage.
        JS_SetContextOpaque(quickJSContext->nativeHandle, nullptr);
        JS_FreeContext(quickJSContext->nativeHandle);
    }
    // Owned transfers the wrapper to destroy(); native cleanup is complete above.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    delete quickJSContext;
}

Borrowed<QuickJSContext> QuickJSContext::borrow(JSContext* jsContext) noexcept {
    if (jsContext == nullptr || JS_GetContextOpaque(jsContext) == nullptr) {
        print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                             ": missing QuickJS context weak reference\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    std::optional<Borrowed<QuickJSContext>> contextResult =
        static_cast<const Any*>(JS_GetContextOpaque(jsContext))
            ->cast<Weak<QuickJSContext>>()
            .lock();
    if (!contextResult.has_value()) {
        print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                             ": expired or closing QuickJS context\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    try {
        if (contextResult.value()->nativeHandle != jsContext) {
            std::terminate(); // A different context's opaque slot was installed.
        }
        return std::move(contextResult.value());
    } catch (...) {
        std::terminate(); // Checked above; no exception may cross the native adapter.
    }
}

QuickJSValue::~QuickJSValue() noexcept {
    if (quickJSContext) {
        JS_FreeValue(quickJSContext->nativeHandle, jsValue);
    }
}

QuickJSValue::QuickJSValue(const QuickJSValue& other) noexcept {
    if (other.quickJSContext) {
        quickJSContext = other.quickJSContext.borrow();
        jsValue = JS_DupValue(quickJSContext->nativeHandle, other.jsValue);
    }
}

QuickJSValue& QuickJSValue::operator=(const QuickJSValue& other) noexcept {
    if (this == &other) {
        return *this;
    }
    Borrowed<QuickJSContext> borrowedQuickJSContext;
    JSValue duplicatedJSValue = JS_UNDEFINED;
    if (other.quickJSContext) {
        borrowedQuickJSContext = other.quickJSContext.borrow();
        duplicatedJSValue = JS_DupValue(borrowedQuickJSContext->nativeHandle, other.jsValue);
    }
    if (quickJSContext) {
        JS_FreeValue(quickJSContext->nativeHandle, jsValue);
    }
    quickJSContext = std::move(borrowedQuickJSContext);
    jsValue = duplicatedJSValue;
    return *this;
}

QuickJSValue& QuickJSValue::operator=(QuickJSValue&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    if (quickJSContext) {
        JS_FreeValue(quickJSContext->nativeHandle, jsValue);
    }
    quickJSContext = std::move(other.quickJSContext);
    jsValue = std::exchange(other.jsValue, JS_UNDEFINED);
    return *this;
}

int QuickJSValue::attachOpaque(std::unique_ptr<Any> userData) const noexcept {
    if (userData == nullptr) {
        std::terminate();
    }
    if (!JS_IsObject(jsValue)) {
        return -1;
    }
    if (JS_GetOpaque(jsValue, JS_GetClassID(jsValue)) != nullptr) {
        std::terminate(); // Never overwrite an existing finalizer-owned payload.
    }
    const int status = JS_SetOpaque(jsValue, userData.get());
    if (status >= 0) {
        std::ignore = userData.release();
    }
    return status;
}

void QuickJSValue::reset() noexcept {
    if (quickJSContext) {
        JS_FreeValue(quickJSContext->nativeHandle, jsValue);
    }
    jsValue = JS_UNDEFINED;
    quickJSContext.reset();
}

} // namespace amj::safe
