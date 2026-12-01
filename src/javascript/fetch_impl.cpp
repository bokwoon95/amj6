#include "fetch_impl.hpp"

#include "errors/errors.hpp"
#include "integers/integers.hpp"
#include "javascript.hpp"
#include "safe/curl.hpp"
#include "safe/quickjs.hpp"
#include "safe/safe.hpp"
#include "safe/uv.hpp"

#include <ada.h> // IWYU pragma: keep
#include <ada/implementation.h>
#include <ada/url_aggregator.h>
#include <curl/curl.h>
#include <curl/easy.h>
#include <curl/header.h>
#include <curl/multi.h>
#include <curl/system.h>
#include <quickjs.h>
#include <uv.h>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace amj::javascript {
namespace errors = amj::errors;
namespace integers = amj::integers;
namespace safe = amj::safe;
namespace this_thread = std::this_thread;

namespace {

constexpr std::size_t bodyBufferLimit = 256U << 10U /* 256 KiB */;

// Class registration spans runtimes and threads; this mutex protects the mutable registries.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::mutex classIDMutex = {};

// Entries are added on registration and removed on runtime finalization, under the mutex.
// Startup allocation failure may terminate.
// NOLINTNEXTLINE(bugprone-throwing-static-initialization, cppcoreguidelines-avoid-non-const-global-variables)
std::map<const JSRuntime*, JSClassID> fetchClientClassIDMap = {};

// Entries are added on registration and removed on runtime finalization, under the mutex.
// Startup allocation failure may terminate.
// NOLINTNEXTLINE(bugprone-throwing-static-initialization, cppcoreguidelines-avoid-non-const-global-variables)
std::map<const JSRuntime*, JSClassID> fetchResponseClassIDMap = {};

} // namespace

std::optional<FetchRequest> FetchRequest::create(
    safe::Borrowed<safe::QuickJSContext> quickJSContext, JSValueConst jsValueConst
) {
    const std::string_view httpTokenChars =
        "!#$%&'*+-.0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ^_`abcdefghijklmnopqrstuvwxyz|~";
    if (!JS_IsObject(jsValueConst)) {
        JS_ThrowTypeError(quickJSContext->nativeHandle, "arg0: not an object");
        return std::nullopt;
    }
    FetchRequest fetchRequest;

    // Get method string.
    const safe::QuickJSValue methodJSValue(quickJSContext.borrow(),
        JS_GetPropertyStr(quickJSContext->nativeHandle, jsValueConst, "method"));
    if (JS_IsException(methodJSValue.get())) {
        return std::nullopt;
    }
    if (JS_IsUndefined(methodJSValue.get())) {
        fetchRequest.method = "GET";
    } else {
        const std::optional<std::string> method =
            jsToString(quickJSContext.borrow(), methodJSValue.get());
        if (!method.has_value()) {
            return std::nullopt;
        }
        if (method.value().empty() ||
            method.value().find_first_not_of(httpTokenChars) != std::string::npos) {
            JS_ThrowTypeError(quickJSContext->nativeHandle, "method is invalid");
            return std::nullopt;
        }
        if (equalFoldASCII(method.value(), "CONNECT") || equalFoldASCII(method.value(), "TRACE") ||
            equalFoldASCII(method.value(), "TRACK")) {
            JS_ThrowTypeError(quickJSContext->nativeHandle, "method is invalid");
            return std::nullopt;
        }
        fetchRequest.method = method.value();
    }

    // Get url string.
    const std::optional<std::string> url = jsToString(quickJSContext.borrow(),
        safe::QuickJSValue(quickJSContext.borrow(),
            JS_GetPropertyStr(quickJSContext->nativeHandle, jsValueConst, "url"))
            .get());
    if (!url.has_value()) {
        return std::nullopt;
    }
    if (url.value().empty() || url.value().size() > (2U << 20U /* 2 MiB */) ||
        url.value().find('\0') != std::string::npos) {
        JS_ThrowTypeError(quickJSContext->nativeHandle, "url is invalid");
        return std::nullopt;
    }
    ada::result<ada::url_aggregator> adaURL = ada::parse<ada::url_aggregator>(url.value());
    if (!adaURL.has_value()) {
        JS_ThrowTypeError(quickJSContext->nativeHandle, "url is invalid");
        return std::nullopt;
    }
    if (adaURL.value().get_protocol() != "http:" && adaURL.value().get_protocol() != "https:") {
        JS_ThrowTypeError(quickJSContext->nativeHandle, "url protocol not supported");
        return std::nullopt;
    }
    if (!adaURL.value().get_username().empty() || !adaURL.value().get_password().empty()) {
        JS_ThrowTypeError(quickJSContext->nativeHandle, "url credentials not supported");
        return std::nullopt;
    }
    fetchRequest.url = url.value();

    // Get headers array.
    const safe::QuickJSValue headersJSValue(quickJSContext.borrow(),
        JS_GetPropertyStr(quickJSContext->nativeHandle, jsValueConst, "headers"));
    if (JS_IsException(headersJSValue.get())) {
        return std::nullopt;
    }
    uint32_t connectionHeaderIndex = static_cast<uint32_t>(-1);
    uint32_t contentLengthHeaderIndex = static_cast<uint32_t>(-1);
    std::size_t contentLength = 0;
    if (!JS_IsUndefined(headersJSValue.get())) {
        if (!JS_IsArray(headersJSValue.get())) {
            JS_ThrowTypeError(quickJSContext->nativeHandle, "headers not an array");
            return std::nullopt;
        }
        const std::optional<uint32_t> headersLength = jsToUint32(quickJSContext.borrow(),
            safe::QuickJSValue(quickJSContext.borrow(),
                JS_GetPropertyStr(quickJSContext->nativeHandle, headersJSValue.get(), "length"))
                .get());
        if (!headersLength.has_value()) {
            return std::nullopt;
        }
        for (uint32_t index = 0; index < headersLength.value(); index++) {
            const safe::QuickJSValue headerJSValue(quickJSContext.borrow(),
                JS_GetPropertyUint32(quickJSContext->nativeHandle, headersJSValue.get(), index));
            if (JS_IsException(headerJSValue.get())) {
                return std::nullopt;
            }
            if (!JS_IsArray(headerJSValue.get())) {
                JS_ThrowTypeError(quickJSContext->nativeHandle, "headers[%lu] not an array",
                    static_cast<unsigned long>(index));
                return std::nullopt;
            }
            // Make sure header array has at least two elements.
            const std::optional<uint32_t> headerLength = jsToUint32(quickJSContext.borrow(),
                safe::QuickJSValue(quickJSContext.borrow(),
                    JS_GetPropertyStr(quickJSContext->nativeHandle, headerJSValue.get(), "length"))
                    .get());
            if (!headerLength.has_value()) {
                return std::nullopt;
            }
            if (headerLength.value() < 2) {
                JS_ThrowTypeError(quickJSContext->nativeHandle,
                    "headers[%lu] length must be at least 2 (is %lu)",
                    static_cast<unsigned long>(index),
                    static_cast<unsigned long>(headerLength.value()));
                return std::nullopt;
            }
            // Get header name.
            const std::optional<std::string> headerName = jsToString(quickJSContext.borrow(),
                safe::QuickJSValue(quickJSContext.borrow(),
                    JS_GetPropertyUint32(quickJSContext->nativeHandle, headerJSValue.get(), 0))
                    .get());
            if (!headerName.has_value()) {
                return std::nullopt;
            }
            if (headerName.value().empty() ||
                headerName.value().find_first_not_of(httpTokenChars) != std::string::npos) {
                JS_ThrowTypeError(quickJSContext->nativeHandle, "headers[%lu]: invalid header name",
                    static_cast<unsigned long>(index));
                return std::nullopt;
            }
            if (equalFoldASCII(headerName.value(), "Transfer-Encoding") ||
                equalFoldASCII(headerName.value(), "Keep-Alive") ||
                equalFoldASCII(headerName.value(), "Upgrade") ||
                equalFoldASCII(headerName.value(), "Expect")) {
                JS_ThrowTypeError(quickJSContext->nativeHandle,
                    "headers[%lu]: forbidden header name: %s", static_cast<unsigned long>(index),
                    headerName.value().c_str());
                return std::nullopt;
            }
            // Get header value.
            const std::optional<std::string> headerValue = jsToString(quickJSContext.borrow(),
                safe::QuickJSValue(quickJSContext.borrow(),
                    JS_GetPropertyUint32(quickJSContext->nativeHandle, headerJSValue.get(), 1))
                    .get());
            if (!headerValue.has_value()) {
                return std::nullopt;
            }
            for (const char character : headerValue.value()) {
                const unsigned char c = static_cast<unsigned char>(character);
                // Permit visible ASCII characters.
                if (c == ' ' || c == '\t' || (c >= 0x21 && c <= 0x7E)) {
                    continue;
                }
                // Permit non-ASCII bytes.
                if (c >= 0x80 && c <= 0xFF) {
                    continue;
                }
                JS_ThrowTypeError(quickJSContext->nativeHandle,
                    "headers[%lu]: invalid header value", static_cast<unsigned long>(index));
                return std::nullopt;
            }
            // Trim header value.
            std::string_view trimmedHeaderValue;
            const std::size_t i = headerValue.value().find_first_not_of(" \t");
            if (i != std::string::npos) {
                const std::size_t j = headerValue.value().find_last_not_of(" \t");
                trimmedHeaderValue = std::string_view(headerValue.value()).substr(i, j - i + 1);
            }
            // Validate Connection header.
            if (equalFoldASCII(headerName.value(), "Connection")) {
                if (connectionHeaderIndex != static_cast<uint32_t>(-1)) {
                    JS_ThrowTypeError(quickJSContext->nativeHandle,
                        "headers[%lu]: Connection header specified more than once (previously at "
                        "headers[%lu])",
                        static_cast<unsigned long>(index),
                        static_cast<unsigned long>(connectionHeaderIndex));
                    return std::nullopt;
                }
                if (!equalFoldASCII(trimmedHeaderValue, "close") &&
                    !equalFoldASCII(trimmedHeaderValue, "keep-alive")) {
                    JS_ThrowTypeError(quickJSContext->nativeHandle,
                        "headers[%lu]: Connection must be close or keep-alive",
                        static_cast<unsigned long>(index));
                    return std::nullopt;
                }
                connectionHeaderIndex = index;
            }
            // Validate Content-Length header.
            if (equalFoldASCII(headerName.value(), "Content-Length")) {
                if (contentLengthHeaderIndex != static_cast<uint32_t>(-1)) {
                    JS_ThrowTypeError(quickJSContext->nativeHandle,
                        "headers[%lu]: Content-Length header specified more than once (previously "
                        "at headers[%lu])",
                        static_cast<unsigned long>(index),
                        static_cast<unsigned long>(contentLengthHeaderIndex));
                    return std::nullopt;
                }
                if (trimmedHeaderValue.empty() ||
                    trimmedHeaderValue.find_first_not_of("0123456789") != std::string_view::npos) {
                    JS_ThrowTypeError(quickJSContext->nativeHandle,
                        "headers[%lu]: Content-Length header value must be a nonnegative decimal "
                        "integer",
                        static_cast<unsigned long>(index));
                    return std::nullopt;
                }
                std::size_t num = 0;
                const std::from_chars_result fromCharsResult =
                    std::from_chars(trimmedHeaderValue.data(),
                        trimmedHeaderValue.data() + trimmedHeaderValue.size(), num);
                if (fromCharsResult.ec != std::errc() ||
                    fromCharsResult.ptr != trimmedHeaderValue.data() + trimmedHeaderValue.size()) {
                    JS_ThrowTypeError(quickJSContext->nativeHandle,
                        "Content-Length is out of range");
                    return std::nullopt;
                }
                contentLengthHeaderIndex = index;
                contentLength = num;
            }
            fetchRequest.headers.push_back({headerName.value(), headerValue.value()});
        }
    }

    // Get body string or byte array.
    const safe::QuickJSValue bodyJSValue(quickJSContext.borrow(),
        JS_GetPropertyStr(quickJSContext->nativeHandle, jsValueConst, "body"));
    if (JS_IsException(bodyJSValue.get())) {
        return std::nullopt;
    }
    if (!JS_IsUndefined(bodyJSValue.get())) {
        if (equalFoldASCII(fetchRequest.method, "GET") ||
            equalFoldASCII(fetchRequest.method, "HEAD")) {
            JS_ThrowTypeError(quickJSContext->nativeHandle,
                "body is not allowed for GET/HEAD requests");
            return std::nullopt;
        }
        if (JS_IsString(bodyJSValue.get())) {
            const std::optional<std::string> body =
                jsToString(quickJSContext.borrow(), bodyJSValue.get());
            if (!body.has_value()) {
                return std::nullopt;
            }
            if (body.value().size() > (32U << 20U /* 32 MiB */)) {
                JS_ThrowRangeError(quickJSContext->nativeHandle, "body exceeds 32 MiB");
                return std::nullopt;
            }
            fetchRequest.body.assign(body.value().begin(), body.value().end());
        } else if (JS_GetTypedArrayType(bodyJSValue.get()) == JS_TYPED_ARRAY_UINT8) {
            std::size_t offset = 0;
            std::size_t length = 0;
            const safe::QuickJSValue arrayBufferJSValue(quickJSContext.borrow(),
                JS_GetTypedArrayBuffer(quickJSContext->nativeHandle, bodyJSValue.get(), &offset,
                    &length, nullptr));
            if (JS_IsException(arrayBufferJSValue.get())) {
                return std::nullopt;
            }
            if (!JS_IsArrayBuffer(arrayBufferJSValue.get())) {
                JS_ThrowTypeError(quickJSContext->nativeHandle,
                    "body cannot be backed by a SharedArrayBuffer (only ArrayBuffer is allowed)");
                return std::nullopt;
            }
            std::size_t size = 0;
            const uint8_t* arrayBuffer =
                JS_GetArrayBuffer(quickJSContext->nativeHandle, &size, arrayBufferJSValue.get());
            if (arrayBuffer == nullptr) {
                if (JS_HasException(quickJSContext->nativeHandle)) {
                    return std::nullopt;
                }
            }
            if (integers::addOverflows(offset, length) || offset + length > size) {
                JS_ThrowInternalError(quickJSContext->nativeHandle,
                    "body: QuickJS bounds violations");
                return std::nullopt;
            }
            if (length > 0) {
                if (length > (32U << 20U /* 32 MiB */)) {
                    JS_ThrowRangeError(quickJSContext->nativeHandle,
                        "Invalid request body bounds or upload exceeds 32 MiB");
                    return std::nullopt;
                }
                if (arrayBuffer == nullptr) {
                    JS_ThrowInternalError(quickJSContext->nativeHandle,
                        "body is missing underlying ArrayBuffer");
                    return std::nullopt;
                }
                fetchRequest.body.assign(arrayBuffer + offset, arrayBuffer + offset + length);
            }
        } else {
            JS_ThrowTypeError(quickJSContext->nativeHandle,
                "body property must be a string or Uint8Array");
            return std::nullopt;
        }
    }

    if (contentLengthHeaderIndex != static_cast<uint32_t>(-1)) {
        if (contentLength != fetchRequest.body.size()) {
            JS_ThrowTypeError(quickJSContext->nativeHandle,
                "Content-Length does not match the request body byte length");
            return std::nullopt;
        }
    }
    return fetchRequest;
}

