#include "crypto_impl.hpp"

#include "errors/errors.hpp"
#include "javascript.hpp"
#include "safe/quickjs.hpp"
#include "safe/safe.hpp"
#include "safe/uv.hpp"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <quickjs.h>
#include <uv.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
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

struct DigestWork {
    uv_work_t uvWork = {};
    safe::Borrowed<Crypto> crypto = {};       // Only read/written on the owner thread.
    safe::Borrowed<safe::UvLoop> uvLoop = {}; // Retained through detached completion.
    const EVP_MD* digestType = nullptr;
    std::vector<uint8_t> input = {};
    std::array<unsigned char, EVP_MAX_MD_SIZE> output = {};
    unsigned int outputLength = 0;
    int digestStatus = 0;
    unsigned long opensslError = 0;
};

void digestDidFinish(uv_work_t* uvWork, int status) noexcept {
    try {
        if (uvWork == nullptr || uvWork->data == nullptr) {
            std::terminate();
        }
        const std::unique_ptr<safe::Any> userData(static_cast<safe::Any*>(uvWork->data));
        DigestWork& digestWork = userData->cast<DigestWork>();
        if (!digestWork.crypto) {
            return; // Shutdown detached this request; no JS dependencies remain.
        }
        const safe::Borrowed<Crypto>& crypto = digestWork.crypto;
        if (this_thread::get_id() != crypto->ownerThreadID) {
            std::terminate();
        }
        JSContext* jsContext = crypto->quickJSContext->nativeHandle;
        const std::map<uv_work_t*, safe::QuickJSValue>::node_type completionNode =
            crypto->pendingDigests.extract(uvWork);
        if (completionNode.empty()) {
            std::terminate();
        }
        const safe::QuickJSValue& completion = completionNode.mapped();
        // Keep the service borrow until the completion hook returns.

        JSValue outputValue = JS_EXCEPTION;
        try {
            if (status < 0) {
                throw std::runtime_error(uv_strerror(status));
            }
            if (digestWork.digestStatus != 1) {
                const char* reason = ERR_reason_error_string(digestWork.opensslError);
                if (reason != nullptr) {
                    throw std::runtime_error(reason);
                }
                throw std::runtime_error("OpenSSL digest failed");
            }
            if (digestWork.outputLength > digestWork.output.size()) {
                throw std::runtime_error("OpenSSL returned an invalid digest length");
            }
            outputValue =
                JS_NewArrayBufferCopy(jsContext, digestWork.output.data(), digestWork.outputLength);
        } catch (const std::bad_alloc&) {
            JS_ThrowOutOfMemory(jsContext);
        } catch (const std::exception& exception) {
            JS_ThrowInternalError(jsContext, "cryptoDigest: %s", exception.what());
        } catch (...) {
            JS_ThrowInternalError(jsContext, "cryptoDigest: unexpected native failure");
        }
        const safe::QuickJSValue output(
            safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)), outputValue
        );
        JSValue errorValue = JS_NULL;
        if (JS_IsException(output.get())) {
            errorValue = JS_GetException(jsContext);
            if (!setstringfield(jsContext, errorValue, "name", "OperationError")) {
                JS_FreeValue(jsContext, errorValue);
                errorValue = JS_GetException(jsContext);
            }
        }
        const safe::QuickJSValue error(
            safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)), errorValue
        );
        std::array<JSValue, 2> arguments = {error.get(), JS_NULL};
        if (!JS_IsException(output.get())) {
            arguments.at(1) = output.get();
        }
        {
            const safe::QuickJSValue result(
                safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)),
                JS_Call(jsContext, completion.get(), JS_UNDEFINED,
                    static_cast<int>(arguments.size()), arguments.data())
            );
        }
        crypto->jsExecutePendingJobs(jsContext);
    } catch (...) {
        // No C++ exception may escape a libuv callback or a throwing host hook.
        std::terminate();
    }
}

