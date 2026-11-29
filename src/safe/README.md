# JavaScript migration to safe wrappers

## Goal

Port `src/javascript` from `src/owned` and `src/void_ptr` to `src/safe`, then
remove the obsolete packages when no callers remain. Safe wrappers replace raw
ownership and untracked lifetime dependencies, not every raw pointer used by a C
API. Direct QuickJS, libuv, and curl calls remain appropriate for operations the
wrappers do not manage.

## Established decisions

- `Borrowed<T>` remains move-only. Use `.borrow()` to create another registration.
- `BorrowedAny` consumes an existing `Borrowed<T>`; owners only expose `.borrow()`,
  never a separate `.borrowAny()` API.
- `BorrowedAny` is move-only and owns a heap-allocated `TypedState<T>` containing
  the typed borrow. `State` supplies virtual destruction and `hasValue()`.
- `BorrowedAny::get<T>()` checks the concrete `TypedState<T>` with `dynamic_cast`,
  then calls the typed borrow's `.get()`. Empty wrappers and type mismatches have
  separate diagnostics; mismatches print actual and expected RTTI names.
- A borrow does not extend resource ownership. Premature resource closure fails
  fast while borrower registrations remain.
- Libuv's internal `handle->data` stores `State*` directly. Its type is an
  invariant controlled by the wrapper; callers must not overwrite the slot.
  No `selfPtr`, `std::any`, or `safe::VoidPtr` is needed for internal recovery.
- A `BorrowedAny` guarding an object must not be embedded as that object's
  self-borrow. Registration-owned borrows guard separate callback targets.
- Heap-allocated native-handle state provides stable addresses when wrappers
  move. `Borrowed<T>` itself needs no allocation. `BorrowedAny` has an additional
  allocation for its typed state; do not recreate it on every callback.

## 1. Finish curl wrappers

- [x] Move `CurlMultiHandle` and `CurlEasyHandle` fields into heap-allocated
  internal `State` objects, owned through `std::unique_ptr`.
- [x] Give curl registrations stable, owned `BorrowedAny` callback userdata.
  Both factories accept `create(BorrowedAny data)`; pass `{}` for no target.
  `getData()` returns the embedded userdata's stable address. Easy creation sets
  `CURLOPT_PRIVATE` to that address automatically. Configure other callback-data
  slots explicitly together with their matching callbacks: curl's default I/O
  callbacks expect `FILE*`, so blindly replacing their userdata would be unsafe.
- [x] Replace `createFromMulti()` with explicit easy-handle association methods:

  ```cpp
  std::error_code attach(Borrowed<CurlMultiHandle> curlMultiHandle);
  std::error_code detach();
  ```

  `create(data)` produces a detached easy handle. Configure it before `attach()`.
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

| C API slot | Borrowed target | Owner of the BorrowedAny |
| --- | --- | --- |
| `CURLMOPT_SOCKETDATA` | `FetchClient` | Multi-handle registration state |
| `CURLMOPT_TIMERDATA` | `FetchClient` | Multi-handle registration state |
| `CURLOPT_HEADERDATA` | `FetchState` | Easy-handle registration state |
| `CURLOPT_WRITEDATA` | `FetchState` | Easy-handle registration state |
| `CURLOPT_PRIVATE` | `FetchState` | Easy-handle registration state |

Slots referring to the same target can share one stable `BorrowedAny`. Curl only
borrows its address; the safe wrapper owns and destroys it. Distinguish multi
callback `clientp` from socket-specific `socketp`: the latter is populated by
`curl_multi_assign()`, which fetch currently does not use.

## 2. Separate fetch identity from CURL pointer identity

- [ ] Key `fetchStateMap` by `fetchStateID`, and let `FetchResponse` retain that ID
  rather than using `CURL*` as persistent response identity.
- [ ] Store the easy registration's `BorrowedAny` address in `CURLOPT_PRIVATE`.
- [ ] For a `CURLMsg`, use `msg->easy_handle` with
  `curl_easy_getinfo(..., CURLINFO_PRIVATE, ...)`, recover `BorrowedAny*`, then
  call `get<FetchState>()`. The recovered state provides its ID.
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
  `Borrowed<FetchClient>` and `Borrowed<FetchState>` can be erased into
  `BorrowedAny`.
- [ ] Add equivalent tracking where timeout, crypto, console, or other callback
  bindings retain native services.
- [ ] Keep service addresses stable. Separate shutting down registrations from
  finally closing/destroying the service and checking outstanding borrowers.
- [ ] Avoid a shutdown deadlock: a service can own a native registration that
  borrows the service. Tear down those registrations before performing the
  service's final outstanding-borrow check.

## 4. Migrate libuv callback ownership

The safe timer, poll, and async handles already have typed payloads and stable
heap state. Their reserved native userdata slots point directly to internal
`State` objects; application payloads are accessed through `getData()`.

- [ ] Replace `owned::UvHandle` and manually owned timeout timers with safe
  handles. Never overwrite their reserved native `handle->data` field.
- [ ] Store service borrows in typed payloads; use `BorrowedAny` where an erased
  target is needed. Timer/async callbacks borrow their service. Poll payloads
  retain both the service borrow and socket value.
- [ ] Recover payloads through the safe handle's `getData()` accessor.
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
- [ ] Replace owned `VoidPtr` payloads separately. For example, JS-owned
  `FetchResponse` needs explicit owned storage and finalizer cleanup, not merely
  a `BorrowedAny` substitute.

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
