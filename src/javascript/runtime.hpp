#pragma once

#include "console_impl.hpp"
#include "crypto_impl.hpp"
#include "errors/errors.hpp"
#include "fetch_impl.hpp"
#include "safe/quickjs.hpp"
#include "safe/safe.hpp"
#include "safe/uv.hpp"
#include "timeout_impl.hpp"

#include <thread>

namespace amj::javascript {
namespace errors = amj::errors;
namespace safe = amj::safe;
namespace this_thread = std::this_thread;

// Own the entire native/JS lifetime in one place. Construct this empty object
// before creating resources, then put each factory result directly in its field.
// Exceptions during subsequent setup automatically tear down the populated fields
// in dependency order. Service carriers are weak; ConsoleSink's borrowed carrier
// is finalized before its owner is destroyed.
//
// Use and destroy on the constructing thread, outside JS/native callbacks. Stop
// delivering application JS before shutdown. External JS values/borrows must end
// before shutdown, and host-specific handles must already have been closed.
// Do not move resources out or resume execution after shutdown.
struct Runtime {
    // FetchClient borrows this error storage, which outlives all owned resources.
    errors::Error pendingError = {};
    safe::Owned<safe::UvLoop> uvLoop = {};
    safe::Owned<safe::QuickJSRuntime> quickJSRuntime = {};
    safe::Owned<safe::QuickJSContext> quickJSContext = {};
    safe::Owned<ConsoleSink> consoleSink = {};
    safe::Owned<Timeout> timeout = {};
    safe::Owned<Crypto> crypto = {};
    safe::Owned<FetchClient> fetchClient = {};

    Runtime() noexcept : ownerThreadID(this_thread::get_id()) {}
    ~Runtime() noexcept;
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;
    Runtime(Runtime&&) = delete;
    Runtime& operator=(Runtime&&) = delete;

    // Idempotent and safe after partial initialization. Does not run application
    // JS or discard pendingError; waits for native-only deferred cleanup.
    void shutdown() noexcept;

private:
    std::thread::id ownerThreadID = {};
    bool shuttingDown = false;
};

} // namespace amj::javascript
