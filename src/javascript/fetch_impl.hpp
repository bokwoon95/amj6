#pragma once

#include "errors/errors.hpp"
#include "safe/curl.hpp"
#include "safe/quickjs.hpp"
#include "safe/safe.hpp"
#include "safe/uv.hpp"

#include <curl/curl.h>
#include <curl/multi.h>
#include <quickjs.h>
#include <uv.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace amj::javascript {
namespace errors = amj::errors;
namespace safe = amj::safe;
namespace this_thread = std::this_thread;

enum class CurlTransferStatus : std::uint8_t {
    NotStarted,
    Running,
    Paused,
    Completed,
};

struct FetchRequest {
    static std::optional<FetchRequest> create(safe::Borrowed<safe::QuickJSContext> quickJSContext,
        JSValueConst jsValue);

    std::string method = "";

    std::string url = "";

    std::vector<std::pair<std::string, std::string>> headers = {};

    std::vector<uint8_t> body = {};
};

struct FetchState {
    FetchState() = default;

    ~FetchState() = default;
    FetchState(const FetchState&) = delete;
    FetchState& operator=(const FetchState&) = delete;
    FetchState(FetchState&&) = delete;
    FetchState& operator=(FetchState&&) = delete;

    static std::size_t curlHeaderFunction(char* buffer, std::size_t size, std::size_t nitems,
        void* userdata) noexcept;

    static std::size_t curlWriteFunction(char* ptr, std::size_t size, std::size_t nmemb,
        void* userdata) noexcept;

    safe::BorrowTracker<FetchState> borrowTracker = {};

    uint64_t fetchStateID = 0;

    safe::Owned<safe::CurlEasyHandle> curlEasyHandle = {};

    errors::Error error = {};

    bool abandoned = false;

    // Request.

    FetchRequest request = {};

    // Response.

    CurlTransferStatus responseCurlTransferStatus = CurlTransferStatus::NotStarted;

    int64_t responseCode = 0;

    std::string effectiveURL = "";

    std::vector<std::pair<std::string, std::string>> responseHeaders = {};

    std::size_t responseHeadersSize = 0;

    std::size_t responseTrailersSize = 0;

    bool responseHeadersComplete = false;

    std::deque<std::vector<uint8_t>> responseBuffer = {};

    std::size_t responseBufferSize = 0;

    bool responseRedirecting = false;

    safe::QuickJSPromise responseReadyPromise = {};

    std::optional<safe::QuickJSPromise> responseReadPromise = {};
};

// Only the runtime's pending error needs a stable identity. Assigning an Error
// replaces its contents without disturbing the service's borrow.
struct PendingError : errors::Error {
    using errors::Error::operator=;

    safe::BorrowTracker<PendingError> borrowTracker = {};
};

// Host-owned at a stable address. shutdown() closes registrations and releases
// context dependencies. Callback/response payloads retain WeakOwned<FetchClient>;
// executing callbacks acquire tracked borrows, and expired JS carriers report errors.
// Failed creation can still leave native-only deferred closures to drain.
class FetchClient {
public:
    static std::expected<safe::Owned<FetchClient>, errors::Error>
    create(safe::Borrowed<safe::QuickJSContext> quickJSContext, safe::Borrowed<safe::UvLoop> uvLoop,
        safe::Borrowed<PendingError> pendingError,
        std::function<void(safe::Borrowed<safe::QuickJSContext>)> jsExecutePendingJobs);

    ~FetchClient();
    FetchClient(const FetchClient&) = delete;
    FetchClient& operator=(const FetchClient&) = delete;
    FetchClient(FetchClient&&) = delete;
    FetchClient& operator=(FetchClient&&) = delete;

    void shutdown() noexcept;

    [[nodiscard]] bool triggerPromiseSettlement();

    static JSValue send(JSContext* jsContext, JSValueConst thisValue, int argc, JSValueConst* argv);

    safe::BorrowTracker<FetchClient> borrowTracker = {};

    const std::thread::id ownerThreadID = this_thread::get_id();

    safe::Borrowed<PendingError> pendingError = {};

    std::map<uint64_t, safe::Owned<FetchState>> fetchStateMap = {};

private:
    FetchClient(safe::Borrowed<safe::QuickJSContext> quickJSContext,
        safe::Borrowed<safe::UvLoop> uvLoop, safe::Borrowed<PendingError> pendingError);

    [[nodiscard]] bool driveCurlTransfers(curl_socket_t socket, int eventBitmask);

    static void uvAsyncCallback(uv_async_t* uvAsyncHandle) noexcept;

    static int curlMSocketFunction(CURL* curlEasyHandle, curl_socket_t socket, int what,
        void* clientp, void* socketp) noexcept;

    static int curlMTimerFunction(CURLM* curlMultiHandle, long timeout_ms, void* clientp) noexcept;

    uint64_t fetchStateIDCounter = 0;

    bool closed = false;

    safe::Borrowed<safe::QuickJSContext> quickJSContext = {};

    safe::Borrowed<safe::UvLoop> uvLoop = {};

    // jsExecutePendingJobs reports/consumes pending JS exceptions and executes queued
    // QuickJS jobs until none remain, handling job exceptions too. If a native JS
    // call reports pendingError, stop draining jobs and return to the adapter/host.
    // It runs after native promise settlement. It must not run/pump libuv or another event loop,
    // close or destroy any native module service, free the context/runtime, or
    // throw. Host teardown must wait until JS execution and native callbacks return;
    // JS must not resume after teardown begins. Captures must be native-only.
    std::function<void(safe::Borrowed<safe::QuickJSContext>)> jsExecutePendingJobs = {};

    safe::Owned<safe::CurlMultiHandle> curlMultiHandle = {};

    safe::Owned<safe::UvAsyncHandle> uvAsyncHandle = {};

    safe::Owned<safe::UvTimerHandle> uvTimerHandle = {};

    std::map<curl_socket_t, safe::Owned<safe::UvPollHandle>> uvPollHandleMap = {};
};

struct FetchResponse {
    static JSValue close(JSContext* jsContext, JSValueConst thisValue, int argc,
        JSValueConst* argv);

    // Borrows the response's fetch client for the caller's operation.
    static std::optional<std::reference_wrapper<FetchResponse>>
    fromThisValue(safe::Borrowed<safe::QuickJSContext> quickJSContext, JSValueConst thisValue,
        safe::Borrowed<FetchClient>& fetchClient);

    static JSValue read(JSContext* jsContext, JSValueConst thisValue, int argc, JSValueConst* argv);

    static JSValue getStatus(JSContext* jsContext, JSValueConst thisValue, int argc,
        JSValueConst* argv);

    static JSValue getHeaders(JSContext* jsContext, JSValueConst thisValue, int argc,
        JSValueConst* argv);

    static JSValue getURL(JSContext* jsContext, JSValueConst thisValue, int argc,
        JSValueConst* argv);

    safe::WeakOwned<FetchClient> fetchClient = {};

    uint64_t fetchStateID = 0;
};

// Registers amj:fetch_impl, exporting fetchClient with send(fetchRequest).
// Stores WeakOwned<FetchClient>; expired carriers report errors.
// Call once per context before fetch.js.
// Returns a context-owned module, or nullptr with a pending exception.
JSModuleDef* createFetchImplModule(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    safe::Borrowed<FetchClient> fetchClient);

} // namespace amj::javascript
