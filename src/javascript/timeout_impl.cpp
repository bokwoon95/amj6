#include "timeout_impl.hpp"

#include "errors/errors.hpp"
#include "safe/quickjs.hpp"
#include "safe/safe.hpp"
#include "safe/uv.hpp"

#include <quickjs.h>
#include <uv.h>

#include <cmath>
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
#include <source_location>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace amj::javascript {
namespace errors = amj::errors;
namespace safe = amj::safe;
namespace this_thread = std::this_thread;

namespace {

// Class registration spans runtimes and threads; this mutex protects the mutable registry.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::mutex timeoutClassIDMutex = {};
// Entries are added on registration and removed on runtime finalization, under the mutex.
// Startup allocation failure may terminate.
// NOLINTNEXTLINE(bugprone-throwing-static-initialization, cppcoreguidelines-avoid-non-const-global-variables)
std::map<JSRuntime*, JSClassID> timeoutClassIDMap = {};

struct TimerData {
    safe::Weak<Timeout> timeout = {};

    int32_t timerID = 0;
};

} // namespace

Timeout::Timer::~Timer() {
    close();
}

void Timeout::Timer::close() noexcept {
    uvTimerHandle.reset();
}

std::expected<safe::Owned<Timeout>, errors::Error> Timeout::create(
    safe::Borrowed<safe::QuickJSContext> quickJSContext, safe::Borrowed<safe::UvLoop> uvLoop,
    std::function<void(safe::Borrowed<safe::QuickJSContext>)> jsExecutePendingJobs
) {
    if (!quickJSContext || !uvLoop || !jsExecutePendingJobs) {
        return std::unexpected(errors::Error{
            .errorCode = std::make_error_code(std::errc::invalid_argument),
            .errorMessage = std::make_shared<const std::string>(
                "Timeout.create: missing context, loop, or completion hook"
            ),
        });
    }
    safe::Owned<Timeout> timeout(std::make_unique<Timeout>());
    timeout->ownerThreadID = this_thread::get_id();
    timeout->quickJSContext = std::move(quickJSContext);
    timeout->uvLoop = std::move(uvLoop);
    timeout->jsExecutePendingJobs = std::move(jsExecutePendingJobs);
    return timeout;
}

Timeout::~Timeout() {
    shutdown();
}

void Timeout::shutdown() noexcept {
    if (ownerThreadID != std::thread::id()) {
        if (this_thread::get_id() != ownerThreadID) {
            std::terminate();
        }
    }
    if (shuttingDown) {
        return; // Safe even after the context/runtime have been destroyed.
    }
    shuttingDown = true;
    timerMap.clear();
    quickJSContext.reset();
    uvLoop.reset();
}