FetchState::~FetchState() {
    shutdown();
}

void FetchState::shutdown() noexcept {
    curlEasyHandle.reset();
    curl_slist_free_all(ownedCurlRequestHeaders);
    ownedCurlRequestHeaders = nullptr;
    responseReadyPromise = {};
    responseReadPromise = std::nullopt;
}

// Passed as CURLOPT_HEADERFUNCTION to read the response headers.
// NOLINTNEXTLINE(misc-const-correctness): curl_write_callback requires char*.
std::size_t FetchState::curlHeaderFunction(char* buffer, std::size_t size, std::size_t nitems,
    void* userdata) noexcept {
    try {
        if (userdata == nullptr) {
            std::terminate();
        }
        std::optional<safe::Borrowed<FetchState>> stateResult =
            static_cast<safe::Any*>(userdata)->cast<safe::Weak<FetchState>>().lock();
        if (!stateResult.has_value()) {
            return CURL_WRITEFUNC_ERROR;
        }
        const safe::Borrowed<FetchState> fetchState = std::move(stateResult.value());
        if (!fetchState->curlEasyHandle) {
            std::terminate();
        }
        if (integers::multiplyOverflows(size, nitems)) {
            return CURL_WRITEFUNC_ERROR;
        }
        const std::size_t realsize = size * nitems;
        const std::string_view line(buffer, realsize);

        // If responseHeadersComplete, we are handling response trailers.
        if (fetchState->responseHeadersComplete) {
            if (integers::addOverflows(fetchState->responseTrailersSize, realsize)) {
                return CURL_WRITEFUNC_ERROR;
            }
            if (fetchState->responseTrailersSize + realsize > (4U << 10U /* 4 KiB */)) {
                fetchState->error = errors::message("Response trailers exceed 4 KiB");
                return CURL_WRITEFUNC_ERROR;
            }
            fetchState->responseTrailersSize += realsize;
            return realsize;
        }

        // Every fresh response following a redirect gets a new responseHeadersSize
        // budget.
        if (line.starts_with("HTTP/") && fetchState->responseRedirecting) {
            fetchState->responseHeadersSize = 0;
        }
        if (integers::addOverflows(fetchState->responseHeadersSize, realsize)) {
            return CURL_WRITEFUNC_ERROR;
        }
        if (fetchState->responseHeadersSize + realsize > (10U << 20U /* 10 MiB */)) {
            fetchState->error = errors::message("Response headers exceed 10 MiB");
            return CURL_WRITEFUNC_ERROR;
        }
        fetchState->responseHeadersSize += realsize;

        // If it's a fresh response, reset the responseHeaders and the
        // responseRedirecting flag.
        if (line.starts_with("HTTP/")) {
            fetchState->responseHeaders.clear();
            fetchState->responseRedirecting = false;
            return realsize;
        }

        // Response headers have not yet completed.
        if (line != "\r\n" && line != "\n") {
            return realsize;
        }

        // If we reach here, response headers have completed. Get the responseCode.
        long responseCode = 0;
        CURLcode curlCode = curl_easy_getinfo(fetchState->curlEasyHandle->nativeHandle,
            CURLINFO_RESPONSE_CODE, &responseCode);
        if (curlCode != CURLE_OK) {
            fetchState->error = errors::message(curl_easy_strerror(curlCode));
            return CURL_WRITEFUNC_ERROR;
        }

        // If it's informational 1XX, ignore the responseCode.
        if (responseCode >= 100 && responseCode < 200) {
            if (responseCode == 101) {
                fetchState->error = errors::message("HTTP protocol upgrades are not supported");
                return CURL_WRITEFUNC_ERROR;
            }
            return realsize;
        }

        // If it's a redirect 3XX and the Location header is present, ignore the
        // responseCode and set the responseRedirecting flag.
        if (responseCode == 301 || responseCode == 302 || responseCode == 303 ||
            responseCode == 307 || responseCode == 308) {
            curl_header* curlHeader = nullptr;
            const CURLHcode curlHCode = curl_easy_header(fetchState->curlEasyHandle->nativeHandle,
                "location", 0, CURLH_HEADER, -1, &curlHeader);
            if (curlHCode != CURLHE_OK) {
                if (curlHCode != CURLHE_MISSING && curlHCode != CURLHE_NOHEADERS) {
                    fetchState->error =
                        errors::message("Could not obtain response redirect header");
                    return CURL_WRITEFUNC_ERROR;
                }
            }
            if (curlHeader != nullptr && curlHeader->value[0] != '\0') {
                fetchState->responseRedirecting = true;
                return realsize;
            }
        }

        fetchState->responseCode = responseCode;

        // Get the effectiveURL.
        // CURLINFO_EFFECTIVE_URL requires char**.
        // NOLINTNEXTLINE(misc-const-correctness)
        char* effectiveURL = nullptr;
        curlCode = curl_easy_getinfo(fetchState->curlEasyHandle->nativeHandle,
            CURLINFO_EFFECTIVE_URL, &effectiveURL);
        if (curlCode != CURLE_OK) {
            fetchState->error = errors::message("Could not obtain response URL");
            return CURL_WRITEFUNC_ERROR;
        }
        if (effectiveURL != nullptr) {
            fetchState->effectiveURL = effectiveURL;
        }

        // Get the responseHeaders.
        curl_header* curlHeader = nullptr;
        while (true) {
            curlHeader = curl_easy_nextheader(fetchState->curlEasyHandle->nativeHandle,
                CURLH_HEADER, -1, curlHeader);
            if (curlHeader == nullptr) {
                break;
            }
            std::string name(curlHeader->name);
            const std::string value(curlHeader->value);
            for (char& ch : name) {
                if (ch >= 'A' && ch <= 'Z') {
                    ch = static_cast<char>(ch - 'A' + 'a');
                }
            }
            fetchState->responseHeaders.push_back({name, value});
        }
        fetchState->responseHeadersComplete = true;
        return realsize;
    } catch (...) {
        return static_cast<std::size_t>(CURL_WRITEFUNC_ERROR);
    }
}

