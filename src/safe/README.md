# JavaScript migration to safe wrappers

## Goal

Port `src/javascript` from `src/owned` and `src/void_ptr` to `src/safe`, then
remove the obsolete packages when no callers remain. Safe wrappers replace raw
ownership and untracked lifetime dependencies, not every raw pointer used by a C
API. Direct QuickJS, libuv, and curl calls remain appropriate for operations the
wrappers do not manage.

## Established decisions

- `Borrowed<T>` remains move-only. Use `.borrow()` to create another registration.
- `Any` is move-only, type-erased owning storage for values, including move-only
  structs and `Borrowed<T>`. Owners only expose `.borrow()`; no erased-borrow API
  is needed. Raw pointer payloads do not own or lifetime-check their targets.
- Default construction is nonthrowing. `assign(value)` requires nonthrowing move
  construction/destruction and returns an allocation error, preserving the old
  payload on failure. Check its `[[nodiscard]]` result. Clear with `any = Any()`.
- `Any::cast<T>()` checks the concrete `TypedState<T>` with `dynamic_cast`.
  Empty storage and type mismatches have separate fatal diagnostics; mismatches
  print actual and expected RTTI names. `hasValue()` checks payload presence,
  not whether a contained pointer or borrow is nonempty.
- Curl/libuv handles are non-templated and own `Any userData`. Curl callbacks
  check userdata for null, cast it to `Any*`, then use `cast<T>()`. Libuv callbacks
  check the native handle and its data field for null, then use the static
  `getUserData(nativeHandle)` accessor returning `Any&` and call `cast<T>()`.
  Recover a stored `Borrowed<T>` first, then call `.get()` for tracked resource
  access. Callback code does not manage payload destruction.
- A borrow does not extend resource ownership. Premature resource closure fails
  fast while borrower registrations remain.
- Libuv's internal `State` embeds `Any selfPtr` containing its own `State*`.
  Native `handle->data` points to this real `Any`. Recovery checks `State*`
  through `selfPtr.cast<State*>()`, then checks the application payload through
  `userData.cast<T>()`. Callers must not overwrite the native slot. The wrapper
  retains `unique_ptr<State>` ownership; selfPtr owns only a raw pointer value,
  not State or a borrower registration. Its allocation is checked before native
  initialization. Close callbacks recover and delete State through selfPtr.
- A borrow guarding an object must not be embedded as that object's self-borrow.
  Registration-owned borrows guard separate callback targets.
- Heap-allocated native-handle state provides stable addresses when wrappers
  move. `Borrowed<T>` itself needs no allocation. `Any` has an additional
  allocation for its typed state; do not recreate it on every callback.

## 1. Finish curl wrappers

- [x] Move `CurlMultiHandle` and `CurlEasyHandle` fields into heap-allocated
  internal `State` objects, owned through `std::unique_ptr`.
- [x] Give curl registrations stable, owned `Any userData`.
  Both factories accept `create(Any userData)`; pass `{}` for no payload.
  Populate an `Any` with checked `assign()` before moving it into creation.
  `getUserDataPointer()` returns its stable address for C API options. Callbacks
  perform their own null checks and use `static_cast<Any*>(userData)->cast<T>()`;
  there is no curl static accessor. Easy creation sets `CURLOPT_PRIVATE`
  automatically. Configure other callback-data slots
  together with their matching callbacks: curl's default I/O callbacks expect
  `FILE*`, so blindly replacing their userdata would be unsafe.
- [x] Replace `createFromMulti()` with explicit easy-handle association methods:

  ```cpp
  std::error_code attach(Borrowed<CurlMultiHandle> curlMultiHandle);
  std::error_code detach();
  ```

  `create(userData)` produces a detached easy handle. Configure it before `attach()`.
  `detach()` removes it without destroying it. `close()` detaches if needed,
  then destroys it. Switching multis is permitted through `detach()` followed
  by `attach()`. Update tracked association only after the C operation succeeds;
  preserve ownership and the existing association on failure. Attaching to the
  same multi is a no-op; attaching to a different multi returns
  `device_or_resource_busy`. An empty multi borrow returns `invalid_argument`.
  Detaching an already detached or closed handle is a no-op.
