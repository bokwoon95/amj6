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

std::expected<CurlMultiHandle, std::error_code> CurlMultiHandle::create(Any userData) noexcept {
    try {
        CurlMultiHandle curlMultiHandle;
        curlMultiHandle.state = std::make_unique<State>(State{
            .userData = std::move(userData),
        });
        curlMultiHandle.state->ownedCurlMultiHandle = curl_multi_init();
        if (curlMultiHandle.state->ownedCurlMultiHandle == nullptr) {
            curlMultiHandle.state.reset();
            return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
        }
        return curlMultiHandle;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

CurlMultiHandle::~CurlMultiHandle() noexcept {
    const std::error_code errorCode = close();
    if (errorCode) {
        print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                             ": CurlMultiHandle.close: ", errorCode, "\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
}

std::error_code CurlMultiHandle::close(std::source_location sourceLocation) noexcept {
    if (state == nullptr) {
        return {};
    }
    if (!state->borrowers.empty()) {
        print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                             ": closed CurlMultiHandle with outstanding borrowers:\n"}));
        for (const Borrower& borrower : state->borrowers) {
            print(std::cerr, std::to_array<PrintArg>({"- ", borrower.getSourceLocation(), "\n"}));
        }
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    const CURLMcode curlMCode = curl_multi_cleanup(state->ownedCurlMultiHandle);
    if (curlMCode != CURLM_OK) {
        return std::error_code(static_cast<int>(curlMCode), curlMErrorCategory());
    }
    state->ownedCurlMultiHandle = nullptr;
    state.reset();
    return {};
}

CURLM* CurlMultiHandle::get(std::source_location sourceLocation) const noexcept {
    if (state == nullptr) {
        print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                             ": CurlMultiHandle is empty or moved-from\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    return state->ownedCurlMultiHandle;
}

Borrowed<CurlMultiHandle> CurlMultiHandle::borrow(std::source_location sourceLocation) noexcept {
    CURLM* curlMultiHandle = get(sourceLocation);
    return Borrowed<CurlMultiHandle>(sourceLocation, state->borrowers, curlMultiHandle);
}

void* CurlMultiHandle::getUserDataPointer() const noexcept {
    if (state == nullptr) {
        print(std::cerr,
            std::to_array<PrintArg>({std::source_location::current(),
                ": CurlMultiHandle.getUserDataPointer: handle is empty or moved-from\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    return &state->userData;
}

std::expected<CurlEasyHandle, std::error_code> CurlEasyHandle::create(Any userData) noexcept {
    try {
        CurlEasyHandle curlEasyHandle;
        curlEasyHandle.state = std::make_unique<State>(State{
            .userData = std::move(userData),
        });
        curlEasyHandle.state->ownedCurlEasyHandle = curl_easy_init();
        if (curlEasyHandle.state->ownedCurlEasyHandle == nullptr) {
            curlEasyHandle.state.reset();
            return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
        }
        const CURLcode curlCode = curl_easy_setopt(curlEasyHandle.get(), CURLOPT_PRIVATE,
            curlEasyHandle.getUserDataPointer());
        if (curlCode != CURLE_OK) {
            return std::unexpected(std::error_code(static_cast<int>(curlCode),
                curlErrorCategory()));
        }
        return curlEasyHandle;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

CurlEasyHandle::~CurlEasyHandle() noexcept {
    const std::error_code errorCode = close();
    if (errorCode) {
        print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                             ": CurlEasyHandle.close: ", errorCode, "\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
}

std::error_code CurlEasyHandle::attach(Borrowed<CurlMultiHandle> curlMultiHandle) noexcept {
    CURL* curlEasyHandle = get();
    if (!curlMultiHandle) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    if (state->curlMultiHandle) {
        if (state->curlMultiHandle.get() == curlMultiHandle.get()) {
            return {};
        }
        return std::make_error_code(std::errc::device_or_resource_busy);
    }
    const CURLMcode curlMCode = curl_multi_add_handle(curlMultiHandle.get(), curlEasyHandle);
    if (curlMCode != CURLM_OK) {
        return std::error_code(static_cast<int>(curlMCode), curlMErrorCategory());
    }
    state->curlMultiHandle = std::move(curlMultiHandle);
    return {};
}

std::error_code CurlEasyHandle::detach() noexcept {
    if (state == nullptr || !state->curlMultiHandle) {
        return {};
    }
    const CURLMcode curlMCode =
        curl_multi_remove_handle(state->curlMultiHandle.get(), state->ownedCurlEasyHandle);
    if (curlMCode != CURLM_OK) {
        return std::error_code(static_cast<int>(curlMCode), curlMErrorCategory());
    }
    state->curlMultiHandle.reset();
    return {};
}

std::error_code CurlEasyHandle::close(std::source_location sourceLocation) noexcept {
    if (state == nullptr) {
        return {};
    }
    if (!state->borrowers.empty()) {
        print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                             ": closed CurlEasyHandle with outstanding borrowers:\n"}));
        for (const Borrower& borrower : state->borrowers) {
            print(std::cerr, std::to_array<PrintArg>({"- ", borrower.getSourceLocation(), "\n"}));
        }
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    const std::error_code errorCode = detach();
    if (errorCode) {
        return errorCode;
    }
    curl_easy_cleanup(state->ownedCurlEasyHandle);
    state->ownedCurlEasyHandle = nullptr;
    state.reset();
    return {};
}

CURL* CurlEasyHandle::get(std::source_location sourceLocation) const noexcept {
    if (state == nullptr) {
        print(std::cerr,
            std::to_array<PrintArg>({sourceLocation, ": CurlEasyHandle is empty or moved-from\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    return state->ownedCurlEasyHandle;
}

Borrowed<CurlEasyHandle> CurlEasyHandle::borrow(std::source_location sourceLocation) noexcept {
    CURL* curlEasyHandle = get(sourceLocation);
    return Borrowed<CurlEasyHandle>(sourceLocation, state->borrowers, curlEasyHandle);
}

void* CurlEasyHandle::getUserDataPointer() const noexcept {
    if (state == nullptr) {
        print(std::cerr,
            std::to_array<PrintArg>({std::source_location::current(),
                ": CurlEasyHandle.getUserDataPointer: handle is empty or moved-from\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    return &state->userData;
}

} // namespace amj::safe