// Passed as CURLOPT_WRITEFUNCTION to read the response body.
std::size_t FetchState::curlWriteFunction(char* ptr, std::size_t size, std::size_t nmemb,
    void* userdata) noexcept {
    try {
        if (userdata == nullptr) {
            std::terminate();
        }
        std::optional<safe::Borrowed<FetchState>> stateResult =
            static_cast<const safe::Any*>(userdata)->cast<safe::Weak<FetchState>>().lock();
        if (!stateResult.has_value()) {
            return CURL_WRITEFUNC_ERROR;
        }
        const safe::Borrowed<FetchState> fetchState = std::move(stateResult.value());
        if (integers::multiplyOverflows(size, nmemb)) {
            return CURL_WRITEFUNC_ERROR;
        }
        const std::size_t realsize = size * nmemb;

        // Body is empty.
        if (realsize == 0) {
            return 0;
        }

        // Ignore the body if we are redirecting.
        if (fetchState->responseRedirecting) {
            return realsize;
        }

        // If the responseBufferSize exceeds the bodyBufferLimit, pause curl
        // transfers.
        if (integers::addOverflows(fetchState->responseBufferSize, realsize)) {
            return CURL_WRITEFUNC_ERROR;
        }
        if (fetchState->responseBufferSize + realsize > bodyBufferLimit) {
            fetchState->responseCurlTransferStatus = CurlTransferStatus::Paused;
            return CURL_WRITEFUNC_PAUSE;
        }

        // Else append the bytes to the responseBuffer.
        fetchState->responseBuffer.push_back(std::vector<uint8_t>(ptr, ptr + realsize));
        fetchState->responseBufferSize += realsize;
        return realsize;
    } catch (...) {
        return static_cast<std::size_t>(CURL_WRITEFUNC_ERROR);
    }
}

std::expected<safe::Owned<FetchClient>, errors::Error>
FetchClient::create(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    safe::Borrowed<safe::UvLoop> uvLoop, safe::Borrowed<errors::Error> pendingError,
    std::function<void(safe::Borrowed<safe::QuickJSContext>)> jsExecutePendingJobs) {
    if (!quickJSContext || !uvLoop || !pendingError || !jsExecutePendingJobs) {
        return std::unexpected(errors::message(
            "FetchClient requires context, loop, error storage, and completion hook"
        ));
    }
    safe::Owned<FetchClient> fetchClient(std::unique_ptr<FetchClient>(
        new FetchClient(std::move(quickJSContext), std::move(uvLoop), std::move(pendingError))
    ));
    fetchClient->jsExecutePendingJobs = std::move(jsExecutePendingJobs);
    std::expected<safe::Owned<safe::UvAsyncHandle>, std::error_code> asyncResult =
        safe::UvAsyncHandle::create(fetchClient->uvLoop.borrow(), FetchClient::uvAsyncCallback, {});
    if (!asyncResult.has_value()) {
        return std::unexpected(errors::Error{.errorCode = asyncResult.error()});
    }
    fetchClient->uvAsyncHandle = std::move(asyncResult.value());
    fetchClient->uvAsyncHandle->userData = safe::Any(fetchClient.weak());
    // libuv requires converting concrete handles to its common handle type.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    uv_unref(reinterpret_cast<uv_handle_t*>(&fetchClient->uvAsyncHandle->nativeHandle));
    std::expected<safe::Owned<safe::UvTimerHandle>, std::error_code> timerResult =
        safe::UvTimerHandle::create(fetchClient->uvLoop.borrow(), {});
    if (!timerResult.has_value()) {
        return std::unexpected(errors::Error{.errorCode = timerResult.error()});
    }
    fetchClient->uvTimerHandle = std::move(timerResult.value());
    fetchClient->uvTimerHandle->userData = safe::Any(fetchClient.weak());
    std::expected<safe::Owned<safe::CurlMultiHandle>, std::error_code> multiResult =
        safe::CurlMultiHandle::create({});
    if (!multiResult.has_value()) {
        return std::unexpected(errors::Error{.errorCode = multiResult.error()});
    }
    fetchClient->curlMultiHandle = std::move(multiResult.value());
    fetchClient->curlMultiHandle->userData = safe::Any(fetchClient.weak());
    CURLM* nativeMulti = fetchClient->curlMultiHandle->nativeHandle;
    CURLMcode curlMCode = curl_multi_setopt(nativeMulti, CURLMOPT_SOCKETDATA,
        &fetchClient->curlMultiHandle->userData);
    if (curlMCode == CURLM_OK) {
        curlMCode = curl_multi_setopt(nativeMulti, CURLMOPT_TIMERDATA,
            &fetchClient->curlMultiHandle->userData);
    }
    // No transfers have been attached; installing callbacks does not run them.
    if (curlMCode == CURLM_OK) {
        curlMCode = curl_multi_setopt(nativeMulti, CURLMOPT_SOCKETFUNCTION,
            FetchClient::curlMSocketFunction);
    }
    if (curlMCode == CURLM_OK) {
        curlMCode =
            curl_multi_setopt(nativeMulti, CURLMOPT_TIMERFUNCTION, FetchClient::curlMTimerFunction);
    }
    if (curlMCode != CURLM_OK) {
        return std::unexpected(errors::code(curlMCode, safe::curlMErrorCategory()));
    }
    return fetchClient;
}

FetchClient::~FetchClient() {
    shutdown();
}

void FetchClient::shutdown() noexcept {
    if (this_thread::get_id() != ownerThreadID) {
        std::terminate();
    }
    if (closed) {
        return;
    }
    closed = true;
    for (std::pair<const uint64_t, safe::Owned<FetchState>>& entry : fetchStateMap) {
        entry.second->shutdown();
    }
    fetchStateMap.clear();
    curlMultiHandle.reset();
    // Multi cleanup can invoke socket callbacks; release their dependencies last.
    // UV reset stops callbacks and releases weak client payloads immediately;
    // only native storage and its weak loop reference await the close callback.
    uvPollHandleMap.clear();
    uvTimerHandle.reset();
    uvAsyncHandle.reset();
    quickJSContext.reset();
    uvLoop.reset();
}

bool FetchClient::triggerPromiseSettlement() {
    if (pendingError->hasValue()) {
        return false;
    }
    if (closed) {
        return false;
    }
    if (!uvAsyncHandle) {
        std::terminate();
    }
    // libuv requires converting concrete handles to its common handle type.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    uv_ref(reinterpret_cast<uv_handle_t*>(&uvAsyncHandle->nativeHandle));
    const int status = uv_async_send(&uvAsyncHandle->nativeHandle);
    if (status != 0) {
        // libuv requires converting concrete handles to its common handle type.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        uv_unref(reinterpret_cast<uv_handle_t*>(&uvAsyncHandle->nativeHandle));
        if (!pendingError->hasValue()) {
            *pendingError = errors::code(status, safe::uvErrorCategory());
        }
        return false;
    }
    return true;
}

