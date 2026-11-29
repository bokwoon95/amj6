# Safe resource wrappers

`src/javascript` uses these wrappers for QuickJS, libuv, curl, and callback
userdata. The former `src/owned` and `src/void_ptr` packages have been removed.
Raw native pointers remain at C API boundaries; retained resource dependencies
use tracked borrows. This is fail-fast lifetime checking, not shared ownership.

## Borrowing and storage

- `Borrowed<T>` is move-only. Use `.borrow()` for another registration and
  `.get()` to access the native resource or service. Resetting or moving a borrow
  releases/transfers its registration; a borrow does not extend ownership.
- Closing/destroying an owner while borrowers remain terminates with diagnostics.
  Shut down its registrations before checking the owner's final borrowers.
- `Any` owns its concrete payload, including move-only structs and `Borrowed<T>`.
  Its checked `assign()` preserves the old payload on allocation failure; always
  check the returned error. Clear storage with `any = Any()`.
- `Any::cast<T>()` checks the concrete payload type with RTTI. Empty storage and
  type mismatches terminate. `hasValue()` describes storage, not whether a
  contained pointer or borrow is nonempty.
- An `Any` containing a raw pointer owns only that pointer value. It neither owns
  nor tracks the pointed-to object. Casting a foreign `void*` to `Any*` is not
  validated: it must already point to a live `Any` supplied by our registration.

## QuickJS ownership and callback recovery

`QuickJSRuntime` and `QuickJSContext` own stable heap state. Their native opaque
slots point to an embedded `Any selfPtr` containing the private `State*`. Never
replace those slots. The owning wrapper may move without invalidating recovery.

Callbacks recover tracked borrows through:

```cpp
safe::QuickJSContext::borrow(jsContext);
safe::QuickJSRuntime::borrow(jsRuntime);
```

These static overloads require live wrapper-created native objects with intact
opaque slots. They return valid, nonempty borrows or terminate for detectable
contract violations. Dangling pointers and arbitrary foreign opaque pointers
cannot be validated safely.

`getUserData(nativePointer)` exposes the state's separate application `Any`.
Store application-defined structs there rather than adding application types to
this package. Do not store a context/runtime self-borrow there, directly or
inside a payload, and release dependencies on that context/runtime before closing
it. Neither `selfPtr` nor a JS-owned carrier should create a self-borrow cycle.

`QuickJSValue` requires a context borrow even for callback-local values. Values
and `QuickJSPromise` are copyable, duplicating JS references and registrations.
`release()` transfers a JS reference to QuickJS and releases its context borrow.
The getter returns a raw value by value: use a local `JSValue` when a C API needs
its address.

## Native registrations

Curl easy/multi and libuv timer/poll/async handles own stable heap state and
`Any userData`. Populate payloads once, not on each callback.

- Curl callbacks check userdata for null, cast it to `Any*`, and recover the
  concrete payload. `getUserDataPointer()` supplies the registration-owned
  address. Easy creation installs it in `CURLOPT_PRIVATE`; never replace that
  option. Configure other data slots with compatible callbacks, since default
  curl I/O callbacks expect `FILE*`.
- Libuv reserves native `handle->data` for an embedded `Any selfPtr` containing
  private `State*`. Check the native handle and data for null, then use the
  corresponding wrapper's static `getUserData(handle)` for application storage.
  Never overwrite the slot or call `uv_close()` on a wrapped handle directly.
- Libuv payloads and loop borrows survive `close()` until the native close
  callback deletes registration state. Keep borrowed services alive through that
  drain, including after failed setup of an individual registration.
- Curl easy handles start detached. Configure callbacks, userdata, and stable
  operation storage before `attach(multi.borrow())`. `detach()` retains userdata;
  `close()` releases it after native cleanup. Failures preserve wrapper ownership
  and association bookkeeping for cleanup retry. Close easy handles before multi.
- Curl global initialization remains the embedding host's responsibility.

## JavaScript service lifetimes

`Timeout`, `Crypto`, `FetchClient`, `FetchState`, and `ConsoleSink` implement their
own tracking and have stable addresses. JS carriers own `Any` payloads containing
service borrows (or an owned `FetchResponse` containing a client borrow). They do
not borrow their own QuickJS context. Host-owned callback/Promise references must
be released explicitly; these borrowed carriers have no GC-mark callback.

Fetch states are keyed by monotonically allocated IDs, never by persistent native
pointer identity. Curl completion recovers the state through `CURLINFO_PRIVATE`
using its historical `char**` output convention. An easy handle can be closed
without losing response identity, buffered data, or pending response errors.

Teardown runs on the owner thread, after application JS and active callbacks stop:

1. Shut down services while QuickJS is alive. Close curl registrations and release
   retained JS values and service-level context borrows without executing JS.
2. Drain libuv closures and work completions. Detached crypto work retains its
   loop borrow but releases its service/context dependencies; workers never use JS.
3. Release other host-owned JS values and close contexts, then runtime. Keep
   services alive through JS carrier finalization.
4. Destroy services after registration/carrier borrows are released.
5. Close the loop after all requests, handles, and loop borrows are gone.

Preserve the first pending native error during cleanup. A failed curl detach
retains storage for retry; do not destroy its callback targets. Destruction with
unresolved registrations/borrows is fatal. See `src/javascript/README.md` for the
embedding contract; there is not yet an application invocation host in this repo.

## Validation

After source changes, run `./scripts/lint.ps1 -changed -quiet`,
`./scripts/build.ps1 -quiet`, and the relevant existing tests. The existing text
fixture exercises safe QuickJS ownership; it is not integration coverage for
fetch, timers, or crypto. Do not infer service runtime coverage from that suite.