// Owns both the unsubmitted work and its completion registration. Abandoning
// setup (including by throwing) removes the registration before freeing work.
class DigestSubmission {
public:
    DigestSubmission(safe::Borrowed<Crypto> crypto, std::unique_ptr<safe::Any> userData,
        safe::QuickJSValue completion)
        : crypto(std::move(crypto)), userData(std::move(userData)) {
        if (this->userData == nullptr) {
            std::terminate();
        }
        uv_work_t* uvWork = &this->userData->cast<DigestWork>().uvWork;
        uvWork->data = this->userData.get();
        // This is the final potentially throwing operation in construction.
        // If insertion throws, member destructors free the still-unsubmitted work.
        this->crypto->pendingDigests.insert_or_assign(uvWork, std::move(completion));
        registered = true;
    }

    ~DigestSubmission() {
        if (registered) {
            // Erase the pointer-bearing registration while the work is still alive.
            crypto->pendingDigests.erase(&userData->cast<DigestWork>().uvWork);
        }
    }

    DigestSubmission(const DigestSubmission&) = delete;
    DigestSubmission& operator=(const DigestSubmission&) = delete;
    DigestSubmission(DigestSubmission&&) = delete;
    DigestSubmission& operator=(DigestSubmission&&) = delete;

    int submit(uv_work_cb doDigest) noexcept {
        if (!registered || userData == nullptr) {
            std::terminate();
        }
        const int status = uv_queue_work(&crypto->uvLoop->nativeHandle,
            &userData->cast<DigestWork>().uvWork, doDigest, digestDidFinish);
        if (status != 0) {
            return status; // Retain both cleanup obligations for the destructor.
        }
        // Native handoff: no throwing operations may intervene after submission.
        // digestDidFinish now owns freeing the work and removing the registration.
        std::ignore = userData.release();
        registered = false;
        return 0;
    }

private:
    safe::Borrowed<Crypto> crypto = {};
    std::unique_ptr<safe::Any> userData = nullptr;
    bool registered = false;
};

} // namespace

std::expected<safe::Owned<Crypto>, errors::Error>
Crypto::create(safe::Borrowed<safe::QuickJSContext> quickJSContext,
    safe::Borrowed<safe::UvLoop> uvLoop, std::function<void(JSContext*)> jsExecutePendingJobs) {
    if (!quickJSContext || !uvLoop || !jsExecutePendingJobs) {
        return std::unexpected(errors::Error{
            .errorCode = std::make_error_code(std::errc::invalid_argument),
            .errorMessage = std::make_shared<const std::string>(
                "Crypto requires a context, initialized loop, and completion hook"
            ),
        });
    }
    safe::Owned<Crypto> crypto(std::make_unique<Crypto>());
    crypto->ownerThreadID = this_thread::get_id();
    crypto->quickJSContext = std::move(quickJSContext);
    crypto->uvLoop = std::move(uvLoop);
    crypto->jsExecutePendingJobs = std::move(jsExecutePendingJobs);
    return crypto;
}

Crypto::~Crypto() {
    shutdown();
}

void Crypto::shutdown() noexcept {
    if (ownerThreadID != std::thread::id()) {
        if (this_thread::get_id() != ownerThreadID) {
            std::terminate();
        }
    }
    if (shuttingDown) {
        return; // Safe even after the context/runtime have been destroyed.
    }
    shuttingDown = true;
    // Detach service borrows before releasing JS values. Do not construct a
    // temporary map here: even an empty map can allocate on some platforms.
    for (const std::pair<uv_work_t* const, safe::QuickJSValue>& entry : pendingDigests) {
        DigestWork& digestWork = static_cast<safe::Any*>(entry.first->data)->cast<DigestWork>();
        digestWork.crypto.reset();
    }
    pendingDigests.clear();
    quickJSContext.reset();
    uvLoop.reset();
}