JSValue FetchClient::send(JSContext* jsContext, JSValueConst thisValue, int argc,
    JSValueConst* argv) {
    const safe::Borrowed<safe::QuickJSContext> quickJSContext =
        safe::QuickJSContext::borrow(jsContext);
    safe::Borrowed<FetchClient> fetchClient;
    uint64_t fetchStateID = 0;
    try {
        JSClassID fetchClientClassID = 0;
        {
            const JSRuntime* jsRuntime = JS_GetRuntime(jsContext);
            const std::lock_guard<std::mutex> lock(classIDMutex);
            if (!fetchClientClassIDMap.contains(jsRuntime)) {
                return JS_ThrowInternalError(jsContext, "FetchClient class is not registered");
            }
            fetchClientClassID = fetchClientClassIDMap.at(jsRuntime);
        }
        const void* opaque = JS_GetOpaque2(jsContext, thisValue, fetchClientClassID);
        if (opaque == nullptr) {
            return JS_EXCEPTION;
        }
        std::optional<safe::Borrowed<FetchClient>> clientResult =
            static_cast<const safe::Any*>(opaque)->cast<safe::Weak<FetchClient>>().lock();
        if (!clientResult.has_value()) {
            return JS_ThrowInternalError(jsContext, "FetchClient owner has expired");
        }
        fetchClient = std::move(clientResult.value());
        if (this_thread::get_id() != fetchClient->ownerThreadID) {
            std::terminate();
        }
        if (fetchClient->closed || fetchClient->pendingError->hasValue() ||
            jsContext != fetchClient->quickJSContext->nativeHandle) {
            return JS_ThrowInternalError(jsContext,
                "FetchClient.send: wrong context, closed, or native failure");
        }
        JSClassID fetchResponseClassID = 0;
        {
            const JSRuntime* jsRuntime = JS_GetRuntime(jsContext);
            const std::lock_guard<std::mutex> lock(classIDMutex);
            if (!fetchResponseClassIDMap.contains(jsRuntime)) {
                return JS_ThrowInternalError(jsContext, "FetchResponse class is not registered");
            }
            fetchResponseClassID = fetchResponseClassIDMap.at(jsRuntime);
        }
        if (argc < 1) {
            return JS_ThrowTypeError(jsContext,
                "FetchClient.send: requires at least 1 argument (%d provided)", argc);
        }
        std::optional<FetchRequest> fetchRequest =
            FetchRequest::create(quickJSContext.borrow(), argv[0]);
        if (!fetchRequest.has_value()) {
            return JS_EXCEPTION;
        }
        if (fetchClient->fetchStateMap.size() >= 64) {
            return JS_ThrowRangeError(jsContext, "Too many open FetchResponses");
        }
        if (fetchClient->fetchStateIDCounter == std::numeric_limits<uint64_t>::max()) {
            return JS_ThrowRangeError(jsContext, "Fetch IDs exhausted");
        }
        fetchClient->fetchStateIDCounter++;
        fetchStateID = fetchClient->fetchStateIDCounter;
        fetchClient->fetchStateMap.try_emplace(fetchStateID,
            safe::Owned<FetchState>(std::make_unique<FetchState>()));
        const safe::Owned<FetchState>& fetchState = fetchClient->fetchStateMap.at(fetchStateID);
        fetchState->fetchStateID = fetchStateID;
        fetchState->request = fetchRequest.value();
        safe::Any userData(fetchState.weak());
        std::expected<safe::Owned<safe::CurlEasyHandle>, std::error_code> easyResult =
            safe::CurlEasyHandle::create(std::move(userData));
        if (!easyResult.has_value()) {
            throw std::runtime_error(easyResult.error().message());
        }
        fetchState->curlEasyHandle = std::move(easyResult.value());
        CURL* curlEasyHandle = fetchState->curlEasyHandle->nativeHandle;
        bool hasContentType = false;
        for (const std::pair<std::string, std::string>& header : fetchState->request.headers) {
            std::string lowerName = header.first;
            for (char& character : lowerName) {
                if (character >= 'A' && character <= 'Z') {
                    character = static_cast<char>(character - 'A' + 'a');
                }
            }
            if (lowerName == "content-type") {
                hasContentType = true;
            }
            std::string line = header.first + ": " + header.second;
            if (header.second.empty()) {
                line = header.first + ";"; // Curl's syntax for an explicitly empty header.
            }
            curl_slist* curlHeaders =
                curl_slist_append(fetchState->ownedCurlRequestHeaders, line.c_str());
            if (curlHeaders == nullptr) {
                throw std::bad_alloc();
            }
            fetchState->ownedCurlRequestHeaders = curlHeaders;
        }
        if (!hasContentType) {
            // POSTFIELDS otherwise invents application/x-www-form-urlencoded.
            // The JS facade supplies a content type for strings, but not bytes.
            curl_slist* curlHeaders =
                curl_slist_append(fetchState->ownedCurlRequestHeaders, "Content-Type:");
            if (curlHeaders == nullptr) {
                throw std::bad_alloc();
            }
            fetchState->ownedCurlRequestHeaders = curlHeaders;
        }
        CURLcode curlCode =
            curl_easy_setopt(curlEasyHandle, CURLOPT_URL, fetchState->request.url.c_str());
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_PROTOCOLS_STR, "http,https");
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L);
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_FOLLOWLOCATION, CURLFOLLOW_OBEYCODE);
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_MAXREDIRS, 20L);
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_NOSIGNAL, 1L);
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_SSL_VERIFYPEER, 1L);
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_SSL_VERIFYHOST, 2L);
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_ACCEPT_ENCODING, "");
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_HTTPHEADER,
            fetchState->ownedCurlRequestHeaders);
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_HEADERDATA,
            &fetchState->curlEasyHandle->userData);
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_HEADERFUNCTION,
            FetchState::curlHeaderFunction);
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode = curl_easy_setopt(curlEasyHandle, CURLOPT_WRITEDATA,
            &fetchState->curlEasyHandle->userData);
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        curlCode =
            curl_easy_setopt(curlEasyHandle, CURLOPT_WRITEFUNCTION, FetchState::curlWriteFunction);
        if (curlCode != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(curlCode));
        }
        CURLcode methodStatus = CURLE_OK;
        if (fetchState->request.method == "HEAD") {
            methodStatus = curl_easy_setopt(curlEasyHandle, CURLOPT_NOBODY, 1L);
        } else if (fetchState->request.method != "GET") {
            const char* bodyBytes = "";
            if (!fetchState->request.body.empty()) {
                // CURLOPT_POSTFIELDS expects a character pointer; char may alias byte storage.
                // The explicit POSTFIELDSIZE_LARGE below preserves embedded null bytes.
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
                bodyBytes = reinterpret_cast<const char*>(fetchState->request.body.data());
            }
            methodStatus = curl_easy_setopt(curlEasyHandle, CURLOPT_POSTFIELDS, bodyBytes);
            if (methodStatus == CURLE_OK) {
                methodStatus = curl_easy_setopt(curlEasyHandle, CURLOPT_POSTFIELDSIZE_LARGE,
                    static_cast<curl_off_t>(fetchState->request.body.size()));
            }
            if (methodStatus == CURLE_OK && fetchState->request.method != "POST") {
                methodStatus = curl_easy_setopt(curlEasyHandle, CURLOPT_CUSTOMREQUEST,
                    fetchState->request.method.c_str());
            }
        }
        if (methodStatus != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(methodStatus));
        }
        std::array<JSValue, 2> resolvingFunctions = {JS_UNDEFINED, JS_UNDEFINED};
        safe::QuickJSValue ready(quickJSContext.borrow(),
            JS_NewPromiseCapability(jsContext, resolvingFunctions.data()));
        if (JS_IsException(ready.get())) {
            fetchClient->fetchStateMap.erase(fetchStateID);
            return JS_EXCEPTION;
        }
        fetchState->responseReadyPromise = safe::QuickJSPromise{
            .promise = std::move(ready),
            .resolveFunction =
                safe::QuickJSValue(quickJSContext.borrow(), resolvingFunctions.at(0)),
            .rejectFunction = safe::QuickJSValue(quickJSContext.borrow(), resolvingFunctions.at(1)),
        };
        safe::QuickJSValue response(quickJSContext.borrow(),
            JS_NewObjectClass(jsContext, fetchResponseClassID));
        if (JS_IsException(response.get())) {
            fetchClient->fetchStateMap.erase(fetchStateID);
            return JS_EXCEPTION;
        }
        std::unique_ptr<safe::Any> responseData = std::make_unique<safe::Any>(FetchResponse{
            .fetchClient = fetchClient.weak(),
            .fetchStateID = fetchStateID,
        });
        if (response.attachOpaque(std::move(responseData)) < 0) {
            fetchClient->fetchStateMap.erase(fetchStateID);
            return JS_ThrowInternalError(jsContext, "Could not attach FetchResponse");
        }
        if (JS_DefinePropertyValueStr(jsContext, response.get(), "ready",
                JS_DupValue(jsContext, fetchState->responseReadyPromise.promise.get()),
                JS_PROP_ENUMERABLE) < 0) {
            fetchClient->fetchStateMap.erase(fetchStateID);
            return JS_EXCEPTION;
        }
        if (!fetchClient->curlMultiHandle) {
            std::terminate();
        }
        const std::error_code attachError =
            fetchState->curlEasyHandle->attach(fetchClient->curlMultiHandle.borrow());
        if (attachError) {
            fetchClient->fetchStateMap.erase(fetchStateID);
            return JS_ThrowInternalError(jsContext, "curl attach: %s",
                attachError.message().c_str());
        }
        fetchState->responseCurlTransferStatus = CurlTransferStatus::Running;
        return response.release();
    } catch (const std::bad_alloc&) {
        if (fetchClient) {
            fetchClient->fetchStateMap.erase(fetchStateID);
        }
        return JS_ThrowOutOfMemory(jsContext);
    } catch (const std::exception& exception) {
        if (fetchClient) {
            fetchClient->fetchStateMap.erase(fetchStateID);
        }
        return JS_ThrowInternalError(jsContext, "FetchClient.send: %s", exception.what());
    } catch (...) {
        if (fetchClient) {
            fetchClient->fetchStateMap.erase(fetchStateID);
        }
        return JS_ThrowInternalError(jsContext, "FetchClient.send: unexpected native failure");
    }
}

FetchClient::FetchClient(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    safe::Borrowed<safe::UvLoop> uvLoop, safe::Borrowed<errors::Error> pendingError)
    : pendingError(std::move(pendingError)), quickJSContext(std::move(quickJSContext)),
      uvLoop(std::move(uvLoop)) {}

bool FetchClient::driveCurlTransfers(curl_socket_t socket, int eventBitmask) {
    // Check for pendingErrors before we call curl_multi_socket_action().
    if (pendingError->hasValue()) {
        return false;
    }

    if (!curlMultiHandle) {
        std::terminate();
    }
    // Tell curl to read and write socket data.
    int runningHandles = 0;
    const CURLMcode curlMCode = curl_multi_socket_action(curlMultiHandle->nativeHandle, socket,
        eventBitmask, &runningHandles);
    if (curlMCode != CURLM_OK) {
        if (!pendingError->hasValue()) {
            *pendingError = errors::code(curlMCode, safe::curlMErrorCategory());
        }
        return false;
    }

    // curl_multi_socket_action() may invoke curlSocketFunction or
    // curlTimerFunction, which may have set pendingError. Check before
    // proceeding.
    if (pendingError->hasValue()) {
        return false;
    }

    // Mark the fetchStates that have completed.
    while (true) {
        int msgsInQueue = 0;
        const CURLMsg* curlMsg = curl_multi_info_read(curlMultiHandle->nativeHandle, &msgsInQueue);
        if (curlMsg == nullptr) {
            break;
        }
        if (curlMsg->msg != CURLMSG_DONE) {
            continue;
        }
        char* privateData = nullptr;
        const CURLcode curlCode =
            curl_easy_getinfo(curlMsg->easy_handle, CURLINFO_PRIVATE, &privateData);
        if (curlCode != CURLE_OK || privateData == nullptr) {
            std::terminate();
        }
        // CURLINFO_PRIVATE's char** output carries our original Any address,
        // not character storage. Recover the pointer under that C API contract.
        std::optional<safe::Borrowed<FetchState>> stateResult =
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            reinterpret_cast<safe::Any*>(privateData)->cast<safe::Weak<FetchState>>().lock();
        if (!stateResult.has_value()) {
            std::terminate();
        }
        const safe::Borrowed<FetchState> fetchState = std::move(stateResult.value());
        if (!fetchStateMap.contains(fetchState->fetchStateID) ||
            fetchStateMap.at(fetchState->fetchStateID).get() != fetchState.get()) {
            std::terminate();
        }
        fetchState->responseCurlTransferStatus = CurlTransferStatus::Completed;
        // CURLMSG_DONE was checked above, so result is the active member of libcurl's union.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access)
        const CURLcode transferStatus = curlMsg->data.result;
        if (transferStatus != CURLE_OK) {
            fetchState->error = errors::code(transferStatus, safe::curlErrorCategory());
        } else if (!fetchState->responseHeadersComplete) {
            fetchState->error = errors::message("HTTP response ended without final headers");
        }
    }

    return triggerPromiseSettlement();
}

