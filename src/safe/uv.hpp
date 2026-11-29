#pragma once

#include "safe.hpp"

#include <uv.h>
#if defined(_WIN32)
#include <uv/win.h>
#else
#include <uv/unix.h>
#endif

#include <any>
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

const std::error_category& uvErrorCategory() noexcept;

class UvLoop {
public:
    [[nodiscard]] static std::expected<UvLoop, std::error_code> create() noexcept;

    ~UvLoop() noexcept;
    UvLoop(const UvLoop&) = delete;
    UvLoop& operator=(const UvLoop&) = delete;
    UvLoop(UvLoop&& other) noexcept : state(std::move(other.state)) {}
    UvLoop& operator=(UvLoop&&) = delete;

    [[nodiscard]] std::error_code
    close(std::source_location sourceLocation = std::source_location::current()) noexcept;

    [[nodiscard]] uv_loop_t*
    get(std::source_location sourceLocation = std::source_location::current()) const noexcept;

    [[nodiscard]] Borrowed<UvLoop>
    borrow(std::source_location sourceLocation = std::source_location::current()) noexcept;

private:
    UvLoop() noexcept = default;

    struct State {
        uv_loop_t uvLoop = {};
        Borrower borrowers = {};
    };
    std::unique_ptr<State> state = nullptr;
};