JSValue cryptoGetRandomValues(JSContext* jsContext, JSValueConst /* thisValue */, int argc,
    JSValueConst* argv) {
    try {
        const int arrayType = argc > 0 ? JS_GetTypedArrayType(argv[0]) : -1;
        if (arrayType < JS_TYPED_ARRAY_UINT8C || arrayType > JS_TYPED_ARRAY_BIG_UINT64) {
            safe::QuickJSValue error(
                safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)),
                JS_NewError(jsContext)
            );
            if (JS_IsException(error.get())) {
                return JS_EXCEPTION;
            }
            if (!setstringfield(jsContext, error.get(), "name", "TypeMismatchError") ||
                !setstringfield(jsContext, error.get(), "message",
                    "getRandomValues requires an integer typed array")) {
                return JS_EXCEPTION;
            }
            return JS_Throw(jsContext, error.release());
        }
        std::size_t byteOffset = 0;
        std::size_t byteLength = 0;
        const safe::QuickJSValue buffer(
            safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)),
            JS_GetTypedArrayBuffer(jsContext, argv[0], &byteOffset, &byteLength, nullptr)
        );
        if (JS_IsException(buffer.get())) {
            return JS_EXCEPTION;
        }
        if (!JS_IsArrayBuffer(buffer.get())) {
            return JS_ThrowTypeError(jsContext, "getRandomValues does not accept shared buffers");
        }
        const int immutable = JS_IsImmutableArrayBuffer(buffer.get());
        if (immutable < 0) {
            return JS_EXCEPTION;
        }
        if (immutable != 0) {
            return JS_ThrowTypeError(jsContext,
                "getRandomValues cannot modify an immutable buffer");
        }
        if (byteLength > 65536) {
            safe::QuickJSValue error(
                safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)),
                JS_NewError(jsContext)
            );
            if (JS_IsException(error.get())) {
                return JS_EXCEPTION;
            }
            if (!setstringfield(jsContext, error.get(), "name", "QuotaExceededError") ||
                !setstringfield(jsContext, error.get(), "message",
                    "getRandomValues exceeds 65536 bytes")) {
                return JS_EXCEPTION;
            }
            return JS_Throw(jsContext, error.release());
        }
        std::size_t bufferLength = 0;
        uint8_t* bytes = JS_GetArrayBuffer(jsContext, &bufferLength, buffer.get());
        if (bytes == nullptr && JS_HasException(jsContext)) {
            return JS_EXCEPTION;
        }
        if (byteOffset > bufferLength || byteLength > bufferLength - byteOffset) {
            return JS_ThrowTypeError(jsContext, "Invalid random array bounds");
        }
        if (byteLength != 0) {
            if (bytes == nullptr) {
                return JS_ThrowInternalError(jsContext, "Missing random array storage");
            }
            // Bounds are checked above; no JS call occurs while using this pointer.
            const int status =
                uv_random(nullptr, nullptr, bytes + byteOffset, byteLength, 0, nullptr);
            if (status != 0) {
                return JS_ThrowInternalError(jsContext, "getRandomValues: %s", uv_strerror(status));
            }
        }
        return JS_DupValue(jsContext, argv[0]);
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(jsContext);
    } catch (const std::exception& exception) {
        return JS_ThrowInternalError(jsContext, "getRandomValues: %s", exception.what());
    } catch (...) {
        return JS_ThrowInternalError(jsContext, "getRandomValues: unexpected native failure");
    }
}

