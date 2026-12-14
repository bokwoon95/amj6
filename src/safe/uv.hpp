#pragma once

#include "safe.hpp"

#include <uv.h>

#include <cstdint>
#include <expected>
#include <system_error>
#include <thread>

namespace amj::safe {

const std::error_category& uvErrorCategory() noexcept;

struct UvLoop {
    BorrowTracker<UvLoop> borrowTracker = {};
    ~UvLoop() = default;
    UvLoop(const UvLoop&) = delete;
    UvLoop& operator=(const UvLoop&) = delete;
    UvLoop(UvLoop&&) = delete;
    UvLoop& operator=(UvLoop&&) = delete;

    [[nodiscard]] static std::expected<Owned<UvLoop>, std::error_code> create() noexcept;

    // Called explicitly by the coordinator, and by destroy(). Only drain after
    // services have stopped: every handle must be closing and all queued work
    // must be detached from JS. Never run application callbacks during teardown.
    // Stop JS/native application execution before calling this on the owner thread.
    // Foreign/raw requests must already be completed: draining is reserved for
    // wrapper-managed handles and accounted work. Live registrations or outstanding
    // external borrows are contract violations, not permission to free native memory.
    void shutdown() noexcept;

    uv_loop_t nativeHandle = {};
    bool initialized = false;
    bool shuttingDown = false;
    std::thread::id ownerThreadID = {};
    // Owner-thread accounting for submitted asynchronous work. Detached work
    // has only a weak loop reference; its completion performs native cleanup only.
    int64_t pendingWork = 0;
    int64_t detachedWork = 0;

private:
    friend class Owned<UvLoop>;
    UvLoop() noexcept = default;
    static void destroy(UvLoop* uvLoop) noexcept;
    int initialize() noexcept;
};

// Native data points to selfPtr, an Any containing a non-owning pointer to this
// resource. Only recover it inside legitimate libuv callbacks. destroy() consumes
// the allocation and deletes it in the native close callback. Application userData
// is cleared synchronously after uv_close stops ordinary callbacks; the native
// storage, selfPtr, and weak loop reference remain until deletion. Active callbacks must
// retain their own tracked service borrows before closing a handle, and must not
// access its userData afterward. Never overwrite nativeHandle.data or uv_close
// the handle outside this ownership protocol. All operations require the loop's
// owner thread. Native resources must be created/owned through these factories.
// The self-pointer is not a tracked borrow: validity comes from libuv's callback
// lifecycle. Application payloads retaining other services must use Borrowed<T>.
// Closing an owner schedules deletion; UvLoop::destroy drains these callbacks
// before freeing native loop storage, including during exception unwinding.
struct UvTimerHandle {
    BorrowTracker<UvTimerHandle> borrowTracker = {};
    ~UvTimerHandle() = default;
    UvTimerHandle(const UvTimerHandle&) = delete;
    UvTimerHandle& operator=(const UvTimerHandle&) = delete;
    UvTimerHandle(UvTimerHandle&&) = delete;
    UvTimerHandle& operator=(UvTimerHandle&&) = delete;

    [[nodiscard]] static std::expected<Owned<UvTimerHandle>, std::error_code>
    create(Borrowed<UvLoop> uvLoop, Any userData) noexcept;

    Weak<UvLoop> uvLoop = {};
    uv_timer_t nativeHandle = {};
    bool initialized = false;
    Any selfPtr = {};
    Any userData = {};

private:
    friend class Owned<UvTimerHandle>;
    UvTimerHandle() noexcept = default;
    static void destroy(UvTimerHandle* uvTimerHandle) noexcept;
    int initialize(Borrowed<UvLoop> uvLoop) noexcept;
};

struct UvPollHandle {
    BorrowTracker<UvPollHandle> borrowTracker = {};
    ~UvPollHandle() = default;
    UvPollHandle(const UvPollHandle&) = delete;
    UvPollHandle& operator=(const UvPollHandle&) = delete;
    UvPollHandle(UvPollHandle&&) = delete;
    UvPollHandle& operator=(UvPollHandle&&) = delete;

    [[nodiscard]] static std::expected<Owned<UvPollHandle>, std::error_code>
    create(Borrowed<UvLoop> uvLoop, uv_os_sock_t socket, Any userData) noexcept;

    Weak<UvLoop> uvLoop = {};
    uv_poll_t nativeHandle = {};
    bool initialized = false;
    Any selfPtr = {};
    Any userData = {};

private:
    friend class Owned<UvPollHandle>;
    UvPollHandle() noexcept = default;
    static void destroy(UvPollHandle* uvPollHandle) noexcept;
    int initialize(Borrowed<UvLoop> uvLoop, uv_os_sock_t socket) noexcept;
};

struct UvAsyncHandle {
    BorrowTracker<UvAsyncHandle> borrowTracker = {};
    ~UvAsyncHandle() = default;
    UvAsyncHandle(const UvAsyncHandle&) = delete;
    UvAsyncHandle& operator=(const UvAsyncHandle&) = delete;
    UvAsyncHandle(UvAsyncHandle&&) = delete;
    UvAsyncHandle& operator=(UvAsyncHandle&&) = delete;

    [[nodiscard]] static std::expected<Owned<UvAsyncHandle>, std::error_code>
    create(Borrowed<UvLoop> uvLoop, uv_async_cb uvAsyncCallback, Any userData) noexcept;

    Weak<UvLoop> uvLoop = {};
    uv_async_t nativeHandle = {};
    bool initialized = false;
    Any selfPtr = {};
    Any userData = {};

private:
    friend class Owned<UvAsyncHandle>;
    UvAsyncHandle() noexcept = default;
    static void destroy(UvAsyncHandle* uvAsyncHandle) noexcept;
    int initialize(Borrowed<UvLoop> uvLoop, uv_async_cb uvAsyncCallback) noexcept;
};

} // namespace amj::safe
