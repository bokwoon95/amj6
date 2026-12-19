#pragma once

#include "safe.hpp"

#include <quickjs.h>

#include <expected>
#include <memory>
#include <system_error>
#include <tuple>
#include <utility>

namespace amj::safe {

// Runtime/context opaque slots are reserved for Any containing WeakOwned<Resource>,
// not application data or self-borrows. Create native resources through these
// factories; QuickJSContext::borrow() borrows through the stored weak reference at
// the native callback boundary. Only use it with live factory-created contexts and
// intact opaque slots; it cannot validate an arbitrary dangling C handle.
// Owner reset expires weak references before finalizers run and clears the context
// opaque slot before releasing its native reference (QuickJS may retain internal refs).
// Application storage belongs in userData, which must not retain self-borrows or
// dependencies requiring this resource to close before they can be released.
struct QuickJSRuntime {
    [[nodiscard]] static std::expected<Owned<QuickJSRuntime>, std::error_code> create() noexcept;

    ~QuickJSRuntime() = default;
    QuickJSRuntime(const QuickJSRuntime&) = delete;
    QuickJSRuntime& operator=(const QuickJSRuntime&) = delete;
    QuickJSRuntime(QuickJSRuntime&&) = delete;
    QuickJSRuntime& operator=(QuickJSRuntime&&) = delete;

    static void destroy(std::unique_ptr<QuickJSRuntime> quickJSRuntime) noexcept;

    BorrowTracker<QuickJSRuntime> borrowTracker = {};

    JSRuntime* nativeHandle = nullptr; // Owned; released by JS_FreeRuntime.

    bool closing = false;

    Any selfPtr = {};

    Any userData = {};

private:
    QuickJSRuntime() noexcept = default;
};

struct QuickJSContext {
    [[nodiscard]] static std::expected<Owned<QuickJSContext>, std::error_code>
    create(Borrowed<QuickJSRuntime> quickJSRuntime) noexcept;

    ~QuickJSContext() = default;
    QuickJSContext(const QuickJSContext&) = delete;
    QuickJSContext& operator=(const QuickJSContext&) = delete;
    QuickJSContext(QuickJSContext&&) = delete;
    QuickJSContext& operator=(QuickJSContext&&) = delete;

    static void destroy(std::unique_ptr<QuickJSContext> quickJSContext) noexcept;

    // Borrows through the native context's stored WeakOwned, terminating on
    // invalid/expired metadata. Prefer passing existing context borrows internally.
    [[nodiscard]] static Borrowed<QuickJSContext> borrow(JSContext* jsContext) noexcept;

    BorrowTracker<QuickJSContext> borrowTracker = {};

    Borrowed<QuickJSRuntime> quickJSRuntime = {};

    JSContext* nativeHandle = nullptr; // Owned; released by JS_FreeContext.

    bool closing = false;

    Any selfPtr = {};

    Any userData = {};

private:
    QuickJSContext() noexcept = default;
};

// Retains a tracked context borrow only for refcounted values. Copies duplicate
// the JS reference and borrow when present; release() transfers the JS value and
// ends this borrow. JS-owned carrier payloads must not retain context borrows:
// context/runtime destruction may be needed to run their finalizers. Shut services
// down while QuickJS lives, then finalize carriers before destroying services;
// javascript::Runtime implements this order (see src/javascript/README.md).
class QuickJSValue {
public:
    QuickJSValue() noexcept = default;

    QuickJSValue(Borrowed<QuickJSContext> quickJSContext, JSValue jsValue) noexcept
        : jsValue(jsValue) {
        std::ignore = quickJSContext.get();
        if (JS_VALUE_HAS_REF_COUNT(jsValue)) {
            this->quickJSContext = std::move(quickJSContext);
        } else {
            quickJSContext.reset();
        }
    }

    ~QuickJSValue() noexcept;
    QuickJSValue(const QuickJSValue& other) noexcept;
    QuickJSValue& operator=(const QuickJSValue& other) noexcept;
    QuickJSValue(QuickJSValue&& other) noexcept
        : quickJSContext(std::move(other.quickJSContext)),
          jsValue(std::exchange(other.jsValue, JS_UNDEFINED)) {}
    QuickJSValue& operator=(QuickJSValue&& other) noexcept;

    [[nodiscard]] JSValue release() noexcept {
        const JSValue releasedValue = std::exchange(jsValue, JS_UNDEFINED);
        quickJSContext.reset();
        return releasedValue;
    }

    void reset() noexcept;

    [[nodiscard]] JSValue get() const noexcept {
        return jsValue;
    }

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