JSValue timeoutSet(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    JSValueConst /* thisValue */, int argc, JSValueConst* argv, safe::Borrowed<Timeout> timeout) {
    try {
        if (this_thread::get_id() != timeout->ownerThreadID) {
            std::terminate(); // Even creating a JS exception requires the owner thread.
        }
        if (timeout->shuttingDown ||
            quickJSContext->nativeHandle != timeout->quickJSContext->nativeHandle) {
            return JS_ThrowInternalError(quickJSContext->nativeHandle,
                "timeoutSet: wrong context or owner is shut down");
        }
        if (argc < 2) {
            return JS_ThrowTypeError(quickJSContext->nativeHandle,
                "timeoutSet: requires at least 2 arguments (%d provided)", argc);
        }

        // Get callback function.
        if (!JS_IsFunction(quickJSContext->nativeHandle, argv[0])) {
            return JS_ThrowTypeError(quickJSContext->nativeHandle,
                "timeoutSet: arg0: callback not a function");
        }
        safe::QuickJSValue callback(quickJSContext.borrow(),
            JS_DupValue(quickJSContext->nativeHandle, argv[0]));

        // Get delayMs number.
        if (!JS_IsNumber(argv[1])) {
            return JS_ThrowTypeError(quickJSContext->nativeHandle,
                "timeoutSet: arg1: delay not a number");
        }
        double delayMs = 0.0;
        int status = JS_ToFloat64(quickJSContext->nativeHandle, &delayMs, argv[1]);
        if (status < 0) {
            return JS_EXCEPTION;
        }
        if (!std::isfinite(delayMs) || std::floor(delayMs) != delayMs || delayMs < 0.0 ||
            delayMs > static_cast<double>((std::numeric_limits<int32_t>::max)())) {
            return JS_ThrowRangeError(quickJSContext->nativeHandle,
                "timeoutSet: arg1: delay must be a positive "
                "number within 32-bit signed integer range");
        }

        // Allocate the next unused positive timer ID, wrapping at INT32_MAX.
        while (true) {
            if (timeout->timerMap.size() >=
                static_cast<std::size_t>((std::numeric_limits<int32_t>::max)())) {
                return JS_ThrowRangeError(quickJSContext->nativeHandle,
                    "timeoutSet: timerIDs exhausted");
            }
            if (timeout->timerIDCounter == (std::numeric_limits<int32_t>::max)()) {
                timeout->timerIDCounter = 1;
            } else {
                timeout->timerIDCounter++;
            }
            if (timeout->timerMap.contains(timeout->timerIDCounter)) {
                continue;
            }
            break;
        }
        const int32_t timerID = timeout->timerIDCounter;

        safe::Any userData(TimerData{
            .timeout = timeout.weak(),
            .timerID = timerID,
        });
        std::expected<safe::Owned<safe::UvTimerHandle>, std::error_code> timerResult =
            safe::UvTimerHandle::create(timeout->uvLoop.borrow(), std::move(userData));
        if (!timerResult.has_value()) {
            return JS_ThrowInternalError(quickJSContext->nativeHandle,
                "timeoutSet: timer creation: %s", timerResult.error().message().c_str());
        }
        // Until the timer ID is returned, abandoning setup must cancel any
        // published registration. Declare this before insertion so even an
        // exception immediately after insertion rolls the registration back.
        safe::ScopeExit rollback([&]() noexcept {
            timeout->timerMap.erase(timerID);
        });
        timeout->timerMap.try_emplace(timerID);
        Timeout::Timer& timer = timeout->timerMap.at(timerID);
        timer.callback = std::move(callback);
        timer.uvTimerHandle = std::move(timerResult.value());
        // Libuv caches loop time. Refresh it so delays start at registration,
        // even if the host has been executing JS for a long time this turn.
        uv_update_time(&timeout->uvLoop->nativeHandle);
        const auto uvTimerCallback = [](uv_timer_t* uvTimerHandle) noexcept {
            try {
                if (uvTimerHandle == nullptr || uvTimerHandle->data == nullptr) {
                    std::terminate();
                }
                const TimerData& timerData = static_cast<safe::Any*>(uvTimerHandle->data)
                                                 ->cast<safe::UvTimerHandle*>()
                                                 ->userData.cast<TimerData>();
                // Stored registrations are weak; only an executing callback
                // registers a borrow. Closing the timer may clear TimerData.
                std::optional<safe::Borrowed<Timeout>> timeoutResult =
                    timerData.timeout.lock(std::source_location::current());
                if (!timeoutResult.has_value()) {
                    return;
                }
                const safe::Borrowed<Timeout> timeout = std::move(timeoutResult.value());
                const std::map<int32_t, Timeout::Timer>::node_type mapNode =
                    timeout->timerMap.extract(timerData.timerID);
                if (mapNode.empty()) {
                    std::terminate(); // An active timer must have a registration.
                }
                Timeout::Timer& timer = mapNode.mapped();

                // Schedule closure before invoking JS; no TimerData access follows.
                timer.close();

                // Call the callback and discard the result.
                const JSValue result = JS_Call(timeout->quickJSContext->nativeHandle,
                    timer.callback.get(), JS_UNDEFINED, 0, nullptr);
                JS_FreeValue(timeout->quickJSContext->nativeHandle, result);
                timer.callback.reset();

                // Let the host report any JS exceptions and execute pending Promise jobs.
                timeout->jsExecutePendingJobs(timeout->quickJSContext.borrow());
            } catch (...) {
                std::terminate();
            }
        };
        status = uv_timer_start(&timer.uvTimerHandle->nativeHandle, uvTimerCallback,
            static_cast<uint64_t>(delayMs), 0);
        if (status != 0) {
            return JS_ThrowInternalError(quickJSContext->nativeHandle,
                "timeoutSet: uv_timer_start: %s", uv_strerror(status));
        }
        const JSValue result = JS_NewInt32(quickJSContext->nativeHandle, timerID);
        rollback.release(); // The caller now owns cancellation via this timer ID.
        return result;
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(quickJSContext->nativeHandle);
    } catch (const std::exception& exception) {
        if (JS_HasException(quickJSContext->nativeHandle)) {
            return JS_EXCEPTION;
        }
        return JS_ThrowInternalError(quickJSContext->nativeHandle, "timeoutSet: %s",
            exception.what());
    } catch (...) {
        return JS_ThrowInternalError(quickJSContext->nativeHandle,
            "timeoutSet: unexpected native failure");
    }
}