// Handles own their callback payload T. All operations require the loop's owner
// thread. Native handle->data is reserved for internal state; callbacks recover
// their payload with getData(nativeHandle). Only pass this wrapper's live native
// handles to getData(), and do not call uv_close() on them directly.
// Payloads and loop borrows survive close() until the native close callback runs.
// create() converts allocation failures to error codes; other payload construction
// exceptions propagate. Payload destruction must not throw.
template <typename T> class UvTimerHandle {
public:
    [[nodiscard]] static std::expected<UvTimerHandle, std::error_code>
    create(Borrowed<UvLoop> uvLoop, T data) {
        try {
            std::unique_ptr<State> state =
                std::make_unique<State>(std::move(uvLoop), std::move(data));
            const int status = uv_timer_init(state->uvLoop.get(), &state->uvTimerHandle);
            if (status != 0) {
                return std::unexpected(std::error_code(status, uvErrorCategory()));
            }
            state->uvTimerHandle.data = &state->selfPtr;
            UvTimerHandle uvTimerHandle;
            uvTimerHandle.state = std::move(state);
            return uvTimerHandle;
        } catch (const std::bad_alloc&) {
            return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
        }
    }

    ~UvTimerHandle() noexcept {
        const std::error_code errorCode = close();
        if (errorCode) {
            print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                 ": UvTimerHandle.close: ", errorCode, "\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
    }
    UvTimerHandle(const UvTimerHandle&) = delete;
    UvTimerHandle& operator=(const UvTimerHandle&) = delete;
    UvTimerHandle(UvTimerHandle&& other) noexcept : state(std::move(other.state)) {}
    UvTimerHandle& operator=(UvTimerHandle&&) = delete;

    [[nodiscard]] std::error_code
    close(std::source_location sourceLocation = std::source_location::current()) noexcept {
        if (state == nullptr) {
            return {};
        }
        if (!state->borrowers.empty()) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": closed UvTimerHandle with outstanding borrowers:\n"}));
            for (const Borrower& borrower : state->borrowers) {
                print(std::cerr,
                    std::to_array<PrintArg>({"- ", borrower.getSourceLocation(), "\n"}));
            }
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        uv_close(reinterpret_cast<uv_handle_t*>(&state.release()->uvTimerHandle),
            [](uv_handle_t* uvHandle) noexcept {
                State* const* state = std::any_cast<State*>(static_cast<std::any*>(uvHandle->data));
                if (state == nullptr || *state == nullptr) {
                    print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                         ": UvTimerHandle close callback: invalid state\n"}));
                    printStackTrace(std::cerr, 1, 30);
                    std::terminate();
                }
                delete *state;
            });
        return {};
    }

    [[nodiscard]] uv_timer_t*
    get(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (state == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": UvTimerHandle is closed or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return &state->uvTimerHandle;
    }

    [[nodiscard]] Borrowed<UvTimerHandle>
    borrow(std::source_location sourceLocation = std::source_location::current()) noexcept {
        uv_timer_t* uvTimerHandle = get(sourceLocation);
        return Borrowed<UvTimerHandle>(sourceLocation, state->borrowers, uvTimerHandle);
    }

    [[nodiscard]] static T& getData(uv_timer_t* uvTimerHandle) noexcept {
        if (uvTimerHandle == nullptr || uvTimerHandle->data == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                 ": UvTimerHandle.getData: missing handle or state\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        State* const* state = std::any_cast<State*>(static_cast<std::any*>(uvTimerHandle->data));
        if (state == nullptr || *state == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                 ": UvTimerHandle.getData: invalid state\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return (*state)->data;
    }

private:
    UvTimerHandle() noexcept = default;

    struct State {
        State(Borrowed<UvLoop> uvLoop, T data)
            : uvLoop(std::move(uvLoop)), data(std::move(data)), selfPtr(this) {}

        Borrowed<UvLoop> uvLoop = {};
        uv_timer_t uvTimerHandle = {};
        Borrower borrowers = {};
        T data = {};
        std::any selfPtr = {};
    };
    std::unique_ptr<State> state = nullptr;
};

template <typename T> class UvPollHandle {
public:
    [[nodiscard]] static std::expected<UvPollHandle, std::error_code>
    create(Borrowed<UvLoop> uvLoop, uv_os_sock_t socket, T data) {
        try {
            std::unique_ptr<State> state =
                std::make_unique<State>(std::move(uvLoop), std::move(data));
            const int status =
                uv_poll_init_socket(state->uvLoop.get(), &state->uvPollHandle, socket);
            if (status != 0) {
                return std::unexpected(std::error_code(status, uvErrorCategory()));
            }
            state->uvPollHandle.data = &state->selfPtr;
            UvPollHandle uvPollHandle;
            uvPollHandle.state = std::move(state);
            return uvPollHandle;
        } catch (const std::bad_alloc&) {
            return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
        }
    }

    ~UvPollHandle() noexcept {
        const std::error_code errorCode = close();
        if (errorCode) {
            print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                 ": UvPollHandle.close: ", errorCode, "\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
    }
    UvPollHandle(const UvPollHandle&) = delete;
    UvPollHandle& operator=(const UvPollHandle&) = delete;
    UvPollHandle(UvPollHandle&& other) noexcept : state(std::move(other.state)) {}
    UvPollHandle& operator=(UvPollHandle&&) = delete;

    [[nodiscard]] std::error_code
    close(std::source_location sourceLocation = std::source_location::current()) noexcept {
        if (state == nullptr) {
            return {};
        }
        if (!state->borrowers.empty()) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": closed UvPollHandle with outstanding borrowers:\n"}));
            for (const Borrower& borrower : state->borrowers) {
                print(std::cerr,
                    std::to_array<PrintArg>({"- ", borrower.getSourceLocation(), "\n"}));
            }
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        uv_close(reinterpret_cast<uv_handle_t*>(&state.release()->uvPollHandle),
            [](uv_handle_t* uvHandle) noexcept {
                State* const* state = std::any_cast<State*>(static_cast<std::any*>(uvHandle->data));
                if (state == nullptr || *state == nullptr) {
                    print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                         ": UvPollHandle close callback: invalid state\n"}));
                    printStackTrace(std::cerr, 1, 30);
                    std::terminate();
                }
                delete *state;
            });
        return {};
    }

    [[nodiscard]] uv_poll_t*
    get(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (state == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": UvPollHandle is closed or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return &state->uvPollHandle;
    }

    [[nodiscard]] Borrowed<UvPollHandle>
    borrow(std::source_location sourceLocation = std::source_location::current()) noexcept {
        uv_poll_t* uvPollHandle = get(sourceLocation);
        return Borrowed<UvPollHandle>(sourceLocation, state->borrowers, uvPollHandle);
    }

    [[nodiscard]] static T& getData(uv_poll_t* uvPollHandle) noexcept {
        if (uvPollHandle == nullptr || uvPollHandle->data == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                 ": UvPollHandle.getData: missing handle or state\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        State* const* state = std::any_cast<State*>(static_cast<std::any*>(uvPollHandle->data));
        if (state == nullptr || *state == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                 ": UvPollHandle.getData: invalid state\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return (*state)->data;
    }

private:
    UvPollHandle() noexcept = default;

    struct State {
        State(Borrowed<UvLoop> uvLoop, T data)
            : uvLoop(std::move(uvLoop)), data(std::move(data)), selfPtr(this) {}

        Borrowed<UvLoop> uvLoop = {};
        uv_poll_t uvPollHandle = {};
        Borrower borrowers = {};
        T data = {};
        std::any selfPtr = {};
    };
    std::unique_ptr<State> state = nullptr;
};

template <typename T> class UvAsyncHandle {
public:
    [[nodiscard]] static std::expected<UvAsyncHandle, std::error_code>
    create(Borrowed<UvLoop> uvLoop, uv_async_cb uvAsyncCallback, T data) {
        try {
            std::unique_ptr<State> state =
                std::make_unique<State>(std::move(uvLoop), std::move(data));
            const int status =
                uv_async_init(state->uvLoop.get(), &state->uvAsyncHandle, uvAsyncCallback);
            if (status != 0) {
                return std::unexpected(std::error_code(status, uvErrorCategory()));
            }
            state->uvAsyncHandle.data = &state->selfPtr;
            UvAsyncHandle uvAsyncHandle;
            uvAsyncHandle.state = std::move(state);
            return uvAsyncHandle;
        } catch (const std::bad_alloc&) {
            return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
        }
    }

    ~UvAsyncHandle() noexcept {
        const std::error_code errorCode = close();
        if (errorCode) {
            print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                 ": UvAsyncHandle.close: ", errorCode, "\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
    }
    UvAsyncHandle(const UvAsyncHandle&) = delete;
    UvAsyncHandle& operator=(const UvAsyncHandle&) = delete;
    UvAsyncHandle(UvAsyncHandle&& other) noexcept : state(std::move(other.state)) {}
    UvAsyncHandle& operator=(UvAsyncHandle&&) = delete;

    [[nodiscard]] std::error_code
    close(std::source_location sourceLocation = std::source_location::current()) noexcept {
        if (state == nullptr) {
            return {};
        }
        if (!state->borrowers.empty()) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": closed UvAsyncHandle with outstanding borrowers:\n"}));
            for (const Borrower& borrower : state->borrowers) {
                print(std::cerr,
                    std::to_array<PrintArg>({"- ", borrower.getSourceLocation(), "\n"}));
            }
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        uv_close(reinterpret_cast<uv_handle_t*>(&state.release()->uvAsyncHandle),
            [](uv_handle_t* uvHandle) noexcept {
                State* const* state = std::any_cast<State*>(static_cast<std::any*>(uvHandle->data));
                if (state == nullptr || *state == nullptr) {
                    print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                         ": UvAsyncHandle close callback: invalid state\n"}));
                    printStackTrace(std::cerr, 1, 30);
                    std::terminate();
                }
                delete *state;
            });
        return {};
    }

    [[nodiscard]] uv_async_t*
    get(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (state == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": UvAsyncHandle is closed or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return &state->uvAsyncHandle;
    }

    [[nodiscard]] Borrowed<UvAsyncHandle>
    borrow(std::source_location sourceLocation = std::source_location::current()) noexcept {
        uv_async_t* uvAsyncHandle = get(sourceLocation);
        return Borrowed<UvAsyncHandle>(sourceLocation, state->borrowers, uvAsyncHandle);
    }

    [[nodiscard]] static T& getData(uv_async_t* uvAsyncHandle) noexcept {
        if (uvAsyncHandle == nullptr || uvAsyncHandle->data == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                 ": UvAsyncHandle.getData: missing handle or state\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        State* const* state = std::any_cast<State*>(static_cast<std::any*>(uvAsyncHandle->data));
        if (state == nullptr || *state == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                 ": UvAsyncHandle.getData: invalid state\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return (*state)->data;
    }

private:
    UvAsyncHandle() noexcept = default;

    struct State {
        State(Borrowed<UvLoop> uvLoop, T data)
            : uvLoop(std::move(uvLoop)), data(std::move(data)), selfPtr(this) {}

        Borrowed<UvLoop> uvLoop = {};
        uv_async_t uvAsyncHandle = {};
        Borrower borrowers = {};
        T data = {};
        std::any selfPtr = {};
    };
    std::unique_ptr<State> state = nullptr;
};

} // namespace amj::safe
