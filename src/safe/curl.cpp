#include "curl.hpp"

#include "safe.hpp"

#include <curl/curl.h>
#include <curl/easy.h>
#include <curl/multi.h>
#include <curl/system.h>

#include <array>
#include <cstdint>
#include <exception>
#include <expected>
#include <iostream>
#include <memory>
#include <new>
#include <source_location>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace amj::safe {
namespace {
class CurlErrorCategory final : public std::error_category {
public:
    const char* name() const noexcept override {
        return "curl";
    }
    std::string message(int code) const override {
        return curl_easy_strerror(static_cast<CURLcode>(code));
    }
};

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
const CurlErrorCategory curlErrorCategoryInstance;

class CurlMErrorCategory final : public std::error_category {
public:
    const char* name() const noexcept override {
        return "curlm";
    }
    std::string message(int code) const override {
        return curl_multi_strerror(static_cast<CURLMcode>(code));
    }
};

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
const CurlMErrorCategory curlMErrorCategoryInstance;
} // namespace

const std::error_category& curlErrorCategory() noexcept {
    return curlErrorCategoryInstance;
}

const std::error_category& curlMErrorCategory() noexcept {
    return curlMErrorCategoryInstance;
}

std::expected<Owned<CurlMultiHandle>, std::error_code>
CurlMultiHandle::create(Any userData) noexcept {
    try {
        Owned<CurlMultiHandle> curlMultiHandle(std::make_unique<CurlMultiHandle>());
        curlMultiHandle->userData = std::move(userData);
        curlMultiHandle->nativeHandle = curl_multi_init();
        if (curlMultiHandle->nativeHandle == nullptr) {
            return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
        }
        return curlMultiHandle;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

void CurlMultiHandle::destroy(CurlMultiHandle* curlMultiHandle) noexcept {
    if (curlMultiHandle->nativeHandle != nullptr) {
        const CURLMcode curlMCode = curl_multi_cleanup(curlMultiHandle->nativeHandle);
        if (curlMCode != CURLM_OK) {
            print(std::cerr,
                std::to_array<PrintArg>({std::source_location::current(),
                    ": CurlMultiHandle.close: ",
                    std::error_code(static_cast<int>(curlMCode), curlMErrorCategory()), "\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
    }
    // Owned transfers the wrapper to destroy(); native cleanup is complete above.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    delete curlMultiHandle;
}

std::expected<Owned<CurlEasyHandle>, std::error_code>
CurlEasyHandle::create(Any userData) noexcept {
    try {
        // TODO: if we return an error, how does curlEasyHandle clean itself up? It seems that it
        // requires being wrapped in an Owned<T> just so that its destroy() function will be called.
        // If used by itself, CurlEasyHandle's destructor actually does nothing (default
        // destructor). That's bad. It has a ownedRequestHeaders field but its destructor doesn't do
        // shit. Check with Astra if destroy() should be moved from CurlEasyHandle entirely and all
        // its cleanup done in the destructor, since we don't need to schedule asynchronous deletion
        // like libuv handles.
        Owned<CurlEasyHandle> curlEasyHandle(std::make_unique<CurlEasyHandle>());
        curlEasyHandle->userData = std::move(userData);
        curlEasyHandle->nativeHandle = curl_easy_init();
        if (curlEasyHandle->nativeHandle == nullptr) {
            return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
        }
        const CURLcode curlCode = curl_easy_setopt(curlEasyHandle->nativeHandle, CURLOPT_PRIVATE,
            &curlEasyHandle->userData);
        if (curlCode != CURLE_OK) {
            return std::unexpected(std::error_code(static_cast<int>(curlCode),
                curlErrorCategory()));
        }
        return curlEasyHandle;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

std::error_code CurlEasyHandle::attach(Borrowed<CurlMultiHandle> curlMultiHandle) noexcept {
    if (!curlMultiHandle) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    if (this->curlMultiHandle) {
        if (this->curlMultiHandle.get() == curlMultiHandle.get()) {
            return {};
        }
        return std::make_error_code(std::errc::device_or_resource_busy);
    }
    const CURLMcode curlMCode = curl_multi_add_handle(curlMultiHandle->nativeHandle, nativeHandle);
    if (curlMCode != CURLM_OK) {
        return std::error_code(static_cast<int>(curlMCode), curlMErrorCategory());
    }
    this->curlMultiHandle = std::move(curlMultiHandle);
    return {};
}

std::error_code CurlEasyHandle::detach() noexcept {
    if (!curlMultiHandle) {
        return {};
    }
    const CURLMcode curlMCode =
        curl_multi_remove_handle(curlMultiHandle->nativeHandle, nativeHandle);
    if (curlMCode != CURLM_OK) {
        return std::error_code(static_cast<int>(curlMCode), curlMErrorCategory());
    }
    curlMultiHandle.reset();
    return {};
}

std::error_code CurlEasyHandle::appendRequestHeader(const std::string& header) noexcept {
    if (nativeHandle == nullptr) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    if (curlMultiHandle) {
        return std::make_error_code(std::errc::device_or_resource_busy);
    }
    curl_slist* requestHeaders = curl_slist_append(ownedRequestHeaders, header.c_str());
    if (requestHeaders == nullptr) {
        return std::make_error_code(std::errc::not_enough_memory);
    }
    // Commit native acquisition before any further operation. Even if binding
    // fails, destroy() still owns and frees the entire list after curl cleanup.
    ownedRequestHeaders = requestHeaders;
    const CURLcode curlCode =
        curl_easy_setopt(nativeHandle, CURLOPT_HTTPHEADER, ownedRequestHeaders);
    if (curlCode != CURLE_OK) {
        return std::error_code(static_cast<int>(curlCode), curlErrorCategory());
    }
    return {};
}

std::error_code CurlEasyHandle::setRequestBody(std::vector<uint8_t>&& requestBody) noexcept {
    if (nativeHandle == nullptr || requestBodySet) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    if (curlMultiHandle) {
        return std::make_error_code(std::errc::device_or_resource_busy);
    }
    if (!std::in_range<curl_off_t>(requestBody.size())) {
        return std::make_error_code(std::errc::value_too_large);
    }
    // Own the allocation before publishing its address. Never replace it while
    // curl can retain the old pointer, including after a failed configuration.
    this->requestBody = std::move(requestBody);
    requestBodySet = true;
    const char* bodyBytes = ""; // A null pointer would select curl's read callback.
    if (!this->requestBody.empty()) {
        // CURLOPT_POSTFIELDS borrows character storage; char may alias byte storage.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        bodyBytes = reinterpret_cast<const char*>(this->requestBody.data());
    }
    CURLcode curlCode = curl_easy_setopt(nativeHandle, CURLOPT_POSTFIELDSIZE_LARGE,
        static_cast<curl_off_t>(this->requestBody.size()));
    if (curlCode == CURLE_OK) {
        curlCode = curl_easy_setopt(nativeHandle, CURLOPT_POSTFIELDS, bodyBytes);
    }
    if (curlCode != CURLE_OK) {
        return std::error_code(static_cast<int>(curlCode), curlErrorCategory());
    }
    return {};
}

void CurlEasyHandle::destroy(CurlEasyHandle* curlEasyHandle) noexcept {
    const std::error_code errorCode = curlEasyHandle->detach();
    if (errorCode) {
        print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                             ": CurlEasyHandle.close: ", errorCode, "\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    if (curlEasyHandle->nativeHandle != nullptr) {
        curl_easy_cleanup(curlEasyHandle->nativeHandle);
    }
    // Curl borrows the list and upload buffer. End native access before freeing
    // the list or deleting the wrapper (which destroys its buffer and userData).
    curl_slist_free_all(curlEasyHandle->ownedRequestHeaders);
    // Owned transfers the wrapper to destroy(); native cleanup is complete above.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    delete curlEasyHandle;
}

} // namespace amj::safe