JSValue timeoutClear(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    JSValueConst /* thisValue */, int argc, JSValueConst* argv, safe::Borrowed<Timeout> timeout) {
    try {
        if (this_thread::get_id() != timeout->ownerThreadID) {
            std::terminate();
        }
        if (timeout->shuttingDown ||
            quickJSContext->nativeHandle != timeout->quickJSContext->nativeHandle) {
            return JS_ThrowInternalError(quickJSContext->nativeHandle,
                "timeoutClear: wrong context or owner is shut down");
        }
        if (argc < 1) {
            return JS_ThrowTypeError(quickJSContext->nativeHandle,
                "timeoutClear: requires 1 argument (%d provided)", argc);
        }

        // Get timerID number.
        if (!JS_IsNumber(argv[0])) {
            return JS_ThrowTypeError(quickJSContext->nativeHandle,
                "timeoutClear: arg0: timerID not a number");
        }
        double timerID = 0.0;
        const int status = JS_ToFloat64(quickJSContext->nativeHandle, &timerID, argv[0]);
        if (status < 0) {
            return JS_EXCEPTION;
        }
        if (!std::isfinite(timerID) || std::floor(timerID) != timerID || timerID < 0.0 ||
            timerID > static_cast<double>((std::numeric_limits<int32_t>::max)())) {
            return JS_UNDEFINED;
        }
        const int32_t timerIDInt32 = static_cast<int32_t>(timerID);

        timeout->timerMap.erase(timerIDInt32);
        return JS_UNDEFINED;
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(quickJSContext->nativeHandle);
    } catch (const std::exception& exception) {
        if (JS_HasException(quickJSContext->nativeHandle)) {
            return JS_EXCEPTION;
        }
        return JS_ThrowInternalError(quickJSContext->nativeHandle, "timeoutClear: %s",
            exception.what());
    } catch (...) {
        return JS_ThrowInternalError(quickJSContext->nativeHandle,
            "timeoutClear: unexpected native failure");
    }
}

