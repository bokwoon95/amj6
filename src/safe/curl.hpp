#pragma once

#include "safe.hpp"

#include <curl/curl.h>
#include <curl/multi.h>

#include <expected>
#include <memory>
#include <source_location>
#include <system_error>
#include <utility>

namespace amj::safe {

const std::error_category& curlErrorCategory() noexcept;

const std::error_category& curlMErrorCategory() noexcept;

// libcurl global initialization is the caller's responsibility. All operations
// require serialized access. Close attached easy handles before their multi
// handle. Do not close handles inside libcurl callbacks or manually change
// associations managed by these wrappers.
//
// Each wrapper owns stable Any userData until native cleanup finishes.
// getUserDataPointer() supplies its address for C callback-data options. Callbacks
// check for null, cast userdata to Any*, then call cast<T>() to check the payload.
// Only use live userdata. Install compatible callbacks before using it as I/O data:
// curl's default callbacks expect FILE*, not Any*. Store Borrowed<T> in Any for
// tracked dependencies, or owned values for registration-specific payloads.
class CurlMultiHandle {
public:
    [[nodiscard]] static std::expected<CurlMultiHandle, std::error_code>
    create(Any userData) noexcept;

    ~CurlMultiHandle() noexcept;
    CurlMultiHandle(const CurlMultiHandle&) = delete;
    CurlMultiHandle& operator=(const CurlMultiHandle&) = delete;
    CurlMultiHandle(CurlMultiHandle&& other) noexcept : state(std::move(other.state)) {}
    CurlMultiHandle& operator=(CurlMultiHandle&&) = delete;

    // Failed cleanup retains ownership and userdata; destruction with an
    // unhandled error is fatal.
    [[nodiscard]] std::error_code
    close(std::source_location sourceLocation = std::source_location::current()) noexcept;

    [[nodiscard]] CURLM*
    get(std::source_location sourceLocation = std::source_location::current()) const noexcept;

    [[nodiscard]] Borrowed<CurlMultiHandle>
    borrow(std::source_location sourceLocation = std::source_location::current()) noexcept;

    [[nodiscard]] void* getUserDataPointer() const noexcept;

private:
    CurlMultiHandle() noexcept = default;

    struct State {
        CURLM* ownedCurlMultiHandle = nullptr;
        Borrower borrowers = {};
        Any userData = {};
    };
    std::unique_ptr<State> state = nullptr;
};

class CurlEasyHandle {
public:
    // Initially detached. CURLOPT_PRIVATE points to getUserDataPointer(); callers
    // may share it across callback slots, but must not replace CURLOPT_PRIVATE.
    [[nodiscard]] static std::expected<CurlEasyHandle, std::error_code>
    create(Any userData) noexcept;

    ~CurlEasyHandle() noexcept;
    CurlEasyHandle(const CurlEasyHandle&) = delete;
    CurlEasyHandle& operator=(const CurlEasyHandle&) = delete;
    CurlEasyHandle(CurlEasyHandle&& other) noexcept : state(std::move(other.state)) {}
    CurlEasyHandle& operator=(CurlEasyHandle&&) = delete;

    // Attaching to the current multi is a no-op. A different multi requires
    // explicit detachment first. Empty multi borrows are rejected.
    [[nodiscard]] std::error_code attach(Borrowed<CurlMultiHandle> curlMultiHandle) noexcept;

    // Retains the easy handle and callback userdata. Already detached or closed
    // is a no-op. Failure preserves the current association and its borrow.
    [[nodiscard]] std::error_code detach() noexcept;

    [[nodiscard]] std::error_code
    close(std::source_location sourceLocation = std::source_location::current()) noexcept;

    [[nodiscard]] CURL*
    get(std::source_location sourceLocation = std::source_location::current()) const noexcept;

    [[nodiscard]] Borrowed<CurlEasyHandle>
    borrow(std::source_location sourceLocation = std::source_location::current()) noexcept;

    [[nodiscard]] void* getUserDataPointer() const noexcept;

private:
    CurlEasyHandle() noexcept = default;

    struct State {
        Borrowed<CurlMultiHandle> curlMultiHandle = {};
        CURL* ownedCurlEasyHandle = nullptr;
        Borrower borrowers = {};
        Any userData = {};
    };
    std::unique_ptr<State> state = nullptr;
};

} // namespace amj::safe
