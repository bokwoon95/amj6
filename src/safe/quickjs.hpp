#pragma once

#include "safe.hpp"

#include <quickjs.h>

#include <expected>
#include <memory>
#include <system_error>
#include <tuple>
#include <utility>

namespace amj::safe {

// Runtime/context opaque slots are reserved for Any containing Weak<Resource>,
// not application data or self-borrows. Create native resources through these
// factories; QuickJSContext::borrow() locks the stored weak reference at the native
// callback boundary. Only use it with live factory-created contexts and intact
// opaque slots; it cannot validate an arbitrary dangling C handle.
// Owner reset makes weak locks fail before finalizers run and clears the context opaque
// slot before releasing its native reference (QuickJS may retain internal refs).
// Application storage belongs in userData, which must not retain self-borrows or
// dependencies requiring this resource to close before they can be released.
struct QuickJSRuntime {
    BorrowTracker<QuickJSRuntime> borrowTracker = {};
    ~QuickJSRuntime() = default;
    QuickJSRuntime(const QuickJSRuntime&) = delete;
    QuickJSRuntime& operator=(const QuickJSRuntime&) = delete;
    QuickJSRuntime(QuickJSRuntime&&) = delete;
    QuickJSRuntime& operator=(QuickJSRuntime&&) = delete;

    [[nodiscard]] static std::expected<Owned<QuickJSRuntime>, std::error_code> create() noexcept;

    JSRuntime* nativeHandle = nullptr; // Owned; released by JS_FreeRuntime.
    bool closing = false;
    Any selfPtr = {};
    Any userData = {};

private:
    friend class Owned<QuickJSRuntime>;
    QuickJSRuntime() noexcept = default;
    static void destroy(QuickJSRuntime* quickJSRuntime) noexcept;
};

struct QuickJSContext {
    BorrowTracker<QuickJSContext> borrowTracker = {};
    ~QuickJSContext() = default;
    QuickJSContext(const QuickJSContext&) = delete;
    QuickJSContext& operator=(const QuickJSContext&) = delete;
    QuickJSContext(QuickJSContext&&) = delete;
    QuickJSContext& operator=(QuickJSContext&&) = delete;

    [[nodiscard]] static std::expected<Owned<QuickJSContext>, std::error_code>
    create(Borrowed<QuickJSRuntime> quickJSRuntime) noexcept;

    // Locks the native context's stored Weak, terminating on invalid/expired
    // metadata. Prefer passing existing context borrows internally.
    [[nodiscard]] static Borrowed<QuickJSContext> borrow(JSContext* jsContext) noexcept;

    Borrowed<QuickJSRuntime> quickJSRuntime = {};
    JSContext* nativeHandle = nullptr; // Owned; released by JS_FreeContext.
    bool closing = false;
    Any selfPtr = {};
    Any userData = {};

private:
    friend class Owned<QuickJSContext>;
    QuickJSContext() noexcept = default;
    static void destroy(QuickJSContext* quickJSContext) noexcept;
};

// Retains a tracked context borrow, including for callback-local values. Copies
// duplicate the JS reference and borrow; release() transfers the JS reference and
// ends this borrow. JS-owned carrier payloads must not retain context borrows:
// context/runtime destruction may be needed to run their finalizers. Shut services
// down while QuickJS lives, then finalize carriers before destroying services;
// javascript::Runtime implements this order (see src/javascript/README.md).
class QuickJSValue {
public:
    QuickJSValue() noexcept = default;

    QuickJSValue(Borrowed<QuickJSContext> quickJSContext, JSValue jsValue) noexcept
        : quickJSContext(std::move(quickJSContext)), jsValue(jsValue) {
        std::ignore = this->quickJSContext.get(); // Make sure quickJSContext is valid.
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