- [x] Keep callback userdata alive through handle removal and cleanup, including
  callbacks invoked by those operations. Detach retains the userdata and target
  borrow for reuse; successful close releases them after native cleanup.
- [x] Keep global curl initialization the caller's responsibility.

### Curl userdata placement

| C API slot | Target borrowed in Any | Owner of the Any |
| --- | --- | --- |
| `CURLMOPT_SOCKETDATA` | `FetchClient` | Multi-handle registration state |
| `CURLMOPT_TIMERDATA` | `FetchClient` | Multi-handle registration state |
| `CURLOPT_HEADERDATA` | `FetchState` | Easy-handle registration state |
| `CURLOPT_WRITEDATA` | `FetchState` | Easy-handle registration state |
| `CURLOPT_PRIVATE` | `FetchState` | Easy-handle registration state |

Slots referring to the same target can share one stable `Any`. Curl only
borrows its address; the safe wrapper owns and destroys it. Distinguish multi
callback `clientp` from socket-specific `socketp`: the latter is populated by
`curl_multi_assign()`, which fetch currently does not use.

## 2. Separate fetch identity from CURL pointer identity

- [ ] Key `fetchStateMap` by `fetchStateID`, and let `FetchResponse` retain that ID
  rather than using `CURL*` as persistent response identity.
- [ ] Use the easy registration's `Any` address, automatically stored in
  `CURLOPT_PRIVATE`, for fetch completion lookup.
- [ ] For a `CURLMsg`, use `msg->easy_handle` with
  `curl_easy_getinfo(..., CURLINFO_PRIVATE, ...)`, then call
  `static_cast<Any*>(userData)->cast<Borrowed<FetchState>>().get()` after checking
  for null.
  The recovered state provides its ID.
- [ ] Account for `CURLINFO_PRIVATE`'s historical `char**` output convention;
  validate the result and userdata before recovery.
- [ ] Establish private data, callbacks, and map registration before attachment
  can cause callbacks. Preserve stable state storage throughout registration.
- [ ] Audit the unpause-failure path, which currently detaches without destroying
  the easy handle. With ID-based response identity, retaining the native handle
  solely as a map key is no longer necessary. Preserve error delivery and
  pending response state regardless of when the native handle is closed.

Using raw `CURL*` keys is not inherently incompatible with safe wrappers. The ID
migration is useful because a response can outlive its native easy handle.

## 3. Add tracked service dependencies

- [ ] Add tracked borrowing support to `FetchClient` and `FetchState` so
  `Borrowed<FetchClient>` and `Borrowed<FetchState>` can be stored in `Any`.
- [ ] Add equivalent tracking where timeout, crypto, console, or other callback
  bindings retain native services.
- [ ] Keep service addresses stable. Separate shutting down registrations from
  finally closing/destroying the service and checking outstanding borrowers.
- [ ] Avoid a shutdown deadlock: a service can own a native registration that
  borrows the service. Tear down those registrations before performing the
  service's final outstanding-borrow check.

## 4. Migrate libuv callback ownership

The safe timer, poll, and async handles are non-templated with stable heap state
and `Any userData`. Their reserved native userdata slots point to the embedded
`Any selfPtr`, which stores a non-owning `State*`. State recovery checks that
pointer's type. `getUserData(nativeHandle)` returns `Any&`; callers use `cast<T>()`
for payload checks. Casting native userdata directly to `Any*` is valid, but it
contains the internal State pointer, not the application payload. Callbacks
check the handle and data for null before access; both must still be live.

- [ ] Replace `owned::UvHandle` and manually owned timeout timers with safe
  handles. Never overwrite their reserved native `handle->data` field.