// Settle pending promises with response readiness, body chunks, end-of-stream,
// or errors.
void FetchClient::uvAsyncCallback(uv_async_t* uvAsyncHandle) noexcept {
    if (uvAsyncHandle == nullptr || uvAsyncHandle->data == nullptr) {
        std::terminate();
    }
    safe::Borrowed<FetchClient> fetchClient;
    try {
        std::optional<safe::Borrowed<FetchClient>> clientResult =
            static_cast<safe::Any*>(uvAsyncHandle->data)
                ->cast<safe::UvAsyncHandle*>()
                ->userData.cast<safe::Weak<FetchClient>>()
                .lock();
        if (!clientResult.has_value()) {
            return;
        }
        fetchClient = std::move(clientResult.value());
        // libuv requires converting concrete handles to its common handle type.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        uv_unref(reinterpret_cast<uv_handle_t*>(uvAsyncHandle));
        // Another callback may have recorded an error earlier in this iteration.
        if (fetchClient->pendingError->hasValue()) {
            return;
        }
        const safe::Borrowed<safe::QuickJSContext> quickJSContext =
            fetchClient->quickJSContext.borrow();
        std::vector<uint64_t> entries;
        entries.reserve(fetchClient->fetchStateMap.size());
        for (const std::pair<const uint64_t, safe::Owned<FetchState>>& entry :
            fetchClient->fetchStateMap) {
            entries.push_back(entry.first);
        }
        // Job checkpoints can erase other responses. IDs are never reused.
        for (const uint64_t fetchStateID : entries) {
            if (fetchClient->pendingError->hasValue()) {
                return;
            }
            if (!fetchClient->fetchStateMap.contains(fetchStateID)) {
                continue;
            }
            const safe::Owned<FetchState>& fetchState = fetchClient->fetchStateMap.at(fetchStateID);

            // If fetchState was abandoned (the QuickJS GC finalizer sets this
            // flag), it means the user forgot to call fetchResponse.close() and is
            // no longer referencing the `fetchResponse` variable. Terminate its
            // current ready/read promises with AbortError.
            if (fetchState->abandoned) {
                const safe::QuickJSPromise responseReadyPromise =
                    std::move(fetchState->responseReadyPromise);
                std::optional<safe::QuickJSPromise> responseReadPromise =
                    std::move(fetchState->responseReadPromise);
                fetchState->shutdown();
                fetchClient->fetchStateMap.erase(fetchStateID);
                const JSPromiseStateEnum responseReadyPromiseState =
                    JS_PromiseState(quickJSContext->nativeHandle,
                        responseReadyPromise.promise.get());
                if (responseReadyPromiseState != JS_PROMISE_PENDING &&
                    !responseReadPromise.has_value()) {
                    continue;
                }
                const safe::QuickJSValue jsError =
                    jsNewError(quickJSContext.borrow(), "AbortError", "FetchResponse is closed");
                JSValue errorValue = jsError.get();
                if (responseReadyPromiseState == JS_PROMISE_PENDING) {
                    const JSValue result = JS_Call(quickJSContext->nativeHandle,
                        responseReadyPromise.rejectFunction.get(), JS_UNDEFINED, 1, &errorValue);
                    JS_FreeValue(quickJSContext->nativeHandle, result);
                }
                if (responseReadPromise.has_value()) {
                    const JSPromiseStateEnum responseReadPromiseState =
                        JS_PromiseState(quickJSContext->nativeHandle,
                            responseReadPromise.value().promise.get());
                    if (responseReadPromiseState == JS_PROMISE_PENDING) {
                        const JSValue result = JS_Call(quickJSContext->nativeHandle,
                            responseReadPromise.value().rejectFunction.get(), JS_UNDEFINED, 1,
                            &errorValue);
                        JS_FreeValue(quickJSContext->nativeHandle, result);
                    }
                }
                fetchClient->jsExecutePendingJobs(quickJSContext.borrow());
                continue;
            }

            // If responseReadyPromise has not yet been settled, settle it first.
            const JSPromiseStateEnum responseReadyPromiseState =
                JS_PromiseState(quickJSContext->nativeHandle,
                    fetchState->responseReadyPromise.promise.get());
            if (responseReadyPromiseState != JS_PROMISE_FULFILLED &&
                responseReadyPromiseState != JS_PROMISE_REJECTED) {
                if (!fetchState->responseHeadersComplete) {
                    // The transfer has not yet completed, don't settle the
                    // responseReadyPromise.
                    if (fetchState->responseCurlTransferStatus != CurlTransferStatus::Completed) {
                        continue;
                    }

                    // The transfer completed without receiving any response
                    // headers. Reject responseReadyPromise.
                    const safe::QuickJSValue jsError = jsNewError(quickJSContext.borrow(),
                        "TypeError", fetchState->error.toString());
                    JSValue errorValue = jsError.get();
                    const JSValue result = JS_Call(quickJSContext->nativeHandle,
                        fetchState->responseReadyPromise.rejectFunction.get(), JS_UNDEFINED, 1,
                        &errorValue);
                    JS_FreeValue(quickJSContext->nativeHandle, result);
                    fetchClient->jsExecutePendingJobs(quickJSContext.borrow());
                    continue;
                }

                // Resolve resonseReadyPromise.
                const JSValue result = JS_Call(quickJSContext->nativeHandle,
                    fetchState->responseReadyPromise.resolveFunction.get(), JS_UNDEFINED, 0,
                    nullptr);
                JS_FreeValue(quickJSContext->nativeHandle, result);
                fetchClient->jsExecutePendingJobs(quickJSContext.borrow());
                continue;
            }

            // No responseReadPromise needs settling.
            if (!fetchState->responseReadPromise.has_value()) {
                continue;
            }

            // No error, buffered data, or end-of-stream to settle the
            // responseReadPromise with.
            if (!fetchState->error.hasValue() && fetchState->responseBuffer.empty() &&
                fetchState->responseCurlTransferStatus != CurlTransferStatus::Completed) {
                continue;
            }

            // Move fetchState->responseReadPromise out to a local variable and
            // reset it so JS can request another read.
            const safe::QuickJSPromise responseReadPromise =
                std::move(fetchState->responseReadPromise.value());
            fetchState->responseReadPromise.reset();

            // Reject the responseReadPromise if the transfer encountered an error.
            if (fetchState->error.hasValue()) {
                const safe::QuickJSValue jsError =
                    jsNewError(quickJSContext.borrow(), "TypeError", fetchState->error.toString());
                JSValue errorValue = jsError.get();
                const JSValue result = JS_Call(quickJSContext->nativeHandle,
                    responseReadPromise.rejectFunction.get(), JS_UNDEFINED, 1, &errorValue);
                JS_FreeValue(quickJSContext->nativeHandle, result);
                fetchClient->jsExecutePendingJobs(quickJSContext.borrow());
                continue;
            }

            // No error or buffered chunks remain, and the transfer has completed.
            // Resolve the responseReadPromise with null to indicate end-of-stream.
            if (fetchState->responseBuffer.empty()) {
                JSValue jsNull = JS_NULL;
                const JSValue result = JS_Call(quickJSContext->nativeHandle,
                    responseReadPromise.resolveFunction.get(), JS_UNDEFINED, 1, &jsNull);
                JS_FreeValue(quickJSContext->nativeHandle, result);
                fetchClient->jsExecutePendingJobs(quickJSContext.borrow());
                continue;
            }

            // Pop the oldest chunk from fetchState->responseBuffer.
            const std::vector<uint8_t> chunk = std::move(fetchState->responseBuffer.front());
            fetchState->responseBuffer.pop_front();
            fetchState->responseBufferSize -= chunk.size();

            // If curl is currently paused and popping that chunk from the
            // responseBuffer dropped responseBufferSize to less than half of
            // bodyBufferLimit, unpause curl.
            if (fetchState->responseCurlTransferStatus == CurlTransferStatus::Paused &&
                fetchState->responseBufferSize < bodyBufferLimit / 2) {
                if (!fetchState->curlEasyHandle) {
                    std::terminate();
                }
                fetchState->responseCurlTransferStatus = CurlTransferStatus::Running;
                const CURLcode curlCode =
                    curl_easy_pause(fetchState->curlEasyHandle->nativeHandle, CURLPAUSE_CONT);
                if (curlCode != CURLE_OK) {
                    fetchState->error = errors::message(curl_easy_strerror(curlCode));
                    fetchState->responseCurlTransferStatus = CurlTransferStatus::Completed;
                    fetchState->curlEasyHandle.reset();
                }
                const bool ok = fetchClient->driveCurlTransfers(CURL_SOCKET_TIMEOUT, 0);
                if (!ok) {
                    return;
                }
            }

            // Convert the chunk into a JS Uint8Array.
            const safe::QuickJSValue uint8Array(quickJSContext.borrow(),
                JS_NewUint8ArrayCopy(quickJSContext->nativeHandle, chunk.data(), chunk.size()));
            if (JS_IsException(uint8Array.get())) {
                const safe::QuickJSValue error(quickJSContext.borrow(),
                    JS_GetException(quickJSContext->nativeHandle));
                JSValue errorValue = error.get();
                const JSValue result = JS_Call(quickJSContext->nativeHandle,
                    responseReadPromise.rejectFunction.get(), JS_UNDEFINED, 1, &errorValue);
                JS_FreeValue(quickJSContext->nativeHandle, result);
                fetchClient->jsExecutePendingJobs(quickJSContext.borrow());
                continue;
            }
            JSValue chunkValue = uint8Array.get();
            const JSValue result = JS_Call(quickJSContext->nativeHandle,
                responseReadPromise.resolveFunction.get(), JS_UNDEFINED, 1, &chunkValue);
            JS_FreeValue(quickJSContext->nativeHandle, result);
            fetchClient->jsExecutePendingJobs(quickJSContext.borrow());
        }
    } catch (...) {
        if (!fetchClient->pendingError->hasValue()) {
            fetchClient->pendingError->exceptionPtr = std::current_exception();
        }
    }
}

