#pragma once

#include "safe.hpp"

#include <quickjs.h>

#include <expected>
#include <memory>
#include <system_error>
#include <tuple>
#include <utility>

namespace amj::safe {

// Opaque slots refer to Owned-managed recovery bindings, not self-borrows.
// Only recover bindings from live wrapper-created native objects. userData must
// not retain dependencies that require this resource to close before release.
struct QuickJSRuntime {
    QuickJSRuntime() noexcept = default;
    QuickJSRuntime(const QuickJSRuntime&) = delete;
    QuickJSRuntime& operator=(const QuickJSRuntime&) = delete;
    QuickJSRuntime(QuickJSRuntime&&) = delete;
    QuickJSRuntime& operator=(QuickJSRuntime&&) = delete;

    [[nodiscard]] static std::expected<Owned<QuickJSRuntime>, std::error_code> create() noexcept;
    static void close(QuickJSRuntime* quickJSRuntime) noexcept;

    JSRuntime* nativeHandle = nullptr; // Owned; released by JS_FreeRuntime.
    bool closing = false;
    Any selfPtr = {};
    Any userData = {};
};

struct QuickJSContext {
    QuickJSContext() noexcept = default;
    QuickJSContext(const QuickJSContext&) = delete;
    QuickJSContext& operator=(const QuickJSContext&) = delete;
    QuickJSContext(QuickJSContext&&) = delete;
    QuickJSContext& operator=(QuickJSContext&&) = delete;

    [[nodiscard]] static std::expected<Owned<QuickJSContext>, std::error_code>
    create(Borrowed<QuickJSRuntime> quickJSRuntime) noexcept;
    static void close(QuickJSContext* quickJSContext) noexcept;

    Borrowed<QuickJSRuntime> quickJSRuntime = {};
    JSContext* nativeHandle = nullptr; // Owned; released by JS_FreeContext.
    bool closing = false;
    Any selfPtr = {};
    Any userData = {};
};

class QuickJSValue {
public:
    QuickJSValue() noexcept = default;

    QuickJSValue(Borrowed<QuickJSContext> quickJSContext, JSValue jsValue) noexcept
        : jsValue(jsValue) {
        std::ignore = quickJSContext.get(); // Make sure quickJSContext is valid.
        this->quickJSContext = std::move(quickJSContext);
    };

    ~QuickJSValue() noexcept;
    QuickJSValue(const QuickJSValue& other) noexcept;
    QuickJSValue& operator=(const QuickJSValue& other) noexcept;
    QuickJSValue(QuickJSValue&& other) noexcept
        : quickJSContext(std::move(other.quickJSContext)),
          jsValue(std::exchange(other.jsValue, JS_UNDEFINED)) {}
    QuickJSValue& operator=(QuickJSValue&& other) noexcept;

    [[nodiscard]] JSValue get() const noexcept {
        return jsValue;
    }

    [[nodiscard]] JSValue release() noexcept {
        const JSValue releasedValue = std::exchange(jsValue, JS_UNDEFINED);
        quickJSContext.reset();
        return releasedValue;
    }

    void reset() noexcept;

    // Attach to a fresh carrier whose class finalizer deletes Any*. On failure,
    // userData is freed locally; on success, the finalizer owns it. The native
    // attachment and ownership transfer form one nonthrowing operation.
    [[nodiscard]] int attachOpaque(std::unique_ptr<Any> userData) const noexcept;

private:
    Borrowed<QuickJSContext> quickJSContext = {};
    JSValue jsValue = JS_UNDEFINED;
};

struct QuickJSPromise {
    QuickJSValue promise = {};
    QuickJSValue resolveFunction = {};
    QuickJSValue rejectFunction = {};
};

} // namespace amj::safe
