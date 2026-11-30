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
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace amj::javascript {
namespace errors = amj::errors;
namespace safe = amj::safe;
namespace this_thread = std::this_thread;

namespace {

std::mutex timeoutClassIDMutex = {};
// Startup allocation failure may terminate.
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
std::map<JSRuntime*, JSClassID> timeoutClassIDMap = {};

struct TimerData {
    safe::Borrowed<Timeout> timeout = {};
    int32_t timerID = 0;
};

} // namespace

Timeout::Timer::~Timer() {
    close();
}

void Timeout::Timer::close() {
    uvTimerHandle.reset();
}

std::expected<safe::Owned<Timeout>, errors::Error>
Timeout::create(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    safe::Borrowed<safe::UvLoop> uvLoop, std::function<void(JSContext*)> jsExecutePendingJobs) {
    if (!quickJSContext || !uvLoop || !jsExecutePendingJobs) {
        return std::unexpected(errors::Error{
            .errorCode = std::make_error_code(std::errc::invalid_argument),
            .errorMessage = std::make_shared<const std::string>(
                "Timeout.create: missing context, loop, or completion hook"
            ),
        });
    }
    safe::Owned<Timeout> ownedTimeout(std::make_unique<Timeout>());
    Timeout* timeout = ownedTimeout.get();
    timeout->ownerThreadID = this_thread::get_id();
    timeout->quickJSContext = std::move(quickJSContext);
    timeout->uvLoop = std::move(uvLoop);
    timeout->jsExecutePendingJobs = std::move(jsExecutePendingJobs);
    return ownedTimeout;
}

Timeout::~Timeout() {
    shutdown();
}

void Timeout::shutdown() {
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

JSValue timeoutSet(JSContext* jsContext, JSValueConst /* thisValue */, int argc, JSValueConst* argv,
    safe::Borrowed<Timeout> borrowedTimeout) {
    Timeout& timeout = *borrowedTimeout;
    try {
        if (this_thread::get_id() != timeout.ownerThreadID) {
            std::terminate(); // Even creating a JS exception requires the owner thread.
        }
        if (timeout.shuttingDown || jsContext != timeout.quickJSContext->nativeHandle) {
            return JS_ThrowInternalError(jsContext,
                "timeoutSet: wrong context or owner is shut down");
        }
        if (argc < 2) {
            return JS_ThrowTypeError(jsContext,
                "timeoutSet: requires at least 2 arguments (%d provided)", argc);
        }

        // Get callback function.
        if (!JS_IsFunction(jsContext, argv[0])) {
            return JS_ThrowTypeError(jsContext, "timeoutSet: arg0: callback not a function");
        }
        safe::QuickJSValue callback(
            safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)),
            JS_DupValue(jsContext, argv[0])
        );

        // Get delayMs number.
        if (!JS_IsNumber(argv[1])) {
            return JS_ThrowTypeError(jsContext, "timeoutSet: arg1: delay not a number");
        }
        double delayMs = 0.0;
        int status = JS_ToFloat64(jsContext, &delayMs, argv[1]);
        if (status < 0) {
            return JS_EXCEPTION;
        }
        if (!std::isfinite(delayMs) || std::floor(delayMs) != delayMs || delayMs < 0.0 ||
            delayMs > static_cast<double>((std::numeric_limits<int32_t>::max)())) {
            return JS_ThrowRangeError(jsContext, "timeoutSet: arg1: delay must be a positive "
                                                 "number within 32-bit signed integer range");
        }

        // Allocate the next unused positive timer ID, wrapping at INT32_MAX.
        while (true) {
            if (timeout.timerMap.size() >=
                static_cast<std::size_t>((std::numeric_limits<int32_t>::max)())) {
                return JS_ThrowRangeError(jsContext, "timeoutSet: timerIDs exhausted");
            }
            if (timeout.timerIDCounter == (std::numeric_limits<int32_t>::max)()) {
                timeout.timerIDCounter = 1;
            } else {
                timeout.timerIDCounter++;
            }
            if (timeout.timerMap.contains(timeout.timerIDCounter)) {
                continue;
            }
            break;
        }
        const int32_t timerID = timeout.timerIDCounter;

        safe::Any userData;
        const std::error_code errorCode = userData.assign(TimerData{
            .timeout = borrowedTimeout.borrow(),
            .timerID = timerID,
        });
        if (errorCode) {
            return JS_ThrowOutOfMemory(jsContext);
        }
        std::expected<safe::Owned<safe::UvTimerHandle>, std::error_code> timerResult =
            safe::UvTimerHandle::create(timeout.uvLoop.borrow(), std::move(userData));
        if (!timerResult.has_value()) {
            return JS_ThrowInternalError(jsContext, "timeoutSet: timer creation: %s",
                timerResult.error().message().c_str());
        }
        timeout.timerMap.try_emplace(timerID);
        Timeout::Timer& timer = timeout.timerMap.at(timerID);
        timer.callback = std::move(callback);
        timer.uvTimerHandle = std::move(timerResult.value());
        // Libuv caches loop time. Refresh it so delays start at registration,
        // even if the host has been executing JS for a long time this turn.
        uv_update_time(&timeout.uvLoop->nativeHandle);
        const auto uvTimerCallback = [](uv_timer_t* uvTimerHandle) noexcept {
            try {
                if (uvTimerHandle == nullptr || uvTimerHandle->data == nullptr) {
                    std::terminate();
                }
                const TimerData& timerData = static_cast<safe::Any*>(uvTimerHandle->data)
                                                 ->cast<safe::UvTimerHandle*>()
                                                 ->userData.cast<TimerData>();
                Timeout* timeout = timerData.timeout.get();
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
                timeout->jsExecutePendingJobs(timeout->quickJSContext->nativeHandle);
            } catch (...) {
                std::terminate();
            }
        };
        status = uv_timer_start(&timer.uvTimerHandle->nativeHandle, uvTimerCallback,
            static_cast<uint64_t>(delayMs), 0);
        if (status != 0) {
            timeout.timerMap.erase(timerID);
            return JS_ThrowInternalError(jsContext, "timeoutSet: uv_timer_start: %s",
                uv_strerror(status));
        }
        return JS_NewInt32(jsContext, timerID);
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(jsContext);
    } catch (const std::exception& exception) {
        if (JS_HasException(jsContext)) {
            return JS_EXCEPTION;
        }
        return JS_ThrowInternalError(jsContext, "timeoutSet: %s", exception.what());
    } catch (...) {
        return JS_ThrowInternalError(jsContext, "timeoutSet: unexpected native failure");
    }
}