// curl calls this function to specify which socket events should trigger
// driveCurlTransfers().
//
// 1. CURL_POLL_NONE: Stop scheduling driveCurlTransfers() for socket events,
// retaining the poll handle.
//
// 2. CURL_POLL_IN: Call driveCurlTransfers() when this socket becomes readable.
//
// 3. CURL_POLL_OUT: Call driveCurlTransfers() when this socket becomes writable.
//
// 4. CURL_POLL_INOUT: Call driveCurlTransfers() when this socket becomes
// readable or writable.
//
// 5. CURL_POLL_REMOVE: Stop scheduling driveCurlTransfers() for socket events
// and close the poll handle.
int FetchClient::curlMSocketFunction(CURL* /* curlEasyHandle */, curl_socket_t socket, int what,
    void* clientp, void* /* socketp */) noexcept {
    struct PollData {
        safe::Weak<FetchClient> fetchClient = {};
        curl_socket_t socket = CURL_SOCKET_BAD;
    };
    if (clientp == nullptr) {
        std::terminate();
    }
    safe::Borrowed<FetchClient> fetchClient;
    try {
        std::optional<safe::Borrowed<FetchClient>> clientResult =
            static_cast<const safe::Any*>(clientp)->cast<safe::Weak<FetchClient>>().lock();
        if (!clientResult.has_value()) {
            return 0; // Consuming client cleanup owns closing the remaining watchers.
        }
        fetchClient = std::move(clientResult.value());
        // Stop watching this socket and close its poll handle.
        if (what == CURL_POLL_REMOVE) {
            fetchClient->uvPollHandleMap.erase(socket);
            return 0;
        }

        // Get the uvPollHandle associated with this socket, creating it if not
        // exists.
        if (!fetchClient->uvPollHandleMap.contains(socket)) {
            safe::Any userData(PollData{
                .fetchClient = fetchClient.weak(),
                .socket = socket,
            });
            std::expected<safe::Owned<safe::UvPollHandle>, std::error_code> pollResult =
                safe::UvPollHandle::create(fetchClient->uvLoop.borrow(), socket,
                    std::move(userData));
            if (!pollResult.has_value()) {
                if (!fetchClient->pendingError->hasValue()) {
                    fetchClient->pendingError->errorCode = pollResult.error();
                }
                return -1;
            }
            fetchClient->uvPollHandleMap.try_emplace(socket, std::move(pollResult.value()));
        }
        uv_poll_t& uvPollHandle = fetchClient->uvPollHandleMap.at(socket)->nativeHandle;

        // Stop watching this socket, retaining its poll handle.
        if (what == CURL_POLL_NONE) {
            const int status = uv_poll_stop(&uvPollHandle);
            if (status != 0) {
                if (!fetchClient->pendingError->hasValue()) {
                    *fetchClient->pendingError = errors::code(status, safe::uvErrorCategory());
                }
                return -1;
            }
            return 0;
        }

        // libuv calls uvPollCallback when the socket is readable, writable, or
        // encounters an error.
        const auto uvPollCallback = [](uv_poll_t* uvPollHandle, int status, int events) noexcept {
            if (uvPollHandle == nullptr || uvPollHandle->data == nullptr) {
                std::terminate();
            }
            const PollData& pollData = static_cast<safe::Any*>(uvPollHandle->data)
                                           ->cast<safe::UvPollHandle*>()
                                           ->userData.cast<PollData>();
            safe::Borrowed<FetchClient> fetchClient;
            try {
                std::optional<safe::Borrowed<FetchClient>> clientResult =
                    pollData.fetchClient.lock();
                if (!clientResult.has_value()) {
                    return;
                }
                fetchClient = std::move(clientResult.value());
                const curl_socket_t socket = pollData.socket;
                unsigned int eventBitmask = 0;
                if (status < 0) {
                    eventBitmask |= static_cast<unsigned int>(CURL_CSELECT_ERR);
                }
                if ((static_cast<unsigned int>(events) & static_cast<unsigned int>(UV_READABLE)) !=
                    0) {
                    eventBitmask |= static_cast<unsigned int>(CURL_CSELECT_IN);
                }
                if ((static_cast<unsigned int>(events) & static_cast<unsigned int>(UV_WRITABLE)) !=
                    0) {
                    eventBitmask |= static_cast<unsigned int>(CURL_CSELECT_OUT);
                }
                const bool ok =
                    fetchClient->driveCurlTransfers(socket, static_cast<int>(eventBitmask));
                if (!ok) {
                    return;
                }
            } catch (...) {
                if (!fetchClient->pendingError->hasValue()) {
                    fetchClient->pendingError->exceptionPtr = std::current_exception();
                }
            }
        };

        unsigned int events = 0;
        if (what == CURL_POLL_IN) {
            // Call driveCurlTransfers() when this socket becomes readable.
            events = static_cast<unsigned int>(UV_READABLE);
        } else if (what == CURL_POLL_OUT) {
            // Call driveCurlTransfers() when this socket becomes writable.
            events = static_cast<unsigned int>(UV_WRITABLE);
        } else if (what == CURL_POLL_INOUT) {
            // Call driveCurlTransfers() when this socket becomes readable or
            // writable.
            events =
                static_cast<unsigned int>(UV_READABLE) | static_cast<unsigned int>(UV_WRITABLE);
        }
        const int status = uv_poll_start(&uvPollHandle, static_cast<int>(events), uvPollCallback);
        if (status != 0) {
            if (!fetchClient->pendingError->hasValue()) {
                *fetchClient->pendingError = errors::code(status, safe::uvErrorCategory());
            }
            return -1;
        }
        return 0;
    } catch (...) {
        if (!fetchClient->pendingError->hasValue()) {
            fetchClient->pendingError->exceptionPtr = std::current_exception();
        }
        return -1;
    }
}

// curl calls this function to update its timeout requirements.
//
// 1. timeout_ms < 0: Cancel the scheduled call to driveCurlTransfers().
//
// 2. timeout_ms >= 0: Schedule driveCurlTransfers() to run after this delay.
int FetchClient::curlMTimerFunction(CURLM* /* curlMultiHandle */, long timeout_ms,
    void* clientp) noexcept {
    if (clientp == nullptr) {
        std::terminate();
    }
    safe::Borrowed<FetchClient> fetchClient;
    try {
        std::optional<safe::Borrowed<FetchClient>> clientResult =
            static_cast<const safe::Any*>(clientp)->cast<safe::Weak<FetchClient>>().lock();
        if (!clientResult.has_value()) {
            return 0;
        }
        fetchClient = std::move(clientResult.value());
        if (!fetchClient->uvTimerHandle) {
            std::terminate();
        }

        // Cancel the scheduled call to driveCurlTransfers().
        if (timeout_ms < 0) {
            const int status = uv_timer_stop(&fetchClient->uvTimerHandle->nativeHandle);
            if (status != 0) {
                if (!fetchClient->pendingError->hasValue()) {
                    *fetchClient->pendingError = errors::code(status, safe::uvErrorCategory());
                }
                return -1;
            }
            return 0;
        }

        // Refresh libuv's cached time so the delay starts from now.
        uv_update_time(&fetchClient->uvLoop->nativeHandle);

        // libuv calls uvTimerCallback when the timer expires, which calls
        // driveCurlTransfers().
        const auto uvTimerCallback = [](uv_timer_t* uvTimerHandle) noexcept {
            if (uvTimerHandle == nullptr || uvTimerHandle->data == nullptr) {
                std::terminate();
            }
            safe::Borrowed<FetchClient> fetchClient;
            try {
                std::optional<safe::Borrowed<FetchClient>> clientResult =
                    static_cast<safe::Any*>(uvTimerHandle->data)
                        ->cast<safe::UvTimerHandle*>()
                        ->userData.cast<safe::Weak<FetchClient>>()
                        .lock();
                if (!clientResult.has_value()) {
                    return;
                }
                fetchClient = std::move(clientResult.value());
                const bool ok = fetchClient->driveCurlTransfers(CURL_SOCKET_TIMEOUT, 0);
                if (!ok) {
                    return;
                }
            } catch (...) {
                if (!fetchClient->pendingError->hasValue()) {
                    fetchClient->pendingError->exceptionPtr = std::current_exception();
                }
            }
        };

        // Schedule driveCurlTransfers() to run after this delay.
        const int status = uv_timer_start(&fetchClient->uvTimerHandle->nativeHandle,
            uvTimerCallback, static_cast<uint64_t>(timeout_ms), 0);
        if (status != 0) {
            if (!fetchClient->pendingError->hasValue()) {
                *fetchClient->pendingError = errors::code(status, safe::uvErrorCategory());
            }
            return -1;
        }
        return 0;
    } catch (...) {
        if (!fetchClient->pendingError->hasValue()) {
            fetchClient->pendingError->exceptionPtr = std::current_exception();
        }
        return -1;
    }
}

// Validate the receiver without requiring an open or ready response.
// The returned reference is borrowed; failures leave a pending JS exception.
std::optional<std::reference_wrapper<FetchResponse>>
FetchResponse::fromThisValue(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    JSValueConst thisValue, safe::Borrowed<FetchClient>& fetchClient) {
    fetchClient.reset();
    JSClassID fetchResponseClassID = 0;
    {
        const JSRuntime& jsRuntime = *quickJSContext->quickJSRuntime->nativeHandle;
        const std::lock_guard<std::mutex> lock(classIDMutex);
        if (!fetchResponseClassIDMap.contains(&jsRuntime)) {
            JS_ThrowInternalError(quickJSContext->nativeHandle,
                "FetchResponse class is not registered");
            return std::nullopt;
        }
        fetchResponseClassID = fetchResponseClassIDMap.at(&jsRuntime);
    }
    void* opaque = JS_GetOpaque2(quickJSContext->nativeHandle, thisValue, fetchResponseClassID);
    if (opaque == nullptr) {
        return std::nullopt;
    }
    FetchResponse& fetchResponse = static_cast<safe::Any*>(opaque)->cast<FetchResponse>();
    std::optional<safe::Borrowed<FetchClient>> clientResult = fetchResponse.fetchClient.lock();
    if (!clientResult.has_value()) {
        JS_ThrowInternalError(quickJSContext->nativeHandle, "FetchClient owner has expired");
        return std::nullopt;
    }
    // Keep a tracked borrow in the caller for the entire response operation.
    fetchClient = std::move(clientResult.value());
    if (this_thread::get_id() != fetchClient->ownerThreadID) {
        std::terminate();
    }
    // JS can catch a native failure before control returns to the host.
    if (fetchClient->pendingError->hasValue()) {
        JS_ThrowInternalError(quickJSContext->nativeHandle, "FetchResponse: native failure");
        return std::nullopt;
    }
    return fetchResponse;
}

