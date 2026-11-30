#include "runtime.hpp"

#include "errors/errors.hpp"

#include <exception>
#include <memory>
#include <thread>

namespace amj::javascript {
namespace errors = amj::errors;
namespace this_thread = std::this_thread;

Runtime::Runtime()
    : pendingError(std::make_unique<errors::Error>()), ownerThreadID(this_thread::get_id()) {}

Runtime::~Runtime() noexcept {
    shutdown();
}

void Runtime::shutdown() noexcept {
    if (this_thread::get_id() != ownerThreadID) {
        std::terminate();
    }
    if (shuttingDown) {
        return;
    }
    shuttingDown = true;

    // Stop all registrations while QuickJS is still alive. Preserve deterministic
    // finalization order; ConsoleSink's carrier still holds a tracked borrow.
    if (fetchClient) {
        fetchClient->shutdown();
    }
    if (timeout) {
        timeout->shutdown();
    }
    if (crypto) {
        crypto->shutdown();
    }
    if (uvLoop) {
        uvLoop->shutdown();
    }

    // Finalize carriers before deleting services, then close the drained loop.
    // Empty fields make this same path safe after any failed setup operation.
    quickJSContext.reset();
    quickJSRuntime.reset();
    fetchClient.reset();
    crypto.reset();
    timeout.reset();
    consoleSink.reset();
    uvLoop.reset();
}

} // namespace amj::javascript
