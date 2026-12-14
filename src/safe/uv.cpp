#include "uv.hpp"

#include "safe.hpp"

#include <uv.h>

#include <array>
#include <exception>
#include <expected>
#include <iostream>
#include <memory>
#include <new>
#include <source_location>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace amj::safe {
namespace this_thread = std::this_thread;

namespace {
class UvErrorCategory final : public std::error_category {
public:
    const char* name() const noexcept override {
        return "uv";
    }
    std::string message(int status) const override {
        return uv_strerror(status);
    }
};

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
const UvErrorCategory uvErrorCategoryInstance;
} // namespace

const std::error_category& uvErrorCategory() noexcept {
    return uvErrorCategoryInstance;
}

std::expected<Owned<UvLoop>, std::error_code> UvLoop::create() noexcept {
    try {
        Owned<UvLoop> uvLoop(std::unique_ptr<UvLoop>(new UvLoop()));
        const int status = uvLoop->initialize();
        if (status != 0) {
            return std::unexpected(std::error_code(status, uvErrorCategory()));
        }
        return uvLoop;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

int UvLoop::initialize() noexcept {
    // Native acquisition and recording its cleanup obligation are inseparable.
    const int status = uv_loop_init(&nativeHandle);
    if (status == 0) {
        ownerThreadID = this_thread::get_id();
        initialized = true;
    }
    return status;
}

void UvLoop::shutdown() noexcept {
    if (!initialized || shuttingDown) {
        return;
    }
    if (this_thread::get_id() != ownerThreadID) {
        std::terminate();
    }
    shuttingDown = true;
    bool hasOpenHandles = false;
    uv_walk(
        &nativeHandle,
        [](uv_handle_t* uvHandle, void* argument) noexcept {
            if (uv_is_closing(uvHandle) == 0) {
                *static_cast<bool*>(argument) = true;
            }
        },
        &hasOpenHandles
    );
    if (hasOpenHandles || pendingWork != detachedWork) {
        print(std::cerr,
            std::to_array<PrintArg>({std::source_location::current(),
                ": UvLoop.shutdown: stop services and detach work before draining cleanup\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    // Failed construction can leave uv_close callbacks queued. Once services
    // have stopped, only native-only close/detached-work callbacks remain.
    // Native loop storage survives until this drain finishes, even on unwind.
    // This loop is reserved for the wrapper handles and accounted native work;
    // foreign requests must be completed before entering this cleanup protocol.
    while (uv_loop_alive(&nativeHandle) != 0) {
        uv_run(&nativeHandle, UV_RUN_DEFAULT);
    }
    // During consuming destruction weak locks fail. Detached completions can
    // then only free their own storage, not update this object's counters. Native
    // loop quiescence confirms that all accounted work has actually completed.
    pendingWork = 0;
    detachedWork = 0;
}

void UvLoop::destroy(UvLoop* uvLoop) noexcept {
    uvLoop->shutdown();
    if (uvLoop->initialized) {
        const int status = uv_loop_close(&uvLoop->nativeHandle);
        if (status != 0) {
            print(std::cerr,
                std::to_array<PrintArg>({std::source_location::current(),
                    ": UvLoop.destroy: ", std::error_code(status, uvErrorCategory()), "\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
    }
    // Owned transfers the wrapper to destroy(); native cleanup is complete above.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    delete uvLoop;
}

std::expected<Owned<UvTimerHandle>, std::error_code> UvTimerHandle::create(Borrowed<UvLoop> uvLoop,
    Any userData) noexcept {
    try {
        Owned<UvTimerHandle> uvTimerHandle(std::unique_ptr<UvTimerHandle>(new UvTimerHandle()));
        uvTimerHandle->uvLoop = uvLoop.weak();
        uvTimerHandle->userData = std::move(userData);
        // Finish allocation before the native acquisition/commit operation.
        uvTimerHandle->selfPtr = Any(uvTimerHandle.get());
        const int status = uvTimerHandle->initialize(std::move(uvLoop));
        if (status != 0) {
            return std::unexpected(std::error_code(status, uvErrorCategory()));
        }
        return uvTimerHandle;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

int UvTimerHandle::initialize(Borrowed<UvLoop> uvLoop) noexcept {
    if (!uvLoop->initialized || uvLoop->shuttingDown ||
        this_thread::get_id() != uvLoop->ownerThreadID) {
        return UV_EINVAL;
    }
    // Commit callback recovery and the cleanup flag before throwing setup resumes.
    const int status = uv_timer_init(&uvLoop->nativeHandle, &nativeHandle);
    if (status == 0) {
        nativeHandle.data = &selfPtr;
        initialized = true;
    }
    return status;
}

void UvTimerHandle::destroy(UvTimerHandle* uvTimerHandle) noexcept {
    if (!uvTimerHandle->initialized) {
        // Owned transferred ownership to destroy(); libuv never acquired this handle.
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        delete uvTimerHandle;
        return;
    }
    // libuv requires converting concrete handles to its common handle type.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    uv_close(reinterpret_cast<uv_handle_t*>(&uvTimerHandle->nativeHandle),
        [](uv_handle_t* uvHandle) noexcept {
            // destroy() deferred deletion here: libuv now permits freeing handle storage.
            // Any recovers the owning allocation, not a borrowed callback argument.
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            delete static_cast<Any*>(uvHandle->data)->cast<UvTimerHandle*>();
        });
    // uv_close stops ordinary callbacks and defers deletion. Application payload
    // borrows end now; only selfPtr, native storage, and a weak loop reference survive.
    uvTimerHandle->userData = Any();
}

// uv.h provides uv_os_sock_t through its platform-specific headers.
std::expected<Owned<UvPollHandle>, std::error_code> UvPollHandle::create(Borrowed<UvLoop> uvLoop,
    // NOLINTNEXTLINE(misc-include-cleaner)
    uv_os_sock_t socket, Any userData) noexcept {
    try {
        Owned<UvPollHandle> uvPollHandle(std::unique_ptr<UvPollHandle>(new UvPollHandle()));
        uvPollHandle->uvLoop = uvLoop.weak();
        uvPollHandle->userData = std::move(userData);
        uvPollHandle->selfPtr = Any(uvPollHandle.get());
        const int status = uvPollHandle->initialize(std::move(uvLoop), socket);
        if (status != 0) {
            return std::unexpected(std::error_code(status, uvErrorCategory()));
        }
        return uvPollHandle;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

// uv.h provides uv_os_sock_t through its platform-specific headers.
// NOLINTNEXTLINE(misc-include-cleaner)
int UvPollHandle::initialize(Borrowed<UvLoop> uvLoop, uv_os_sock_t socket) noexcept {
    if (!uvLoop->initialized || uvLoop->shuttingDown ||
        this_thread::get_id() != uvLoop->ownerThreadID) {
        return UV_EINVAL;
    }
    const int status = uv_poll_init_socket(&uvLoop->nativeHandle, &nativeHandle, socket);
    if (status == 0) {
        nativeHandle.data = &selfPtr;
        initialized = true;
    }
    return status;
}

void UvPollHandle::destroy(UvPollHandle* uvPollHandle) noexcept {
    if (!uvPollHandle->initialized) {
        // Owned transferred ownership to destroy(); libuv never acquired this handle.
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        delete uvPollHandle;
        return;
    }
    // libuv requires converting concrete handles to its common handle type.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    uv_close(reinterpret_cast<uv_handle_t*>(&uvPollHandle->nativeHandle),
        [](uv_handle_t* uvHandle) noexcept {
            // destroy() deferred deletion here: libuv now permits freeing handle storage.
            // Any recovers the owning allocation, not a borrowed callback argument.
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            delete static_cast<Any*>(uvHandle->data)->cast<UvPollHandle*>();
        });
    // No ordinary poll callback can start after closure has been scheduled.
    uvPollHandle->userData = Any();
}

std::expected<Owned<UvAsyncHandle>, std::error_code> UvAsyncHandle::create(Borrowed<UvLoop> uvLoop,
    uv_async_cb uvAsyncCallback, Any userData) noexcept {
    try {
        Owned<UvAsyncHandle> uvAsyncHandle(std::unique_ptr<UvAsyncHandle>(new UvAsyncHandle()));
        uvAsyncHandle->uvLoop = uvLoop.weak();
        uvAsyncHandle->userData = std::move(userData);
        uvAsyncHandle->selfPtr = Any(uvAsyncHandle.get());
        const int status = uvAsyncHandle->initialize(std::move(uvLoop), uvAsyncCallback);
        if (status != 0) {
            return std::unexpected(std::error_code(status, uvErrorCategory()));
        }
        return uvAsyncHandle;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

int UvAsyncHandle::initialize(Borrowed<UvLoop> uvLoop, uv_async_cb uvAsyncCallback) noexcept {
    if (!uvLoop->initialized || uvLoop->shuttingDown ||
        this_thread::get_id() != uvLoop->ownerThreadID) {
        return UV_EINVAL;
    }
    const int status = uv_async_init(&uvLoop->nativeHandle, &nativeHandle, uvAsyncCallback);
    if (status == 0) {
        nativeHandle.data = &selfPtr;
        initialized = true;
    }
    return status;
}

void UvAsyncHandle::destroy(UvAsyncHandle* uvAsyncHandle) noexcept {
    if (!uvAsyncHandle->initialized) {
        // Owned transferred ownership to destroy(); libuv never acquired this handle.
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        delete uvAsyncHandle;
        return;
    }
    // libuv requires converting concrete handles to its common handle type.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    uv_close(reinterpret_cast<uv_handle_t*>(&uvAsyncHandle->nativeHandle),
        [](uv_handle_t* uvHandle) noexcept {
            // destroy() deferred deletion here: libuv now permits freeing handle storage.
            // Any recovers the owning allocation, not a borrowed callback argument.
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            delete static_cast<Any*>(uvHandle->data)->cast<UvAsyncHandle*>();
        });
    // The close callback only uses selfPtr, not the application payload.
    uvAsyncHandle->userData = Any();
}

} // namespace amj::safe