JSValue timeoutClear(JSContext* jsContext, JSValueConst /* thisValue */, int argc,
    JSValueConst* argv, safe::Borrowed<Timeout> borrowedTimeout) {
    Timeout& timeout = *borrowedTimeout;
    try {
        if (this_thread::get_id() != timeout.ownerThreadID) {
            std::terminate();
        }
        if (timeout.shuttingDown || jsContext != timeout.quickJSContext->nativeHandle) {
            return JS_ThrowInternalError(jsContext,
                "timeoutClear: wrong context or owner is shut down");
        }
        if (argc < 1) {
            return JS_ThrowTypeError(jsContext, "timeoutClear: requires 1 argument (%d provided)",
                argc);
        }

        // Get timerID number.
        if (!JS_IsNumber(argv[0])) {
            return JS_ThrowTypeError(jsContext, "timeoutClear: arg0: timerID not a number");
        }
        double timerID = 0.0;
        const int status = JS_ToFloat64(jsContext, &timerID, argv[0]);
        if (status < 0) {
            return JS_EXCEPTION;
        }
        if (!std::isfinite(timerID) || std::floor(timerID) != timerID || timerID < 0.0 ||
            timerID > static_cast<double>((std::numeric_limits<int32_t>::max)())) {
            return JS_UNDEFINED;
        }
        const int32_t timerIDInt32 = static_cast<int32_t>(timerID);

        timeout.timerMap.erase(timerIDInt32);
        return JS_UNDEFINED;
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(jsContext);
    } catch (const std::exception& exception) {
        if (JS_HasException(jsContext)) {
            return JS_EXCEPTION;
        }
        return JS_ThrowInternalError(jsContext, "timeoutClear: %s", exception.what());
    } catch (...) {
        return JS_ThrowInternalError(jsContext, "timeoutClear: unexpected native failure");
    }
}

