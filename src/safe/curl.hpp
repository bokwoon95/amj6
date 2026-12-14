#pragma once

#include "safe.hpp"

#include <curl/curl.h>
#include <curl/multi.h>

#include <cstdint>
#include <expected>
#include <string>
#include <system_error>
#include <vector>

namespace amj::safe {

const std::error_category& curlErrorCategory() noexcept;
const std::error_category& curlMErrorCategory() noexcept;

// Global libcurl initialization belongs to the caller. Operations are serialized.
// Native pointers are owned by these resources and released by consuming destroy().
// Never directly clean up nativeHandle or replace callback-data bindings. userData
// remains alive through native cleanup; callbacks recover its Any under curl's
// callback contract. Native resources must be created/owned through these factories.
// Easy creation reserves CURLOPT_PRIVATE for &userData. When configuring other
// data slots, install matching callbacks: curl's default I/O callbacks expect FILE*,
// not Any*. A raw service/state pointer in userData is valid only during the native
// registration's lifetime; close that registration before freeing its dependencies.
struct CurlMultiHandle {
    BorrowTracker<CurlMultiHandle> borrowTracker = {};
    ~CurlMultiHandle() = default;
    CurlMultiHandle(const CurlMultiHandle&) = delete;
    CurlMultiHandle& operator=(const CurlMultiHandle&) = delete;
    CurlMultiHandle(CurlMultiHandle&&) = delete;
    CurlMultiHandle& operator=(CurlMultiHandle&&) = delete;

    [[nodiscard]] static std::expected<Owned<CurlMultiHandle>, std::error_code>
    create(Any userData) noexcept;

    CURLM* nativeHandle = nullptr; // Owned; released by curl_multi_cleanup.
    Any userData = {};

private:
    friend class Owned<CurlMultiHandle>;
    CurlMultiHandle() noexcept = default;
    static void destroy(CurlMultiHandle* curlMultiHandle) noexcept;
};

struct CurlEasyHandle {
    BorrowTracker<CurlEasyHandle> borrowTracker = {};
    ~CurlEasyHandle() = default;
    CurlEasyHandle(const CurlEasyHandle&) = delete;
    CurlEasyHandle& operator=(const CurlEasyHandle&) = delete;
    CurlEasyHandle(CurlEasyHandle&&) = delete;
    CurlEasyHandle& operator=(CurlEasyHandle&&) = delete;

    [[nodiscard]] static std::expected<Owned<CurlEasyHandle>, std::error_code>
    create(Any userData) noexcept;

    // Explicit attachment operations can report recoverable operational failures.
    // destroy() treats a failed detach as a fatal cleanup-contract violation.
    [[nodiscard]] std::error_code attach(Borrowed<CurlMultiHandle> curlMultiHandle) noexcept;
    [[nodiscard]] std::error_code detach() noexcept;

    // Configure request storage before attachment. Headers are copied into an
    // owned native list; the upload buffer is moved, not copied. Set the body
    // at most once and discard the handle after a configuration error. Storage
    // remains alive through detach and native cleanup, regardless of member order.
    // Do not set CURLOPT_HTTPHEADER/POSTFIELDS/POSTFIELDSIZE directly or reset
    // the native handle: those bindings belong to these operations.
    [[nodiscard]] std::error_code appendRequestHeader(const std::string& header) noexcept;
    [[nodiscard]] std::error_code setRequestBody(std::vector<uint8_t>&& requestBody) noexcept;

    Borrowed<CurlMultiHandle> curlMultiHandle = {};
    CURL* nativeHandle = nullptr; // Owned; released by curl_easy_cleanup.
    Any userData = {};

private:
    friend class Owned<CurlEasyHandle>;
    CurlEasyHandle() noexcept = default;
    static void destroy(CurlEasyHandle* curlEasyHandle) noexcept;

    curl_slist* ownedRequestHeaders = nullptr;
    std::vector<uint8_t> requestBody = {};
    bool requestBodySet = false;
};

} // namespace amj::safe
