#pragma once

#include "errors/errors.hpp"
#include "safe/quickjs.hpp"
#include "safe/safe.hpp"
#include "safe/uv.hpp"

#include <quickjs.h>

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <thread>

namespace amj::javascript {
namespace errors = amj::errors;
namespace safe = amj::safe;

// Owner-managed, one per context/loop pair. Neither the context nor the loop is
// owned or run here. All operations and destruction require the constructing
// thread, which must also run the loop and own the context. Keep this object at
// a stable address; do not modify its fields after construction.
//
// jsExecutePendingJobs runs after every timer invocation, including JS failure. It must
// consume any pending exception, apply the host's error policy, and drain QuickJS
// jobs (handling their errors too). It must not run/pump libuv or another event
// loop, shut down or destroy any native module service, free the context/runtime,
// or throw. Host teardown must wait until JS execution and native callbacks return;
// JS must not resume after teardown begins. A throwing hook terminates the process
// rather than unwinding through libuv.
//
// shutdown() releases pending timers' JS values and starts native handle closure;
// an executing callback keeps its local JS references until it returns.
// shutdown() releases service-level context/loop borrows but does not run the
// loop or wait for close callbacks. Timer payloads retain WeakOwned<Timeout>, not
// self-borrows; executing callbacks lock tracked borrows until they return.
// Their native allocations have weak loop references until deferred deletion.
// The host must call shutdown() while the context/runtime are alive, stop JS
// execution. Expired JS carriers cannot acquire another service borrow.
// After shutdown(), repeated shutdown()/destruction do not access QuickJS.
// Finish native close callbacks before closing/destroying the loop.
struct Timeout {
    // One setTimeout() registration.
    struct Timer {
        Timer() = default;

        ~Timer();
        Timer(const Timer&) = delete;
        Timer& operator=(const Timer&) = delete;
        Timer(Timer&&) = delete;
        Timer& operator=(Timer&&) = delete;

        void close() noexcept;

        safe::QuickJSValue callback = {};

        safe::Owned<safe::UvTimerHandle> uvTimerHandle = {};
    };

    Timeout() = default;

    // Returns validation failures; allocation exceptions propagate. Does not
    // initialize or run the borrowed loop; supply an initialized loop.
    static std::expected<safe::Owned<Timeout>, errors::Error>
    create(safe::Borrowed<safe::QuickJSContext> quickJSContext, safe::Borrowed<safe::UvLoop> uvLoop,
        std::function<void(safe::Borrowed<safe::QuickJSContext>)> jsExecutePendingJobs);

    ~Timeout();
    Timeout(const Timeout&) = delete;
    Timeout& operator=(const Timeout&) = delete;
    Timeout(Timeout&&) = delete;
    Timeout& operator=(Timeout&&) = delete;

    // First call requires a live context/runtime; permanently rejects new timers.
    // Later calls are safe after QuickJS destruction. Does not execute JS callbacks
    // or alter a pending JS exception. Wrong-thread use terminates the process.
    void shutdown() noexcept;

    safe::BorrowTracker<Timeout> borrowTracker = {};

    safe::Borrowed<safe::QuickJSContext> quickJSContext = {};

    safe::Borrowed<safe::UvLoop> uvLoop = {};

    std::function<void(safe::Borrowed<safe::QuickJSContext>)> jsExecutePendingJobs = {};

    std::thread::id ownerThreadID = {};

    int32_t timerIDCounter = 0; // Last allocated timer ID; allocation starts at 1.

    std::map<int32_t, Timer> timerMap =
        {}; // Host-owned JS references; released on firing/cancel/shutdown.

    bool shuttingDown = false;
};

// callback: function; delay: normalized integer milliseconds in [0, 2147483647].
// Returns a timer ID in [1, INT32_MAX], or JS_EXCEPTION. JS owns coercion,
// clamping, and forwarding extra callback arguments. Requires timeout's context
// and owner thread. Libuv's zero-delay timer runs on a subsequent loop iteration.
JSValue timeoutSet(safe::Borrowed<safe::QuickJSContext> quickJSContext, JSValueConst thisValue,
    int argc, JSValueConst* argv, safe::Borrowed<Timeout> timeout);

// timerID: nonnegative safe integer. Unknown/cleared IDs have no effect.
// Returns undefined, or JS_EXCEPTION. Only cancels this state's timers.
JSValue timeoutClear(safe::Borrowed<safe::QuickJSContext> quickJSContext, JSValueConst thisValue,
    int argc, JSValueConst* argv, safe::Borrowed<Timeout> timeout);

// Registers amj:timeout_impl, exporting timeoutSet and timeoutClear. Call once
// per context before loading timeout.js. Stores WeakOwned<Timeout>; never deletes it.
// The host shuts it down before freeing the context. Calls through expired
// carriers report a JS error. Returns a context-owned module, or
// nullptr with a pending exception.
JSModuleDef* createTimeoutImplModule(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    safe::Borrowed<Timeout> timeout);

} // namespace amj::javascript
