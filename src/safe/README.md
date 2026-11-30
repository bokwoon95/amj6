# Safe ownership and borrowing

`Owned<Resource>` owns an arbitrary heap-allocated object. `Borrowed<Resource>`
tracks non-owning access to that object. Resource types such as `UvLoop`,
`UvTimerHandle`, `CurlEasyHandle`, and `QuickJSContext` are not owning wrappers:
use them through `Owned`, not as standalone native-resource owners.

## Pointer interface

- Both pointer types are move-only and default to empty. Moves transfer the
  ownership/registration without relocating the resource or borrower anchor.
- `.get()` returns `Resource*`; `->` and `*` access that same object. All three
  terminate with diagnostics on empty/moved-from access, rather than returning
  null or allowing an unchecked dereference. `operator bool()` tests presence.
- `Owned::borrow()` and `Borrowed::borrow()` create another tracked registration.
  A borrow does not extend ownership. Destroying or resetting it unlinks it.
- `Owned::reset()` returns void. It first invokes an optional nonthrowing shutdown()
  hook to stop registrations and release internal borrows, then checks remaining
  borrowers before releasing the resource. Violations print borrow creation
  locations and terminate. The destructor and move-assignment use this same path.
  There is no public release().
- The owner can be reused after reset by move-assigning another owner into it.
  Closing one allocation does not affect a replacement allocation's borrows.
- Native API access is explicit: `uvLoop->nativeHandle` is an embedded `uv_loop_t`,
  while `quickJSContext->nativeHandle` is a `JSContext*`. For example:

```cpp
std::expected<safe::Owned<safe::UvLoop>, std::error_code> loopResult = safe::UvLoop::create();
// Handle a failed result before accessing value().
safe::Owned<safe::UvLoop> uvLoop = std::move(loopResult.value());
uv_run(&uvLoop->nativeHandle, UV_RUN_DEFAULT);
uvLoop.reset();
```

Ordinary objects can be owned directly, for example `Owned<int>(42)` or
`Owned<std::string>(std::string("text"))`. Nonmovable objects can be constructed
in their final allocation with `Owned<Resource>(std::make_unique<Resource>(args...))`.
Allocating owner constructors can throw. Factories initialize native resources
only after creating their owner and callback metadata, and report initialization
failures through their existing expected/error interfaces.

The checks protect object lifetime, not arbitrary raw-pointer escapes, data races,
container buffer invalidation, or external storage referenced by string_view/span.
Do not retain a derived pointer/view after the borrow that justified it ends.

## Consuming resource cleanup

Types needing special cleanup implement `static void close(Resource*) noexcept`.
An optional `void shutdown() noexcept` hook runs before borrower validation, while
allocation storage is still intact. It must be idempotent, safe after partial setup,
and must stop registrations without destroying the object. New owner-issued borrows
and reentrant reset are rejected while shutdown runs. External borrowers still cause
termination after shutdown; the hook never grants permission to free a borrowed object.

Owned transfers the allocation to close() only after validating remaining borrowers.
The operation must destroy it synchronously, schedule its eventual destruction,
or diagnose an unrecoverable cleanup-contract violation and terminate. It never
returns ownership or an error to Owned. Types without this customization are
simply deleted normally. Custom cleanup also runs if adopting a resource fails
while allocating the owner's tracking metadata.

UV close callbacks delete the entire resource allocation. After scheduling closure
and stopping ordinary callbacks, close() immediately clears application userData.
The native storage, selfPtr, and loop borrow remain until the close callback runs.
Active callbacks take their own local service borrow before closing registrations;
no reference to a cleared application payload may be used afterward. The owner is
already empty after reset. `UvLoop::shutdown()` automatically drains these
closures and detached digest completions before owner borrower validation,
including during exception unwinding. All services must first be stopped: open
handles or work still attached to JS are diagnosed rather than running application
callbacks during teardown. Raw/foreign requests must be completed by their host
before this drain; the loop is reserved for wrapper-managed handles and accounted
native work. A busy loop or failed curl cleanup is fatal, not silently ignored. Explicit
curl attach/detach operations still report operational errors to callers.

