#include "quickjs.hpp"

#include "safe.hpp"

#include <quickjs.h>

#include <array>
#include <exception>
#include <expected>
#include <iostream>
#include <memory>
#include <new>
#include <source_location>
#include <system_error>
#include <utility>

namespace amj::safe {

std::expected<QuickJSRuntime, std::error_code> QuickJSRuntime::create() noexcept {
    QuickJSRuntime quickJSRuntime;
    try {
        quickJSRuntime.state = std::make_unique<State>();
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
    const std::error_code errorCode =
        quickJSRuntime.state->selfPtr.assign(quickJSRuntime.state.get());
    if (errorCode) {
        return std::unexpected(errorCode);
    }
    quickJSRuntime.state->ownedJSRuntime = JS_NewRuntime();
    if (quickJSRuntime.state->ownedJSRuntime == nullptr) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
    JS_SetRuntimeOpaque(quickJSRuntime.state->ownedJSRuntime, &quickJSRuntime.state->selfPtr);
    return quickJSRuntime;
}

QuickJSRuntime::~QuickJSRuntime() noexcept {
    const std::error_code errorCode = close();
    if (errorCode) {
        print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                             ": QuickJSRuntime.close: ", errorCode, "\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
}

std::error_code QuickJSRuntime::close(std::source_location sourceLocation) noexcept {
    if (state == nullptr) {
        return {};
    }
    if (state->closing) {
        print(std::cerr,
            std::to_array<PrintArg>({sourceLocation, ": reentrant QuickJSRuntime.close\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    if (!state->borrowers.empty()) {
        print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                             ": closed QuickJSRuntime with outstanding borrowers:\n"}));
        for (const Borrower& borrower : state->borrowers) {
            print(std::cerr, std::to_array<PrintArg>({"- ", borrower.getSourceLocation(), "\n"}));
        }
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    state->closing = true;
    // Keep application userdata accessible, but disallow new resource borrows
    // while runtime finalizers run.
    if (state->ownedJSRuntime != nullptr) {
        JS_FreeRuntime(state->ownedJSRuntime);
    }
    state.reset();
    return {};
}

JSRuntime* QuickJSRuntime::get(std::source_location sourceLocation) const noexcept {
    if (state == nullptr || state->closing || state->ownedJSRuntime == nullptr) {
        print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                             ": QuickJSRuntime is closed or moved-from\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    return state->ownedJSRuntime;
}

Borrowed<QuickJSRuntime> QuickJSRuntime::borrow(std::source_location sourceLocation) noexcept {
    JSRuntime* jsRuntime = get(sourceLocation);
    return Borrowed<QuickJSRuntime>(sourceLocation, state->borrowers, jsRuntime);
}

std::expected<QuickJSContext, std::error_code>
QuickJSContext::create(Borrowed<QuickJSRuntime> quickJSRuntime) noexcept {
    QuickJSContext quickJSContext;
    try {
        quickJSContext.state = std::make_unique<State>();
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
    const std::error_code errorCode =
        quickJSContext.state->selfPtr.assign(quickJSContext.state.get());
    if (errorCode) {
        return std::unexpected(errorCode);
    }
    quickJSContext.state->ownedJSContext = JS_NewContext(quickJSRuntime.get());
    if (quickJSContext.state->ownedJSContext == nullptr) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
    quickJSContext.state->quickJSRuntime = std::move(quickJSRuntime);
    JS_SetContextOpaque(quickJSContext.state->ownedJSContext, &quickJSContext.state->selfPtr);
    return std::expected<QuickJSContext, std::error_code>(std::in_place, std::move(quickJSContext));
}

QuickJSContext::~QuickJSContext() noexcept {
    const std::error_code errorCode = close();
    if (errorCode) {
        print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                             ": QuickJSContext.close: ", errorCode, "\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
}

std::error_code QuickJSContext::close(std::source_location sourceLocation) noexcept {
    if (state == nullptr) {
        return {};
    }
    if (state->closing) {
        print(std::cerr,
            std::to_array<PrintArg>({sourceLocation, ": reentrant QuickJSContext.close\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    if (!state->borrowers.empty()) {
        print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                             ": closed QuickJSContext with outstanding borrowers:\n"}));
        for (const Borrower& borrower : state->borrowers) {
            print(std::cerr, std::to_array<PrintArg>({"- ", borrower.getSourceLocation(), "\n"}));
        }
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    state->closing = true;
    // Application userdata must release context-dependent values before close().
    if (state->ownedJSContext != nullptr) {
        // QuickJS may retain the native context through internal references after
        // JS_FreeContext releases our reference. Never leave its opaque slot
        // pointing into destroyed wrapper storage, or permit new borrows at close.
        JS_SetContextOpaque(state->ownedJSContext, nullptr);
        JS_FreeContext(state->ownedJSContext);
    }
    state.reset();
    return {};
}

JSContext* QuickJSContext::get(std::source_location sourceLocation) const noexcept {
    if (state == nullptr || state->closing || state->ownedJSContext == nullptr) {
        print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                             ": QuickJSContext is closed or moved-from\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    return state->ownedJSContext;
}

Borrowed<QuickJSContext> QuickJSContext::borrow(std::source_location sourceLocation) noexcept {
    JSContext* jsContext = get(sourceLocation);
    return Borrowed<QuickJSContext>(sourceLocation, state->borrowers, jsContext);
}

Borrowed<QuickJSRuntime> QuickJSRuntime::borrow(JSRuntime* jsRuntime) noexcept {
    std::ignore = getUserData(jsRuntime);
    State* state = static_cast<Any*>(JS_GetRuntimeOpaque(jsRuntime))->cast<State*>();
    if (state->closing) {
        print(std::cerr, std::to_array<PrintArg>({"QuickJSRuntime.borrow: runtime is closing\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    return Borrowed<QuickJSRuntime>(std::source_location::current(), state->borrowers, jsRuntime);
}

Any& QuickJSRuntime::getUserData(JSRuntime* jsRuntime) noexcept {
    if (jsRuntime == nullptr || JS_GetRuntimeOpaque(jsRuntime) == nullptr) {
        print(std::cerr, std::to_array<PrintArg>({"QuickJSRuntime: missing wrapper binding\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    State* state = static_cast<Any*>(JS_GetRuntimeOpaque(jsRuntime))->cast<State*>();
    if (state == nullptr || state->ownedJSRuntime != jsRuntime) {
        print(std::cerr, std::to_array<PrintArg>({"QuickJSRuntime: invalid wrapper binding\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    return state->userData;
}

Borrowed<QuickJSContext> QuickJSContext::borrow(JSContext* jsContext) noexcept {
    std::ignore = getUserData(jsContext);
    State* state = static_cast<Any*>(JS_GetContextOpaque(jsContext))->cast<State*>();
    return Borrowed<QuickJSContext>(std::source_location::current(), state->borrowers, jsContext);
}

Any& QuickJSContext::getUserData(JSContext* jsContext) noexcept {
    if (jsContext == nullptr || JS_GetContextOpaque(jsContext) == nullptr) {
        print(std::cerr, std::to_array<PrintArg>({"QuickJSContext: missing wrapper binding\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    State* state = static_cast<Any*>(JS_GetContextOpaque(jsContext))->cast<State*>();
    if (state == nullptr || state->ownedJSContext != jsContext) {
        print(std::cerr, std::to_array<PrintArg>({"QuickJSContext: invalid wrapper binding\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    return state->userData;
}

QuickJSValue::~QuickJSValue() noexcept {
    if (quickJSContext) {
        JS_FreeValue(quickJSContext.get(), jsValue);
    }
}

QuickJSValue::QuickJSValue(const QuickJSValue& other) noexcept {
    if (other.quickJSContext) {
        quickJSContext = other.quickJSContext.borrow();
        jsValue = JS_DupValue(quickJSContext.get(), other.jsValue);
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
        duplicatedJSValue = JS_DupValue(borrowedQuickJSContext.get(), other.jsValue);
    }
    if (quickJSContext) {
        JS_FreeValue(quickJSContext.get(), jsValue);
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
        JS_FreeValue(quickJSContext.get(), jsValue);
    }
    quickJSContext = std::move(other.quickJSContext);
    jsValue = std::exchange(other.jsValue, JS_UNDEFINED);
    return *this;
}

void QuickJSValue::reset() noexcept {
    if (quickJSContext) {
        JS_FreeValue(quickJSContext.get(), jsValue);
    }
    jsValue = JS_UNDEFINED;
    quickJSContext.reset();
}

} // namespace amj::safe