JSValue cryptoDigest(JSContext* jsContext, JSValueConst /* thisValue */, int argc,
    JSValueConst* argv, safe::Borrowed<Crypto> crypto) {
    try {
        if (this_thread::get_id() != crypto->ownerThreadID) {
            std::terminate();
        }
        if (crypto->shuttingDown || jsContext != crypto->quickJSContext->nativeHandle) {
            return JS_ThrowInternalError(jsContext,
                "cryptoDigest: wrong context or service is shut down");
        }
        if (argc < 3 || !JS_IsString(argv[0]) ||
            JS_GetTypedArrayType(argv[1]) != JS_TYPED_ARRAY_UINT8 ||
            !JS_IsFunction(jsContext, argv[2])) {
            return JS_ThrowTypeError(jsContext,
                "cryptoDigest requires an algorithm, Uint8Array, and completion callback");
        }
        const std::optional<std::string> algorithm = jsstring(jsContext, argv[0]);
        if (!algorithm.has_value()) {
            return JS_EXCEPTION;
        }
        const EVP_MD* digestType = nullptr;
        if (algorithm.value() == "SHA-1") {
            digestType = EVP_sha1();
        } else if (algorithm.value() == "SHA-256") {
            digestType = EVP_sha256();
        } else if (algorithm.value() == "SHA-384") {
            digestType = EVP_sha384();
        } else if (algorithm.value() == "SHA-512") {
            digestType = EVP_sha512();
        } else {
            return JS_ThrowTypeError(jsContext, "Unsupported digest algorithm");
        }
        std::size_t byteOffset = 0;
        std::size_t byteLength = 0;
        const safe::QuickJSValue buffer(
            safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)),
            JS_GetTypedArrayBuffer(jsContext, argv[1], &byteOffset, &byteLength, nullptr)
        );
        if (JS_IsException(buffer.get())) {
            return JS_EXCEPTION;
        }
        if (!JS_IsArrayBuffer(buffer.get())) {
            return JS_ThrowTypeError(jsContext, "cryptoDigest does not accept shared buffers");
        }
        std::size_t bufferLength = 0;
        const uint8_t* bytes = JS_GetArrayBuffer(jsContext, &bufferLength, buffer.get());
        if (bytes == nullptr && JS_HasException(jsContext)) {
            return JS_EXCEPTION;
        }
        if (byteOffset > bufferLength || byteLength > bufferLength - byteOffset) {
            return JS_ThrowTypeError(jsContext, "Invalid digest input bounds");
        }
        DigestWork digestWork;
        digestWork.digestType = digestType;
        digestWork.input.resize(byteLength);
        if (byteLength != 0) {
            if (bytes == nullptr) {
                return JS_ThrowInternalError(jsContext, "Missing digest input storage");
            }
            // Snapshot the validated slice before returning or invoking any JS.
            std::copy_n(bytes + byteOffset, byteLength, digestWork.input.data());
        }
        digestWork.crypto = crypto.borrow();
        digestWork.uvLoop = crypto->uvLoop.borrow();
        std::unique_ptr<safe::Any> userData = std::make_unique<safe::Any>();
        const std::error_code errorCode = userData->assign(std::move(digestWork));
        if (errorCode) {
            return JS_ThrowOutOfMemory(jsContext);
        }
        safe::QuickJSValue completion(
            safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)),
            JS_DupValue(jsContext, argv[2])
        );
        DigestSubmission digestSubmission(crypto.borrow(), std::move(userData),
            std::move(completion));
        const auto doDigest = [](uv_work_t* uvWork) noexcept {
            if (uvWork == nullptr || uvWork->data == nullptr) {
                std::terminate();
            }
            DigestWork& digestWork = static_cast<safe::Any*>(uvWork->data)->cast<DigestWork>();
            // The worker touches native storage only, never crypto/context/JS.
            ERR_clear_error();
            digestWork.digestStatus = EVP_Digest(digestWork.input.data(), digestWork.input.size(),
                digestWork.output.data(), &digestWork.outputLength, digestWork.digestType, nullptr);
            if (digestWork.digestStatus != 1) {
                digestWork.opensslError = ERR_get_error();
            }
        };
        const int status = digestSubmission.submit(doDigest);
        if (status != 0) {
            return JS_ThrowInternalError(jsContext, "cryptoDigest: uv_queue_work: %s",
                uv_strerror(status));
        }
        return JS_UNDEFINED;
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(jsContext);
    } catch (const std::exception& exception) {
        return JS_ThrowInternalError(jsContext, "cryptoDigest: %s", exception.what());
    } catch (...) {
        return JS_ThrowInternalError(jsContext, "cryptoDigest: unexpected native failure");
    }
}

