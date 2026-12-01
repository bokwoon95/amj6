#include "curl.hpp"

#include "safe.hpp"

#include <curl/curl.h>
#include <curl/easy.h>
#include <curl/multi.h>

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
    // Owned transfers the wrapper to destroy(); native cleanup is complete above.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    delete curlEasyHandle;
}

} // namespace amj::safe
