#pragma once

#include "safe/safe.hpp"

#include <quickjs.h>

#include <cstdint>
#include <functional>
#include <string>

namespace amj::javascript {
namespace safe = amj::safe;

enum class ConsoleLevel : std::uint8_t {
    Log,
    Debug,
    Info,
    Warn,
    Error,
};

struct ConsoleData {
    ConsoleLevel level = {};
    std::string text = "";
};

struct ConsoleSink {
    std::function<void(ConsoleData)> callback = {};
    safe::Borrower borrowers = {};

    ConsoleSink() = default;
    ~ConsoleSink();
    ConsoleSink(const ConsoleSink&) = delete;
    ConsoleSink& operator=(const ConsoleSink&) = delete;
    ConsoleSink(ConsoleSink&&) = delete;
    ConsoleSink& operator=(ConsoleSink&&) = delete;

    [[nodiscard]] ConsoleSink* get() const noexcept;
    [[nodiscard]] safe::Borrowed<ConsoleSink> borrow() noexcept;
};

// JS arguments: level (log/debug/info/warn/error) and already-formatted text.
// Returns undefined, or JS_EXCEPTION. Borrows the ConsoleSink carrier retained
// in functionData[0] by the module's JS_NewCFunctionData binding.
JSValue consoleWrite(JSContext* jsContext, JSValueConst thisValue, int argc, JSValueConst* argv,
    int magic, JSValueConst* functionData);

// Registers amj:console_impl, exporting consoleWrite(level, text).
// Accepts only the levels log/debug/info/warn/error and already-formatted text;
// forwards one owned message per call without adding a newline or formatting.
//
// Borrows consoleSink, including on failure; never deletes it. The host keeps
// ConsoleSink at a stable address through context/runtime destruction.
// Captures must contain only native data, not JS references, and their dependencies
// must remain valid through callback destruction. consoleSink.callback must be nonempty.
// Its callback must return promptly and not throw, execute JS, or destroy the
// context/runtime. Calls occur on the JS owner thread. No asynchronous cleanup
// is needed: stop JS calls before destroying the sink. The host may enqueue
// messages for delivery on another thread.
// Unexpected C++ exceptions are converted to pending JS exceptions.
//
// Call once per context before loading consumers. Returns an engine-managed
// module, or nullptr with a pending exception. No globals are installed.
JSModuleDef* createConsoleImplModule(JSContext* jsContext, ConsoleSink& consoleSink);

} // namespace amj::javascript