JSValue FetchResponse::read(JSContext* jsContext, JSValueConst thisValue, int /* argc */,
    JSValueConst* /* argv */) {
    const safe::Borrowed<safe::QuickJSContext> quickJSContext =
        safe::QuickJSContext::borrow(jsContext);
    try {
        safe::Borrowed<FetchClient> fetchClient;
        std::optional<std::reference_wrapper<FetchResponse>> fetchResponseResult =
            fromThisValue(quickJSContext.borrow(), thisValue, fetchClient);
        if (!fetchResponseResult.has_value()) {
            return JS_EXCEPTION;
        }
        const FetchResponse& fetchResponse = fetchResponseResult.value().get();
        if (fetchResponse.fetchStateID == 0) {
            return JS_ThrowTypeError(jsContext, "FetchResponse.read: response is closed");
        }
        if (!fetchClient->fetchStateMap.contains(fetchResponse.fetchStateID)) {
            return JS_ThrowInternalError(jsContext,
                "FetchResponse.read: response state is missing");
        }
        const safe::Owned<FetchState>& fetchState =
            fetchClient->fetchStateMap.at(fetchResponse.fetchStateID);
        const JSPromiseStateEnum responseReadyPromiseState =
            JS_PromiseState(jsContext, fetchState->responseReadyPromise.promise.get());
        if (responseReadyPromiseState != JS_PROMISE_FULFILLED &&
            responseReadyPromiseState != JS_PROMISE_REJECTED) {
            return JS_ThrowTypeError(jsContext, "FetchResponse.read: response not ready");
        }
        if (fetchState->responseReadPromise.has_value()) {
            return JS_ThrowTypeError(jsContext,
                "FetchResponse.read: another read is already pending");
        }
        std::array resolvingFunctions = {JS_UNDEFINED, JS_UNDEFINED};
        safe::QuickJSValue promise(quickJSContext.borrow(),
            JS_NewPromiseCapability(jsContext, resolvingFunctions.data()));
        if (JS_IsException(promise.get())) {
            return JS_EXCEPTION;
        }
        fetchState->responseReadPromise = safe::QuickJSPromise{
            .promise = std::move(promise),
            .resolveFunction =
                safe::QuickJSValue(quickJSContext.borrow(), resolvingFunctions.at(0)),
            .rejectFunction = safe::QuickJSValue(quickJSContext.borrow(), resolvingFunctions.at(1)),
        };
        const bool ok = fetchClient->triggerPromiseSettlement();
        if (!ok) {
            return JS_ThrowInternalError(jsContext, "FetchResponse.read: native failure");
        }
        return JS_DupValue(jsContext, fetchState->responseReadPromise.value().promise.get());
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(jsContext);
    } catch (const std::exception& exception) {
        return JS_ThrowInternalError(jsContext, "FetchResponse.read: %s", exception.what());
    } catch (...) {
        return JS_ThrowInternalError(jsContext, "FetchResponse.read: native failure");
    }
}

JSValue FetchResponse::close(JSContext* jsContext, JSValueConst thisValue, int /* argc */,
    JSValueConst* /* argv */) {
    const safe::Borrowed<safe::QuickJSContext> quickJSContext =
        safe::QuickJSContext::borrow(jsContext);
    try {
        safe::Borrowed<FetchClient> fetchClient;
        std::optional<std::reference_wrapper<FetchResponse>> fetchResponseResult =
            fromThisValue(quickJSContext.borrow(), thisValue, fetchClient);
        if (!fetchResponseResult.has_value()) {
            return JS_EXCEPTION;
        }
        FetchResponse& fetchResponse = fetchResponseResult.value().get();
        const uint64_t fetchStateID = std::exchange(fetchResponse.fetchStateID, 0);
        if (fetchStateID == 0) {
            return JS_UNDEFINED;
        }
        if (!fetchClient->fetchStateMap.contains(fetchStateID)) {
            return JS_UNDEFINED;
        }
        const safe::Owned<FetchState>& fetchState = fetchClient->fetchStateMap.at(fetchStateID);
        // Move the responseReadyPromise and responseReadPromise out of the
        // fetchState before shutting it down.
        const safe::QuickJSPromise responseReadyPromise =
            std::move(fetchState->responseReadyPromise);
        std::optional<safe::QuickJSPromise> responseReadPromise =
            std::move(fetchState->responseReadPromise);
        fetchState->shutdown();
        fetchClient->fetchStateMap.erase(fetchStateID);
        if (fetchClient->pendingError->hasValue()) {
            return JS_ThrowInternalError(jsContext, "FetchResponse.close: native failure");
        }
        const JSPromiseStateEnum responseReadyPromiseState =
            JS_PromiseState(jsContext, responseReadyPromise.promise.get());
        if (responseReadyPromiseState != JS_PROMISE_PENDING && !responseReadPromise.has_value()) {
            return JS_UNDEFINED;
        }
        const safe::QuickJSValue jsError =
            jsNewError(quickJSContext.borrow(), "AbortError", "FetchResponse is closed");
        JSValue errorValue = jsError.get();
        if (responseReadyPromiseState == JS_PROMISE_PENDING) {
            const JSValue result = JS_Call(jsContext, responseReadyPromise.rejectFunction.get(),
                JS_UNDEFINED, 1, &errorValue);
            JS_FreeValue(jsContext, result);
        }
        if (responseReadPromise.has_value()) {
            const JSPromiseStateEnum responseReadPromiseState =
                JS_PromiseState(jsContext, responseReadPromise.value().promise.get());
            if (responseReadPromiseState == JS_PROMISE_PENDING) {
                const JSValue result = JS_Call(jsContext,
                    responseReadPromise.value().rejectFunction.get(), JS_UNDEFINED, 1, &errorValue);
                JS_FreeValue(jsContext, result);
            }
        }
        if (JS_HasException(jsContext)) {
            return JS_EXCEPTION;
        }
        return JS_UNDEFINED;
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(jsContext);
    } catch (const std::exception& exception) {
        return JS_ThrowInternalError(jsContext, "FetchResponse.close: %s", exception.what());
    } catch (...) {
        return JS_ThrowInternalError(jsContext, "FetchResponse.close: native failure");
    }
}

JSValue FetchResponse::getStatus(JSContext* jsContext, JSValueConst thisValue, int /* argc */,
    JSValueConst* /* argv */) {
    const safe::Borrowed<safe::QuickJSContext> quickJSContext =
        safe::QuickJSContext::borrow(jsContext);
    try {
        safe::Borrowed<FetchClient> fetchClient;
        std::optional<std::reference_wrapper<FetchResponse>> fetchResponseResult =
            fromThisValue(quickJSContext.borrow(), thisValue, fetchClient);
        if (!fetchResponseResult.has_value()) {
            return JS_EXCEPTION;
        }
        const FetchResponse& fetchResponse = fetchResponseResult.value().get();
        if (fetchResponse.fetchStateID == 0) {
            return JS_ThrowTypeError(jsContext, "FetchResponse.getStatus: response is closed");
        }
        if (!fetchClient->fetchStateMap.contains(fetchResponse.fetchStateID)) {
            return JS_ThrowInternalError(jsContext,
                "FetchResponse.getStatus: response state is missing");
        }
        const safe::Owned<FetchState>& fetchState =
            fetchClient->fetchStateMap.at(fetchResponse.fetchStateID);
        const JSPromiseStateEnum responseReadyPromiseState =
            JS_PromiseState(jsContext, fetchState->responseReadyPromise.promise.get());
        if (responseReadyPromiseState != JS_PROMISE_FULFILLED &&
            responseReadyPromiseState != JS_PROMISE_REJECTED) {
            return JS_ThrowTypeError(jsContext, "FetchResponse.getStatus: response not ready");
        }
        return JS_NewInt64(jsContext, fetchState->responseCode);
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(jsContext);
    } catch (const std::exception& exception) {
        return JS_ThrowInternalError(jsContext, "FetchResponse.getStatus: %s", exception.what());
    } catch (...) {
        return JS_ThrowInternalError(jsContext, "FetchResponse.getStatus: native failure");
    }
}

JSValue FetchResponse::getHeaders(JSContext* jsContext, JSValueConst thisValue, int /* argc */,
    JSValueConst* /* argv */) {
    const safe::Borrowed<safe::QuickJSContext> quickJSContext =
        safe::QuickJSContext::borrow(jsContext);
    try {
        safe::Borrowed<FetchClient> fetchClient;
        std::optional<std::reference_wrapper<FetchResponse>> fetchResponseResult =
            fromThisValue(quickJSContext.borrow(), thisValue, fetchClient);
        if (!fetchResponseResult.has_value()) {
            return JS_EXCEPTION;
        }
        const FetchResponse& fetchResponse = fetchResponseResult.value().get();
        if (fetchResponse.fetchStateID == 0) {
            return JS_ThrowTypeError(jsContext, "FetchResponse.getHeaders: response is closed");
        }
        if (!fetchClient->fetchStateMap.contains(fetchResponse.fetchStateID)) {
            return JS_ThrowInternalError(jsContext,
                "FetchResponse.getHeaders: response state is missing");
        }
        const safe::Owned<FetchState>& fetchState =
            fetchClient->fetchStateMap.at(fetchResponse.fetchStateID);
        const JSPromiseStateEnum responseReadyPromiseState =
            JS_PromiseState(jsContext, fetchState->responseReadyPromise.promise.get());
        if (responseReadyPromiseState != JS_PROMISE_FULFILLED &&
            responseReadyPromiseState != JS_PROMISE_REJECTED) {
            return JS_ThrowTypeError(jsContext, "FetchResponse.getHeaders: response not ready");
        }
        std::vector<JSONValue> headers;
        headers.reserve(fetchState->responseHeaders.size());
        for (const std::pair<std::string, std::string>& header : fetchState->responseHeaders) {
            headers.push_back(JSONValue::array({
                JSONValue::string(header.first),
                JSONValue::string(header.second),
            }));
        }
        return JSONValue::array(headers).toJSValue(quickJSContext.borrow());
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(jsContext);
    } catch (const std::exception& exception) {
        return JS_ThrowInternalError(jsContext, "FetchResponse.getHeaders: %s", exception.what());
    } catch (...) {
        return JS_ThrowInternalError(jsContext, "FetchResponse.getHeaders: native failure");
    }
}

JSValue FetchResponse::getURL(JSContext* jsContext, JSValueConst thisValue, int /* argc */,
    JSValueConst* /* argv */) {
    const safe::Borrowed<safe::QuickJSContext> quickJSContext =
        safe::QuickJSContext::borrow(jsContext);
    try {
        safe::Borrowed<FetchClient> fetchClient;
        std::optional<std::reference_wrapper<FetchResponse>> fetchResponseResult =
            fromThisValue(quickJSContext.borrow(), thisValue, fetchClient);
        if (!fetchResponseResult.has_value()) {
            return JS_EXCEPTION;
        }
        const FetchResponse& fetchResponse = fetchResponseResult.value().get();
        if (fetchResponse.fetchStateID == 0) {
            return JS_ThrowTypeError(jsContext, "FetchResponse.getURL: response is closed");
        }
        if (!fetchClient->fetchStateMap.contains(fetchResponse.fetchStateID)) {
            return JS_ThrowInternalError(jsContext,
                "FetchResponse.getURL: response state is missing");
        }
        const safe::Owned<FetchState>& fetchState =
            fetchClient->fetchStateMap.at(fetchResponse.fetchStateID);
        const JSPromiseStateEnum responseReadyPromiseState =
            JS_PromiseState(jsContext, fetchState->responseReadyPromise.promise.get());
        if (responseReadyPromiseState != JS_PROMISE_FULFILLED &&
            responseReadyPromiseState != JS_PROMISE_REJECTED) {
            return JS_ThrowTypeError(jsContext, "FetchResponse.getURL: response not ready");
        }
        return JS_NewStringLen(jsContext, fetchState->effectiveURL.data(),
            fetchState->effectiveURL.size());
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(jsContext);
    } catch (const std::exception& exception) {
        return JS_ThrowInternalError(jsContext, "FetchResponse.getURL: %s", exception.what());
    } catch (...) {
        return JS_ThrowInternalError(jsContext, "FetchResponse.getURL: native failure");
    }
}

