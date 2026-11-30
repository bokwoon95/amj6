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
#include <utility>

namespace amj::safe {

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
        Owned<UvLoop> uvLoop(std::make_unique<UvLoop>());
        const int status = uv_loop_init(&uvLoop->nativeHandle);
        if (status != 0) {
            return std::unexpected(std::error_code(status, uvErrorCategory()));
        }
        uvLoop->initialized = true;
        return uvLoop;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

void UvLoop::close(UvLoop* uvLoop) noexcept {
    if (uvLoop->initialized) {
        const int status = uv_loop_close(&uvLoop->nativeHandle);
        if (status != 0) {
            print(std::cerr,
                std::to_array<PrintArg>({std::source_location::current(),
                    ": UvLoop.close: ", std::error_code(status, uvErrorCategory()), "\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
    }
    delete uvLoop;
}

std::expected<Owned<UvTimerHandle>, std::error_code> UvTimerHandle::create(Borrowed<UvLoop> uvLoop,
    Any userData) noexcept {
    try {
        Owned<UvTimerHandle> uvTimerHandle(std::make_unique<UvTimerHandle>());
        uvTimerHandle->uvLoop = std::move(uvLoop);
        uvTimerHandle->userData = std::move(userData);
        const std::error_code errorCode = uvTimerHandle->selfPtr.assign(uvTimerHandle.get());
        if (errorCode) {
            return std::unexpected(errorCode);
        }
        const int status =
            uv_timer_init(&uvTimerHandle->uvLoop->nativeHandle, &uvTimerHandle->nativeHandle);
        if (status != 0) {
            return std::unexpected(std::error_code(status, uvErrorCategory()));
        }
        uvTimerHandle->nativeHandle.data = &uvTimerHandle->selfPtr;
        uvTimerHandle->initialized = true;
        return uvTimerHandle;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

void UvTimerHandle::close(UvTimerHandle* uvTimerHandle) noexcept {
    if (!uvTimerHandle->initialized) {
        delete uvTimerHandle;
        return;
    }
    uv_close(reinterpret_cast<uv_handle_t*>(&uvTimerHandle->nativeHandle),
        [](uv_handle_t* uvHandle) noexcept {
            delete static_cast<Any*>(uvHandle->data)->cast<UvTimerHandle*>();
        });
    // uv_close stops ordinary callbacks and defers deletion. Application payload
    // borrows end now; only selfPtr, native storage, and the loop borrow survive.
    uvTimerHandle->userData = Any();
}

std::expected<Owned<UvPollHandle>, std::error_code> UvPollHandle::create(Borrowed<UvLoop> uvLoop,
    uv_os_sock_t socket, Any userData) noexcept {
    try {
        Owned<UvPollHandle> uvPollHandle(std::make_unique<UvPollHandle>());
        uvPollHandle->uvLoop = std::move(uvLoop);
        uvPollHandle->userData = std::move(userData);
        const std::error_code errorCode = uvPollHandle->selfPtr.assign(uvPollHandle.get());
        if (errorCode) {
            return std::unexpected(errorCode);
        }
        const int status = uv_poll_init_socket(&uvPollHandle->uvLoop->nativeHandle,
            &uvPollHandle->nativeHandle, socket);
        if (status != 0) {
            return std::unexpected(std::error_code(status, uvErrorCategory()));
        }
        uvPollHandle->nativeHandle.data = &uvPollHandle->selfPtr;
        uvPollHandle->initialized = true;
        return uvPollHandle;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

void UvPollHandle::close(UvPollHandle* uvPollHandle) noexcept {
    if (!uvPollHandle->initialized) {
        delete uvPollHandle;
        return;
    }
    uv_close(reinterpret_cast<uv_handle_t*>(&uvPollHandle->nativeHandle),
        [](uv_handle_t* uvHandle) noexcept {
            delete static_cast<Any*>(uvHandle->data)->cast<UvPollHandle*>();
        });
    // No ordinary poll callback can start after closure has been scheduled.
    uvPollHandle->userData = Any();
}

std::expected<Owned<UvAsyncHandle>, std::error_code> UvAsyncHandle::create(Borrowed<UvLoop> uvLoop,
    uv_async_cb uvAsyncCallback, Any userData) noexcept {
    try {
        Owned<UvAsyncHandle> uvAsyncHandle(std::make_unique<UvAsyncHandle>());
        uvAsyncHandle->uvLoop = std::move(uvLoop);
        uvAsyncHandle->userData = std::move(userData);
        const std::error_code errorCode = uvAsyncHandle->selfPtr.assign(uvAsyncHandle.get());
        if (errorCode) {
            return std::unexpected(errorCode);
        }
        const int status = uv_async_init(&uvAsyncHandle->uvLoop->nativeHandle,
            &uvAsyncHandle->nativeHandle, uvAsyncCallback);
        if (status != 0) {
            return std::unexpected(std::error_code(status, uvErrorCategory()));
        }
        uvAsyncHandle->nativeHandle.data = &uvAsyncHandle->selfPtr;
        uvAsyncHandle->initialized = true;
        return uvAsyncHandle;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

void UvAsyncHandle::close(UvAsyncHandle* uvAsyncHandle) noexcept {
    if (!uvAsyncHandle->initialized) {
        delete uvAsyncHandle;
        return;
    }
    uv_close(reinterpret_cast<uv_handle_t*>(&uvAsyncHandle->nativeHandle),
        [](uv_handle_t* uvHandle) noexcept {
            delete static_cast<Any*>(uvHandle->data)->cast<UvAsyncHandle*>();
        });
    // The close callback only uses selfPtr, not the application payload.
    uvAsyncHandle->userData = Any();
}

} // namespace amj::safe