JSModuleDef* createTimeoutImplModule(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    safe::Borrowed<Timeout> timeout) {
    try {
        if (this_thread::get_id() != timeout->ownerThreadID) {
            std::terminate();
        }
        if (timeout->shuttingDown ||
            quickJSContext->nativeHandle != timeout->quickJSContext->nativeHandle) {
            JS_ThrowInternalError(quickJSContext->nativeHandle,
                "createTimeoutImplModule: wrong context or owner is shut down");
            return nullptr;
        }

        // Get the jsRuntime and timeoutClassID.
        JSRuntime* jsRuntime = quickJSContext->quickJSRuntime->nativeHandle;
        JSClassID timeoutClassID = 0;
        {
            const std::lock_guard<std::mutex> lock(timeoutClassIDMutex);
            if (timeoutClassIDMap.contains(jsRuntime)) {
                timeoutClassID = timeoutClassIDMap.at(jsRuntime);
            } else {
                JS_NewClassID(jsRuntime, &timeoutClassID);
                safe::ScopeExit rollback([&]() noexcept {
                    timeoutClassIDMap.erase(jsRuntime);
                });
                timeoutClassIDMap.insert_or_assign(jsRuntime, timeoutClassID);
                const auto jsRuntimeFinalizer = [](JSRuntime* jsRuntime, void* /* argument */) {
                    const std::lock_guard<std::mutex> lock(timeoutClassIDMutex);
                    timeoutClassIDMap.erase(jsRuntime);
                };
                const int status = JS_AddRuntimeFinalizer(jsRuntime, jsRuntimeFinalizer, nullptr);
                if (status < 0) {
                    throw std::bad_alloc();
                }
                rollback.release(); // The runtime finalizer now removes the entry.
            }
        }

        // Register the timeoutClassID if not already registered so that
        // JS_SetOpaque and JS_GetOpaque can work.
        if (!JS_IsRegisteredClass(jsRuntime, timeoutClassID)) {
            const JSClassDef jsClassDef = {
                .class_name = "Timeout",
                .finalizer =
                    [](JSRuntime* /* jsRuntime */, JSValue value) noexcept {
                        // attachOpaque() transfers the Any allocation to this JS object's
                        // finalizer. Delete only the carrier; its payload does not own the host
                        // service. NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
                        delete static_cast<safe::Any*>(JS_GetOpaque(value, JS_GetClassID(value)));
                    },
                .gc_mark = nullptr, // Callback references belong to the host-owned Timeout.
                .call = nullptr,
                .exotic = nullptr,
            };
            const int status = JS_NewClass(jsRuntime, timeoutClassID, &jsClassDef);
            if (status < 0) {
                JS_ThrowOutOfMemory(quickJSContext->nativeHandle);
                return nullptr;
            }
        }

        // The carrier holds a weak reference to Timeout.
        safe::QuickJSValue modulePrivateValue(quickJSContext.borrow(),
            JS_NewObjectProtoClass(quickJSContext->nativeHandle, JS_NULL, timeoutClassID));
        if (JS_IsException(modulePrivateValue.get())) {
            return nullptr;
        }
        std::unique_ptr<safe::Any> userData = std::make_unique<safe::Any>(timeout.weak());
        int status = modulePrivateValue.attachOpaque(std::move(userData));
        if (status < 0) {
            JS_ThrowInternalError(quickJSContext->nativeHandle, "Could not attach Timeout");
            return nullptr;
        }

        // Define the function entries to register.
        struct FunctionEntry {
            const char* name = nullptr;

            JSValue (*function)(safe::Borrowed<safe::QuickJSContext>, JSValueConst, int,
                JSValueConst*, safe::Borrowed<Timeout>) = nullptr;

            int argc = 0;
        };
        static const std::vector<FunctionEntry> functionEntries = {
            {
                .name = "timeoutSet",
                .function = timeoutSet,
                .argc = 2,
            },
            {
                .name = "timeoutClear",
                .function = timeoutClear,
                .argc = 1,
            },
        };

        // Create a new JS module.
        JSModuleDef* jsModuleDef = JS_NewCModule(quickJSContext->nativeHandle, "amj:timeout_impl",
            [](JSContext* jsContext, JSModuleDef* jsModuleDef) -> int {
                const safe::Borrowed<safe::QuickJSContext> quickJSContext =
                    safe::QuickJSContext::borrow(jsContext);
                // Extract the modulePrivateValue from the jsContext.
                const safe::QuickJSValue modulePrivateValue(quickJSContext.borrow(),
                    JS_GetModulePrivateValue(jsContext, jsModuleDef));
                if (JS_IsException(modulePrivateValue.get())) {
                    return -1;
                }

                const auto jsCFunctionData = [](JSContext* jsContext, JSValueConst thisValue,
                                                 int argc, JSValueConst* argv, int magic,
                                                 JSValueConst* functionData) -> JSValue {
                    const safe::Borrowed<safe::QuickJSContext> quickJSContext =
                        safe::QuickJSContext::borrow(jsContext);
                    // QuickJS retains a carrier with a weak reference to Timeout.
                    const void* timeoutData =
                        JS_GetOpaque2(jsContext, functionData[0], JS_GetClassID(functionData[0]));
                    if (timeoutData == nullptr) {
                        return JS_EXCEPTION;
                    }
                    std::optional<safe::Borrowed<Timeout>> timeoutResult =
                        static_cast<const safe::Any*>(timeoutData)
                            ->cast<safe::Weak<Timeout>>()
                            .lock(std::source_location::current());
                    if (!timeoutResult.has_value()) {
                        return JS_ThrowInternalError(jsContext, "Timeout owner has expired");
                    }
                    const safe::Borrowed<Timeout> timeout = std::move(timeoutResult.value());
                    if (magic < 0 || static_cast<std::size_t>(magic) >= functionEntries.size()) {
                        return JS_ThrowInternalError(jsContext, "Invalid timeout function index");
                    }
                    return functionEntries.at(static_cast<std::size_t>(magic))
                        .function(quickJSContext.borrow(), thisValue, argc, argv, timeout.borrow());
                };
                std::vector<JSValue> functionData = {modulePrivateValue.get()};
                for (std::size_t index = 0; index < functionEntries.size(); index++) {
                    const FunctionEntry& functionEntry = functionEntries.at(index);
                    const JSValue function = JS_NewCFunctionData(jsContext, jsCFunctionData,
                        functionEntry.argc, static_cast<int>(index),
                        static_cast<int>(functionData.size()), functionData.data());
                    if (JS_IsException(function)) {
                        return -1;
                    }
                    const int status =
                        JS_SetModuleExport(jsContext, jsModuleDef, functionEntry.name, function);
                    if (status < 0) {
                        return -1;
                    }
                }
                return 0;
            });
        if (jsModuleDef == nullptr) {
            return nullptr;
        }

        for (const FunctionEntry& functionEntry : functionEntries) {
            const int status =
                JS_AddModuleExport(quickJSContext->nativeHandle, jsModuleDef, functionEntry.name);
            if (status < 0) {
                return nullptr;
            }
        }

        status = JS_SetModulePrivateValue(quickJSContext->nativeHandle, jsModuleDef,
            modulePrivateValue.release());
        if (status < 0) {
            return nullptr;
        }
        return jsModuleDef;
    } catch (const std::bad_alloc&) {
        JS_ThrowOutOfMemory(quickJSContext->nativeHandle);
        return nullptr;
    } catch (const std::exception& exception) {
        if (!JS_HasException(quickJSContext->nativeHandle)) {
            JS_ThrowInternalError(quickJSContext->nativeHandle, "createTimeoutImplModule: %s",
                exception.what());
        }
        return nullptr;
    } catch (...) {
        if (!JS_HasException(quickJSContext->nativeHandle)) {
            JS_ThrowInternalError(quickJSContext->nativeHandle,
                "createTimeoutImplModule: unexpected native failure");
        }
        return nullptr;
    }
}

} // namespace amj::javascript