JSModuleDef* createFetchImplModule(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    safe::Borrowed<FetchClient> fetchClient) {
    try {
        if (this_thread::get_id() != fetchClient->ownerThreadID) {
            std::terminate();
        }
        JSRuntime& jsRuntime = *quickJSContext->quickJSRuntime->nativeHandle;
        JSClassID clientClassID = 0;
        {
            const std::lock_guard<std::mutex> lock(classIDMutex);
            if (fetchClientClassIDMap.contains(&jsRuntime)) {
                clientClassID = fetchClientClassIDMap.at(&jsRuntime);
            } else {
                JS_NewClassID(&jsRuntime, &clientClassID);
                safe::ScopeExit rollback([&]() noexcept {
                    fetchClientClassIDMap.erase(&jsRuntime);
                });
                fetchClientClassIDMap.insert_or_assign(&jsRuntime, clientClassID);
                const auto jsRuntimeFinalizer = [](JSRuntime* jsRuntime, void* /* argument */) {
                    const std::lock_guard<std::mutex> lock(classIDMutex);
                    fetchClientClassIDMap.erase(jsRuntime);
                };
                const int status = JS_AddRuntimeFinalizer(&jsRuntime, jsRuntimeFinalizer, nullptr);
                if (status < 0) {
                    throw std::bad_alloc();
                }
                rollback.release(); // The runtime finalizer now removes the entry.
            }
        }
        const JSClassDef clientClass = {
            .class_name = "FetchClient",
            .finalizer =
                [](JSRuntime* /* jsRuntime */, JSValue value) noexcept {
                    // attachOpaque() transfers the Any allocation to this JS object's finalizer.
                    // Delete only the carrier; its payload does not own the host service.
                    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
                    delete static_cast<safe::Any*>(JS_GetOpaque(value, JS_GetClassID(value)));
                },
            .gc_mark = nullptr,
            .call = nullptr,
            .exotic = nullptr,
        };
        if (!JS_IsRegisteredClass(&jsRuntime, clientClassID) &&
            JS_NewClass(&jsRuntime, clientClassID, &clientClass) < 0) {
            JS_ThrowOutOfMemory(quickJSContext->nativeHandle);
            return nullptr;
        }
        JSClassID fetchResponseClassID = 0;
        {
            const std::lock_guard<std::mutex> lock(classIDMutex);
            if (fetchResponseClassIDMap.contains(&jsRuntime)) {
                fetchResponseClassID = fetchResponseClassIDMap.at(&jsRuntime);
            } else {
                JS_NewClassID(&jsRuntime, &fetchResponseClassID);
                safe::ScopeExit rollback([&]() noexcept {
                    fetchResponseClassIDMap.erase(&jsRuntime);
                });
                fetchResponseClassIDMap.insert_or_assign(&jsRuntime, fetchResponseClassID);
                const auto jsRuntimeFinalizer = [](JSRuntime* jsRuntime, void* /* argument */) {
                    const std::lock_guard<std::mutex> lock(classIDMutex);
                    fetchResponseClassIDMap.erase(jsRuntime);
                };
                const int status = JS_AddRuntimeFinalizer(&jsRuntime, jsRuntimeFinalizer, nullptr);
                if (status < 0) {
                    throw std::bad_alloc();
                }
                rollback.release(); // The runtime finalizer now removes the entry.
            }
        }
        const JSClassDef responseClass = {
            .class_name = "FetchResponse",
            .finalizer =
                [](JSRuntime* /* jsRuntime */, JSValue value) noexcept {
                    safe::Borrowed<FetchClient> fetchClient;
                    try {
                        const std::unique_ptr<safe::Any> userData(
                            static_cast<safe::Any*>(JS_GetOpaque(value, JS_GetClassID(value)))
                        );
                        if (userData == nullptr) {
                            return;
                        }
                        const FetchResponse& fetchResponse = userData->cast<FetchResponse>();
                        if (fetchResponse.fetchStateID == 0) {
                            return;
                        }
                        std::optional<safe::Borrowed<FetchClient>> clientResult =
                            fetchResponse.fetchClient.lock();
                        if (!clientResult.has_value()) {
                            return; // The native owner is already being destroyed.
                        }
                        fetchClient = std::move(clientResult.value());
                        // Context destruction can run this finalizer after client
                        // shutdown(). The cleared map proves no work remains; do not
                        // touch the loop, async handle, or mailbox in that case.
                        if (!fetchClient->fetchStateMap.contains(fetchResponse.fetchStateID)) {
                            return;
                        }
                        // An earlier failure already requires host cleanup; do not
                        // schedule another settlement pass from this finalizer.
                        if (fetchClient->pendingError->hasValue()) {
                            return;
                        }
                        // GC can run while allocating promise results. Do
                        // not erase a FetchState currently being accessed
                        // by uvAsyncCallback(), and do not settle promises
                        // from inside a QuickJS finalizer.
                        fetchClient->fetchStateMap.at(fetchResponse.fetchStateID)->abandoned = true;
                        std::ignore = fetchClient->triggerPromiseSettlement();
                    } catch (...) {
                        if (!fetchClient) {
                            std::terminate(); // No reporter means invalid callback storage.
                        }
                        if (!fetchClient->pendingError->hasValue()) {
                            fetchClient->pendingError->exceptionPtr = std::current_exception();
                        }
                    }
                },
            .gc_mark = nullptr,
            .call = nullptr,
            .exotic = nullptr,
        };
        if (!JS_IsRegisteredClass(&jsRuntime, fetchResponseClassID) &&
            JS_NewClass(&jsRuntime, fetchResponseClassID, &responseClass) < 0) {
            JS_ThrowOutOfMemory(quickJSContext->nativeHandle);
            return nullptr;
        }
        safe::QuickJSValue client(quickJSContext.borrow(),
            JS_NewObjectClass(quickJSContext->nativeHandle, clientClassID));
        if (JS_IsException(client.get())) {
            return nullptr;
        }
        std::unique_ptr<safe::Any> userData = std::make_unique<safe::Any>(fetchClient.weak());
        if (client.attachOpaque(std::move(userData)) < 0) {
            JS_ThrowInternalError(quickJSContext->nativeHandle, "Could not attach FetchClient");
            return nullptr;
        }
        const JSValue send =
            JS_NewCFunction(quickJSContext->nativeHandle, FetchClient::send, "send", 1);
        if (JS_IsException(send) || JS_DefinePropertyValueStr(quickJSContext->nativeHandle,
                                        client.get(), "send", send, JS_PROP_ENUMERABLE) < 0) {
            return nullptr;
        }
        safe::QuickJSValue prototype(quickJSContext.borrow(),
            JS_NewObject(quickJSContext->nativeHandle));
        if (JS_IsException(prototype.get())) {
            return nullptr;
        }
        const std::array<std::pair<const char*, JSCFunction*>, 2> methods = {{
            {"read", FetchResponse::read},
            {"close", FetchResponse::close},
        }};
        for (const std::pair<const char*, JSCFunction*>& method : methods) {
            const JSValue function =
                JS_NewCFunction(quickJSContext->nativeHandle, method.second, method.first, 0);
            if (JS_IsException(function) || JS_DefinePropertyValueStr(quickJSContext->nativeHandle,
                                                prototype.get(), method.first, function, 0) < 0) {
                return nullptr;
            }
        }
        const std::array<std::pair<const char*, JSCFunction*>, 3> getters = {{
            {"status", FetchResponse::getStatus},
            {"headers", FetchResponse::getHeaders},
            {"url", FetchResponse::getURL},
        }};
        for (const std::pair<const char*, JSCFunction*>& getter : getters) {
            const JSValue function =
                JS_NewCFunction(quickJSContext->nativeHandle, getter.second, getter.first, 0);
            if (JS_IsException(function)) {
                return nullptr;
            }
            const JSAtom atom = JS_NewAtom(quickJSContext->nativeHandle, getter.first);
            const int status = JS_DefinePropertyGetSet(quickJSContext->nativeHandle,
                prototype.get(), atom, function, JS_UNDEFINED, JS_PROP_ENUMERABLE);
            JS_FreeAtom(quickJSContext->nativeHandle, atom);
            if (status < 0) {
                return nullptr;
            }
        }
        JS_SetClassProto(quickJSContext->nativeHandle, fetchResponseClassID, prototype.release());
        JSModuleDef* jsModuleDef = JS_NewCModule(quickJSContext->nativeHandle, "amj:fetch_impl",
            [](JSContext* jsContext, JSModuleDef* jsModuleDef) -> int {
                const JSValue client = JS_GetModulePrivateValue(jsContext, jsModuleDef);
                if (JS_IsException(client)) {
                    return -1;
                }
                return JS_SetModuleExport(jsContext, jsModuleDef, "fetchClient", client);
            });
        if (jsModuleDef == nullptr ||
            JS_AddModuleExport(quickJSContext->nativeHandle, jsModuleDef, "fetchClient") < 0 ||
            JS_SetModulePrivateValue(quickJSContext->nativeHandle, jsModuleDef, client.release()) <
                0) {
            return nullptr;
        }
        return jsModuleDef;
    } catch (const std::bad_alloc&) {
        JS_ThrowOutOfMemory(quickJSContext->nativeHandle);
        return nullptr;
    } catch (const std::exception& exception) {
        JS_ThrowInternalError(quickJSContext->nativeHandle, "createFetchImplModule: %s",
            exception.what());
        return nullptr;
    } catch (...) {
        JS_ThrowInternalError(quickJSContext->nativeHandle,
            "createFetchImplModule: unexpected native failure");
        return nullptr;
    }
}

} // namespace amj::javascript