- [ ] Store service borrows or owned structs containing borrows in `Any` through
  checked `assign()` calls. Timer/async callbacks borrow their service. Poll
  payloads retain both the service borrow and socket value. Timeout payloads
  retain the service borrow and timer ID; crypto requests own their work data.
- [ ] Check the native handle and its data field for null, then recover payloads
  with `getUserData(nativeHandle).cast<T>()`. For compound payloads, access each
  borrowed member with `.get()`.
- [ ] Keep payloads and their borrows alive until the libuv close callback deletes
  internal handle state. Do not separately delete embedded userdata.
- [ ] Replace default-construction/move-assignment patterns with direct
  construction, optional emplacement, or map emplacement as appropriate for
  the safe handles' non-default-constructible, non-move-assignable API.

## 5. Thread safe QuickJS contexts through JavaScript

- [ ] Use safe runtime/context ownership in the host and existing text fixture.
- [ ] Pass tracked context and loop borrows into native service creation instead
  of relying solely on raw pointers/references.
- [ ] Establish how QuickJS C callbacks and module initializers recover a tracked
  context borrow from their raw `JSContext*`. Decide on a host-owned per-context
  binding or explicit callback binding; avoid introducing an unrestricted host
  pointer as a shortcut.
- [ ] Update `jsNewError`, `JSONValue::toJSValue`, URL, console, timeout, crypto,
  and fetch to construct values with context borrows.
- [ ] Replace `owned::JSValue` and `owned::JSPromise` with `QuickJSValue` and
  `QuickJSPromise`. Preserve explicit ownership transfers; the safe value and
  promise types are copyable and can duplicate references.
- [ ] Replace `&value.get()` arguments with local raw values: the safe value's
  getter returns by value, unlike the old wrapper.
- [ ] Replace borrowed QuickJS opaque userdata with registration-owned tracked
  borrows where appropriate. Do not embed a context borrow in a JS-owned carrier
  whose finalizer requires closing that same context to run.
- [ ] Replace owned `VoidPtr` payloads with `Any` owning the corresponding value.
  For example, JS-owned `FetchResponse` needs an owned payload with finalizer
  cleanup; an erased borrow alone would not replace its ownership.

## 6. Make teardown contracts match the new tracking

- [ ] Stop application JS and finish active native/JS callbacks before teardown.
- [ ] Shut down services while QuickJS is alive. Release retained JS values and
  service-level context borrows before closing contexts/runtime.
- [ ] Remove/clean up curl handles while their callback targets and userdata are
  alive, then release registration-owned borrows.
- [ ] Schedule libuv closure and drain close callbacks before destroying services
  that handle payloads still borrow. Existing synchronous service shutdown alone
  does not release borrows retained until deferred closure.
- [ ] Keep native services referenced by JS carriers alive through QuickJS
  finalization, and account for any tracked service borrows those carriers hold.
- [ ] Retain required loop dependencies for crypto work until native-only
  detached completion cleanup finishes. Worker threads must never access JS.
- [ ] Close the loop only after requests and deferred closures finish and their
  loop borrows have been released. Preserve existing pending-error precedence.
- [ ] Keep cleanup idempotent, non-reentrant, and free of application JS execution.

## 7. Complete the migration and remove old packages

- [ ] Migrate in dependency order: common JavaScript helpers, URL, console,
  timeout, crypto, then fetch. Update the existing text fixture too.
- [ ] Audit remaining manually managed resources, including curl header lists,
  QuickJS strings, and libuv work requests. Use explicit RAII ownership; add safe
  wrappers only where they materially simplify correctness.
- [ ] Update CMake dependencies to the safe libraries.
- [ ] Update `src/javascript/README.md` and service lifetime comments.
- [ ] Remove `src/owned` and `src/void_ptr` and their build targets once all callers
  have migrated. Do not leave compatibility paths as the final architecture.
- [ ] Run `./scripts/lint.ps1 -changed -quiet` and
  `./scripts/build.ps1 -quiet` after source changes, and run the relevant existing
  tests. Do not add new tests unless requested.