JSModuleDef* createTimeoutImplModule(JSContext* jsContext,
    safe::Borrowed<Timeout> borrowedTimeout) {
    Timeout& timeout = *borrowedTimeout;
    try {
        if (this_thread::get_id() != timeout.ownerThreadID) {
            std::terminate();
        }
        if (timeout.shuttingDown || jsContext != timeout.quickJSContext->nativeHandle) {
            JS_ThrowInternalError(jsContext,
                "createTimeoutImplModule: wrong context or owner is shut down");
            return nullptr;
        }

        // Get the jsRuntime and timeoutClassID.
        JSRuntime* jsRuntime = JS_GetRuntime(jsContext);
        JSClassID timeoutClassID = 0;
        {
            const std::lock_guard<std::mutex> lock(timeoutClassIDMutex);
            if (timeoutClassIDMap.contains(jsRuntime)) {
                timeoutClassID = timeoutClassIDMap.at(jsRuntime);
            } else {
                JS_NewClassID(jsRuntime, &timeoutClassID);
                timeoutClassIDMap.insert_or_assign(jsRuntime, timeoutClassID);
                const auto jsRuntimeFinalizer = [](JSRuntime* jsRuntime, void* /* argument */) {
                    const std::lock_guard<std::mutex> lock(timeoutClassIDMutex);
                    timeoutClassIDMap.erase(jsRuntime);
                };
                const int status = JS_AddRuntimeFinalizer(jsRuntime, jsRuntimeFinalizer, nullptr);
                if (status < 0) {
                    timeoutClassIDMap.erase(jsRuntime);
                    throw std::bad_alloc();
                }
            }
        }

        // Register the timeoutClassID if not already registered so that
        // JS_SetOpaque and JS_GetOpaque can work.
        if (!JS_IsRegisteredClass(jsRuntime, timeoutClassID)) {
            const JSClassDef jsClassDef = {
                .class_name = "Timeout",
                .finalizer =
                    [](JSRuntime* /* jsRuntime */, JSValue value) noexcept {
                        delete static_cast<safe::Any*>(JS_GetOpaque(value, JS_GetClassID(value)));
                    },
                .gc_mark = nullptr, // Callback references belong to the host-owned Timeout.
                .call = nullptr,
                .exotic = nullptr,
            };
            const int status = JS_NewClass(jsRuntime, timeoutClassID, &jsClassDef);
            if (status < 0) {
                JS_ThrowOutOfMemory(jsContext);
                return nullptr;
            }
        }

        // Create a modulePrivateValue JSValue and assign the Timeout* to it.
        safe::QuickJSValue modulePrivateValue(
            safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)),
            JS_NewObjectProtoClass(jsContext, JS_NULL, timeoutClassID)
        );
        if (JS_IsException(modulePrivateValue.get())) {
            return nullptr;
        }
        std::unique_ptr<safe::Any> userData = std::make_unique<safe::Any>();
        const std::error_code errorCode = userData->assign(borrowedTimeout.borrow());
        if (errorCode) {
            JS_ThrowOutOfMemory(jsContext);
            return nullptr;
        }
        int status = JS_SetOpaque(modulePrivateValue.get(), userData.get());
        if (status < 0) {
            JS_ThrowInternalError(jsContext, "Could not attach Timeout");
            return nullptr;
        }

        std::ignore = userData.release();

        // Define the function entries to register.
        struct FunctionEntry {
            const char* name = nullptr;
            JSValue (*function)(JSContext*, JSValueConst, int, JSValueConst*,
                safe::Borrowed<Timeout>) = nullptr;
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
        JSModuleDef* jsModuleDef = JS_NewCModule(jsContext, "amj:timeout_impl",
            [](JSContext* jsContext, JSModuleDef* jsModuleDef) -> int {
                // Extract the modulePrivateValue from the jsContext.
                const safe::QuickJSValue modulePrivateValue(
                    safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)),
                    JS_GetModulePrivateValue(jsContext, jsModuleDef)
                );
                if (JS_IsException(modulePrivateValue.get())) {
                    return -1;
                }

                const auto jsCFunctionData = [](JSContext* jsContext, JSValueConst thisValue,
                                                 int argc, JSValueConst* argv, int magic,
                                                 JSValueConst* functionData) -> JSValue {
                    // QuickJS retains the JS carrier, which borrows the native Timeout.
                    const void* timeoutData =
                        JS_GetOpaque2(jsContext, functionData[0], JS_GetClassID(functionData[0]));
                    if (timeoutData == nullptr) {
                        return JS_EXCEPTION;
                    }
                    const safe::Borrowed<Timeout>& borrowedTimeout =
                        static_cast<const safe::Any*>(timeoutData)->cast<safe::Borrowed<Timeout>>();
                    if (magic < 0 || static_cast<std::size_t>(magic) >= functionEntries.size()) {
                        return JS_ThrowInternalError(jsContext, "Invalid timeout function index");
                    }
                    return functionEntries.at(static_cast<std::size_t>(magic))
                        .function(jsContext, thisValue, argc, argv, borrowedTimeout.borrow());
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
            const int status = JS_AddModuleExport(jsContext, jsModuleDef, functionEntry.name);
            if (status < 0) {
                return nullptr;
            }
        }

        status = JS_SetModulePrivateValue(jsContext, jsModuleDef, modulePrivateValue.release());
        if (status < 0) {
            return nullptr;
        }
        return jsModuleDef;
    } catch (const std::bad_alloc&) {
        JS_ThrowOutOfMemory(jsContext);
        return nullptr;
    } catch (const std::exception& exception) {
        if (!JS_HasException(jsContext)) {
            JS_ThrowInternalError(jsContext, "createTimeoutImplModule: %s", exception.what());
        }
        return nullptr;
    } catch (...) {
        if (!JS_HasException(jsContext)) {
            JS_ThrowInternalError(jsContext, "createTimeoutImplModule: unexpected native failure");
        }
        return nullptr;
    }
}

} // namespace amj::javascript