Service shutdown is separate from owner destruction. FetchClient::shutdown(),
Timeout::shutdown(), and Crypto::shutdown() release native registrations and JS
references. Run these while QuickJS is alive, drain deferred callbacks, and let
JS carriers finalize before resetting the service owners. `javascript::Runtime`
encapsulates this entire order for host-owned runtimes, including partial setup. Their registrations
must not be mistaken for self-pointer metadata: they hold real tracked borrows.
During partial-construction rollback, automatic shutdown synchronously releases
internal registration borrows before the owner validates external borrowers.

## Any and callback metadata

- Any owns its concrete payload, including move-only structs and Borrowed values.
  `Any(value)` constructs a payload and lets allocation exceptions propagate.
  Existing assign() remains nonthrowing, preserves the old payload on allocation
  failure, and returns an error that must be checked. Clear with `any = Any()`.
- cast<T>() checks the concrete payload type with RTTI. Empty storage and type
  mismatches terminate. It does not verify a raw pointer's lifetime.
- An Any containing a raw pointer owns only the pointer value, not its pointee.
  Casting a foreign void* to Any* is not validated: the native callback contract
  must already establish that it points to live registration storage.

Libuv native handle->data points to the resource's embedded Any selfPtr, containing
its non-owning resource pointer. After checking handle/data for null, callbacks
recover the resource and access its userData directly:

```cpp
safe::UvTimerHandle* uvTimerHandle =
    static_cast<safe::Any*>(nativeTimer->data)->cast<safe::UvTimerHandle*>();
```

Do not overwrite data or call uv_close directly. The raw self-pointer is valid
under libuv's callback lifecycle, including the final close callback. It is not
an independent registration and must not become a self-borrow cycle. Application
payloads retaining a separate service use Borrowed<Service> instead.

Curl callbacks receive `&curlHandle->userData` as Any*. Easy creation installs
that address in CURLOPT_PRIVATE; do not replace it. Configure matching callbacks
when using other data slots; default curl I/O callbacks expect FILE*, not Any*.
FetchState owns its easy registration, whose userdata holds a raw FetchState*
for callbacks only. This pointer cannot outlive that registration: state teardown
closes the easy handle before releasing callback-dependent state storage. Multi
and libuv registration payloads retain tracked FetchClient borrows.

## QuickJS callback recovery

Runtime/context native opaque slots point to embedded Any storage containing a
pointer to a generic Owned-managed recovery binding. This binding and its borrower
anchor remain stable when Owned moves. Neither resource type contains a borrower
list, borrower pointer, or borrow() method.

Callbacks needing a tracked context borrow use the generic owner API:

```cpp
safe::Owned<safe::QuickJSContext>::borrow(JS_GetContextOpaque(jsContext));
```

Only use this with a live factory-created native context and an intact reserved
opaque slot. Owner cleanup marks its binding as closing before native finalizers
run, preventing new borrows. Context cleanup clears the opaque slot before freeing
its native reference because QuickJS can retain internal context references.
Bindings do not validate arbitrary dangling pointers and must not escape their
native lifetime boundary. Runtime finalizers may still inspect application data
through the recovery binding while native cleanup is running.

QuickJSValue retains a tracked context borrow even for callback-local values.
It and QuickJSPromise are copyable, duplicating JS references and registrations.
QuickJSValue::release() transfers a JS reference to QuickJS and releases the context
borrow. JS-owned service carriers must not retain context borrows: their finalizers
may require context/runtime destruction to run. Application userData must not
retain self-borrows or dependencies requiring its own resource to close first.

## Teardown and validation

On the owner thread, after application JS and active callbacks stop:

1. Shut down services and release retained JS references/context dependencies.
2. Drain libuv closures and native work completions, even after a pending error.
3. Release remaining JS values and reset context owners, then the runtime owner.
   Keep borrowed services alive through JS carrier finalization.
4. Reset service owners after their registration/carrier borrows are gone.
5. Reset the loop owner after all handles, requests, and loop borrows are gone.

See `src/javascript/README.md` for the embedding contract. No invocation host is
implemented here yet. Curl global initialization remains the host's responsibility.

Run `./scripts/lint.ps1 -changed -quiet`, `./scripts/build.ps1 -quiet`, and relevant
existing tests. The text fixture covers QuickJS ownership, not runtime integration
coverage for fetch, timers, or crypto.