JSModuleDef* createCryptoImplModule(JSContext* jsContext, safe::Borrowed<Crypto> crypto) {
    try {
        if (this_thread::get_id() != crypto->ownerThreadID) {
            std::terminate();
        }
        if (crypto->shuttingDown || jsContext != crypto->quickJSContext->nativeHandle) {
            JS_ThrowInternalError(jsContext,
                "createCryptoImplModule: wrong context or service is shut down");
            return nullptr;
        }
        JSRuntime* jsRuntime = JS_GetRuntime(jsContext);
        JSClassID cryptoClassID = 0;
        JS_NewClassID(jsRuntime, &cryptoClassID);
        const JSClassDef jsClassDef = {
            .class_name = "Crypto",
            .finalizer =
                [](JSRuntime* /* jsRuntime */, JSValue value) noexcept {
                    delete static_cast<safe::Any*>(JS_GetOpaque(value, JS_GetClassID(value)));
                },
            .gc_mark = nullptr, // Callback references belong to the host-owned Crypto.
            .call = nullptr,
            .exotic = nullptr,
        };
        int status = JS_NewClass(jsRuntime, cryptoClassID, &jsClassDef);
        if (status < 0) {
            JS_ThrowOutOfMemory(jsContext);
            return nullptr;
        }
        safe::QuickJSValue modulePrivateValue(
            safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)),
            JS_NewObjectProtoClass(jsContext, JS_NULL, cryptoClassID)
        );
        if (JS_IsException(modulePrivateValue.get())) {
            return nullptr;
        }
        std::unique_ptr<safe::Any> userData = std::make_unique<safe::Any>();
        const std::error_code errorCode = userData->assign(crypto.borrow());
        if (errorCode) {
            JS_ThrowOutOfMemory(jsContext);
            return nullptr;
        }
        status = JS_SetOpaque(modulePrivateValue.get(), userData.get());
        if (status < 0) {
            JS_ThrowInternalError(jsContext, "Could not attach Crypto");
            return nullptr;
        }
        std::ignore = userData.release();
        JSModuleDef* jsModuleDef = JS_NewCModule(jsContext, "amj:crypto_impl",
            [](JSContext* jsContext, JSModuleDef* jsModuleDef) -> int {
                const JSValue randomFunction =
                    JS_NewCFunction(jsContext, cryptoGetRandomValues, "cryptoGetRandomValues", 1);
                if (JS_IsException(randomFunction)) {
                    return -1;
                }
                const int status = JS_SetModuleExport(jsContext, jsModuleDef,
                    "cryptoGetRandomValues", randomFunction);
                if (status < 0) {
                    return -1;
                }
                const safe::QuickJSValue modulePrivateValue(
                    safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)),
                    JS_GetModulePrivateValue(jsContext, jsModuleDef)
                );
                if (JS_IsException(modulePrivateValue.get())) {
                    return -1;
                }
                const auto digestCallback = [](JSContext* jsContext, JSValueConst thisValue,
                                                int argc, JSValueConst* argv, int /* magic */,
                                                JSValueConst* functionData) -> JSValue {
                    const void* cryptoData =
                        JS_GetOpaque2(jsContext, functionData[0], JS_GetClassID(functionData[0]));
                    if (cryptoData == nullptr) {
                        return JS_EXCEPTION;
                    }
                    const safe::Borrowed<Crypto>& crypto =
                        static_cast<const safe::Any*>(cryptoData)->cast<safe::Borrowed<Crypto>>();
                    return cryptoDigest(jsContext, thisValue, argc, argv, crypto.borrow());
                };
                JSValueConst functionData = modulePrivateValue.get();
                safe::QuickJSValue digestFunction(
                    safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext)),
                    JS_NewCFunctionData(jsContext, digestCallback, 3, 0, 1, &functionData)
                );
                if (JS_IsException(digestFunction.get())) {
                    return -1;
                }
                const JSValue name = JS_NewStringLen(jsContext, "cryptoDigest", 12);
                if (JS_IsException(name)) {
                    return -1;
                }
                if (JS_DefinePropertyValueStr(jsContext, digestFunction.get(), "name", name,
                        JS_PROP_CONFIGURABLE) < 0) {
                    return -1;
                }
                return JS_SetModuleExport(jsContext, jsModuleDef, "cryptoDigest",
                    digestFunction.release());
            });
        if (jsModuleDef == nullptr) {
            return nullptr;
        }
        if (JS_AddModuleExport(jsContext, jsModuleDef, "cryptoGetRandomValues") < 0 ||
            JS_AddModuleExport(jsContext, jsModuleDef, "cryptoDigest") < 0) {
            return nullptr;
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
        JS_ThrowInternalError(jsContext, "createCryptoImplModule: %s", exception.what());
        return nullptr;
    } catch (...) {
        JS_ThrowInternalError(jsContext, "createCryptoImplModule: unexpected native failure");
        return nullptr;
    }
}

} // namespace amj::javascript
