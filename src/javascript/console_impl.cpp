#include "console_impl.hpp"

#include "javascript.hpp"
#include "safe/quickjs.hpp"
#include "safe/safe.hpp"

#include <quickjs.h>

#include <exception>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <utility>

namespace amj::javascript {
namespace safe = amj::safe;

JSValue consoleWrite(JSContext* nativeContext, JSValueConst /* thisValue */, int argc,
    JSValueConst* argv, int /* magic */, JSValueConst* functionData) {
    const safe::Borrowed<safe::QuickJSContext> quickJSContext =
        safe::QuickJSContext::borrow(nativeContext);
    try {
        if (argc < 2) {
            return JS_ThrowTypeError(quickJSContext->nativeHandle,
                "consoleWrite requires a level and text");
        }
        if (!JS_IsString(argv[0]) || !JS_IsString(argv[1])) {
            return JS_ThrowTypeError(quickJSContext->nativeHandle,
                "consoleWrite level and text must be strings");
        }
        const std::optional<std::string> level = jsToString(quickJSContext.borrow(), argv[0]);
        if (!level.has_value()) {
            return JS_EXCEPTION;
        }
        ConsoleData consoleData;
        if (level.value() == "log") {
            consoleData.level = ConsoleLevel::Log;
        } else if (level.value() == "debug") {
            consoleData.level = ConsoleLevel::Debug;
        } else if (level.value() == "info") {
            consoleData.level = ConsoleLevel::Info;
        } else if (level.value() == "warn") {
            consoleData.level = ConsoleLevel::Warn;
        } else if (level.value() == "error") {
            consoleData.level = ConsoleLevel::Error;
        } else {
            return JS_ThrowTypeError(quickJSContext->nativeHandle,
                "consoleWrite level must be log, debug, info, warn, or error");
        }
        const std::optional<std::string> text = jsToString(quickJSContext.borrow(), argv[1]);
        if (!text.has_value()) {
            return JS_EXCEPTION;
        }
        consoleData.text = text.value();
        const void* consoleDataPointer = JS_GetOpaque2(quickJSContext->nativeHandle,
            functionData[0], JS_GetClassID(functionData[0]));
        if (consoleDataPointer == nullptr) {
            return JS_EXCEPTION;
        }
        const safe::Borrowed<ConsoleSink> consoleSink =
            static_cast<const safe::Any*>(consoleDataPointer)
                ->cast<safe::Borrowed<ConsoleSink>>()
                .borrow();
        consoleSink->callback(consoleData);
        return JS_UNDEFINED;
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(quickJSContext->nativeHandle);
    } catch (const std::exception& exception) {
        return JS_ThrowInternalError(quickJSContext->nativeHandle, "consoleWrite: %s",
            exception.what());
    } catch (...) {
        return JS_ThrowInternalError(quickJSContext->nativeHandle,
            "consoleWrite: unexpected native failure");
    }
}

JSModuleDef* createConsoleImplModule(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    safe::Borrowed<ConsoleSink> consoleSink) {
    try {
        if (!consoleSink->callback) {
            JS_ThrowTypeError(quickJSContext->nativeHandle,
                "createConsoleImplModule requires a consoleSink callback");
            return nullptr;
        }

        // Each registration gets a runtime-local class ID; no global cache or
        // runtime-finalizer bookkeeping is needed for this native-only carrier.
        JSRuntime* jsRuntime = quickJSContext->quickJSRuntime->nativeHandle;
        JSClassID consoleClassID = 0;
        JS_NewClassID(jsRuntime, &consoleClassID);
        const JSClassDef jsClassDef = {
            .class_name = "ConsoleSink",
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
        int status = JS_NewClass(jsRuntime, consoleClassID, &jsClassDef);
        if (status < 0) {
            JS_ThrowOutOfMemory(quickJSContext->nativeHandle);
            return nullptr;
        }
        safe::QuickJSValue modulePrivateValue(quickJSContext.borrow(),
            JS_NewObjectProtoClass(quickJSContext->nativeHandle, JS_NULL, consoleClassID));
        if (JS_IsException(modulePrivateValue.get())) {
            return nullptr;
        }
        std::unique_ptr<safe::Any> userData = std::make_unique<safe::Any>(consoleSink.borrow());
        status = modulePrivateValue.attachOpaque(std::move(userData));
        if (status < 0) {
            JS_ThrowInternalError(quickJSContext->nativeHandle, "Could not attach console sink");
            return nullptr;
        }

        JSModuleDef* jsModuleDef = JS_NewCModule(quickJSContext->nativeHandle, "amj:console_impl",
            [](JSContext* nativeContext, JSModuleDef* jsModuleDef) -> int {
                const safe::Borrowed<safe::QuickJSContext> quickJSContext =
                    safe::QuickJSContext::borrow(nativeContext);
                const safe::QuickJSValue modulePrivateValue(quickJSContext.borrow(),
                    JS_GetModulePrivateValue(quickJSContext->nativeHandle, jsModuleDef));
                if (JS_IsException(modulePrivateValue.get())) {
                    return -1;
                }
                JSValueConst functionData = modulePrivateValue.get();
                safe::QuickJSValue function(quickJSContext.borrow(),
                    JS_NewCFunctionData(quickJSContext->nativeHandle, consoleWrite, 2, 0, 1,
                        &functionData));
                if (JS_IsException(function.get())) {
                    return -1;
                }
                const JSValue name =
                    JS_NewStringLen(quickJSContext->nativeHandle, "consoleWrite", 12);
                if (JS_IsException(name)) {
                    return -1;
                }
                if (JS_DefinePropertyValueStr(quickJSContext->nativeHandle, function.get(), "name",
                        name, JS_PROP_CONFIGURABLE) < 0) {
                    return -1;
                }
                // SetModuleExport consumes function on both success and failure.
                return JS_SetModuleExport(quickJSContext->nativeHandle, jsModuleDef, "consoleWrite",
                    function.release());
            });
        if (jsModuleDef == nullptr) {
            return nullptr;
        }
        status = JS_AddModuleExport(quickJSContext->nativeHandle, jsModuleDef, "consoleWrite");
        if (status < 0) {
            return nullptr;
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
        JS_ThrowInternalError(quickJSContext->nativeHandle, "createConsoleImplModule: %s",
            exception.what());
        return nullptr;
    } catch (...) {
        JS_ThrowInternalError(quickJSContext->nativeHandle,
            "createConsoleImplModule: unexpected native failure");
        return nullptr;
    }
}

} // namespace amj::javascript
