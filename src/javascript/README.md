# JavaScript runtime modules

## Implementation order

Keep this order. It is the roadmap for implementing and reviewing modules, not a
claim that every preceding module is finished or reviewed:

1. text
2. url
3. event
4. console
5. timeout
6. abort
7. crypto
8. fetch
9. websocket

URL and timeout are the hand-reviewed references for further module work. Do not
assume the other modules are equally settled just because they already exist.
Fetch now uses curl multi/libuv; websocket remains the next module to implement.

## Review checkpoint

Fetch is implemented but not fully hand-reviewed. Review is proceeding section by section through fetch_impl.hpp/.cpp. Resume at the beginning of settlePromises(): the key snapshot and per-iteration checks protect against same-thread JS reentrancy through jsExecutePendingJobs(), not concurrent access. Explain concrete types, calls, and ownership; don’t treat existing implementation choices as settled requirements.

## Scope

Build the subset needed by provider scripts, not a complete browser runtime.

- Fetch needs ordinary HTTP requests, text/JSON responses, and incremental body
  reads for SSE. Keep reader locking, cancellation, error propagation, and bounded
  unread buffering. No standalone WHATWG Streams module or streaming uploads.
- Follow HTTP(S) redirects by default, resembling browser fetch. The subset does
  not expose manual/error redirect modes, cookie storage, or automatic retries.
- A response-header timeout ends when headers arrive. User/invocation cancellation
  remains effective while consuming the body. Do not impose a fixed total body
  timeout on potentially long-lived SSE connections.
- Chunk sizes are transport details, not response-size limits or SSE message
  boundaries. Bound unread buffering without imposing a lifetime byte limit on
  streaming responses.
- Crypto is limited to random bytes, UUIDs, and SHA digests. No keys, signing,
  encryption, or other SubtleCrypto operations.
- Blob/File, if added, omit `.stream()`.
- Structured cloning, compression streams, and the JS Worker API are out of scope.
  Native worker jobs do not require a JS Worker API.

## Host and module boundary

Facades export values; they do not install globals. The embedding host supplies
module loading and chooses which exports to copy onto its global object. TypeScript
path mappings and `global.d.ts` do not implement either operation. There is not
currently an application-level JS invocation host/loader in this library.

Keep the backend independent of Qt. The intended host has one backend thread
owning `safe::Owned<safe::QuickJSRuntime>`, its `safe::Owned<safe::QuickJSContext>`
objects, and a `safe::Owned<safe::UvLoop>`. Pass context/loop borrows into native
service creation. Resource pointers expose native handles through `nativeHandle`;
use `&uvLoop->nativeHandle` for libuv and `quickJSContext->nativeHandle` for QuickJS.
The GUI thread communicates through owned native messages and a queue awakened
with `uv_async_send()`. Never pass JS values or GUI objects across that boundary.
Drain queued messages on wakeup: libuv notifications can coalesce. Keep the
command receiver referenced while accepting commands so an idle backend or
persistent session waits for new commands instead of exiting.

The host owns `pendingError` through `safe::Owned<PendingError>` and passes a
`safe::Borrowed<PendingError>` into FetchClient. It checks `pendingError->hasValue()`
before and after each `uv_run(..., UV_RUN_ONCE)` call. Both a zero error code and
an empty exception pointer mean no error. Callback error reporting assigns only
`errorCode` or `exceptionPtr`, preserving the first error without allocating or
formatting messages. Modules record fatal errors and skip application
work when an error is pending; they do not call `uv_stop()`. Other ready
callbacks can still run within the same iteration, so their entry checks remain
necessary. The host owns error handling and coordinated teardown. Ordinary
operation failures reject their own Promises rather than failing the runtime.
Completing a tool invocation does not end a persistent session.

Do not nest `uv_run()` to await a JS Promise, or pump Qt and libuv from each
other. The backend performs QuickJS job checkpoints after JS execution/completions
and drains pending jobs before waiting in libuv; pending JS jobs alone do not
wake libuv. The host-provided `jsExecutePendingJobs(Borrowed<QuickJSContext>)` must check both native
`pendingError` and pending QuickJS exceptions before each `JS_ExecutePendingJob()`
call, including the first. If either is present, stop without executing more jobs
and preserve the error for host handling. Handle exceptions reported by
`JS_ExecutePendingJob()` as well. Callers need not duplicate checks whose only
purpose is guarding this job pump.

Network concurrency does not make JavaScript parallel; CPU-bound JS still blocks
its owner thread.

The host must also provide a monotonic `performance.now()` for abort deadlines.
Native `context::Context` does not automatically become a JS `AbortSignal`.
The invocation host must create a JS `AbortController`, expose its signal on the
invocation object, and forward native cancellation/deadlines onto the JS owner
thread. A `std::stop_token` callback must not directly execute QuickJS from an
arbitrary cancellation thread.

## Ownership decision

Use **host-owned native objects, weak service bindings, and explicit cleanup**.
Pass each module its own dependency, not an unrestricted pointer to the entire
backend host. A module's JS carrier must not delete a
host-owned object.

Host-owned references to JS callbacks/Promise functions are external retained
references. Release them explicitly during cleanup. Do not keep a JS-owned
carrier's cycle-marking arrangement after changing ownership: for a carrier that
only refers to the host-owned object, use `.gc_mark = nullptr`.

QuickJS has no general module-cleanup operation. The host calls native cleanup
methods itself. Timeout, crypto, and fetch registrations store `safe::WeakOwned<Service>`
in JS-owned `safe::Any` carriers and native callback payloads. Each invocation
uses `WeakOwned::tryBorrow()` to get a tracked borrow without acquiring ownership.
An empty borrow signals expiration: JS carriers report errors and native callbacks
do no service work. Permanent registrations do not borrow their owner.
`safe::Owned<Service>` keeps each service at a stable address. Its embedded
`safe::BorrowTracker<Service>` tracks active borrows without allocations or
reference counting. Only the first `Owned::weak()` or `Borrowed::weak()` allocates
a slot holding the service's address. The tracker owns the slot via `std::shared_ptr`;
each weak handle observes it via `std::weak_ptr`. Owner reset releases the slot before
native cleanup, so `tryBorrow()` returns empty even if deletion is deferred.

Console retains a tracked `Borrowed<ConsoleSink>` because the sink has no context
or callback-registration dependencies and forms no self-borrow cycle. Keep its
owner alive until JS teardown finishes.

All contexts must come from the `safe::QuickJSContext::create()` factory, which
returns an owned resource. QuickJS runtime/context opaque slots are reserved for
embedded Any storage containing `WeakOwned<QuickJSRuntime>` / `WeakOwned<QuickJSContext>`.
The typed native adapter `safe::QuickJSContext::borrow(jsContext)` borrows through
that weak reference and validates native context identity. Recover once at an actual QuickJS callback
entry point; internal APIs and host completion hooks must propagate existing
context borrows rather than recover them again. Native API calls still use native
handles. No generic
Owned native-recovery API or public lifetime-state pointer is exposed.
Application storage is `quickJSContext->userData`; never overwrite the native
opaque slot. JS-owned service carriers must not contain context borrows: their
finalization may require resetting that context's owner.

## Cleanup contract

Use `javascript::Runtime` (`runtime.hpp`) to own the loop, QuickJS runtime/context,
and native services together. Construct it empty before resource creation and
move each successful factory result into its corresponding field. Its destructor
performs the cleanup sequence below even if later initialization throws. The
`pendingError` field owns error storage; pass `runtime.pendingError.borrow()`
when creating its FetchClient. Keep the Runtime
at a stable address; do not move its resources out or resume JS after shutdown.
External JS values/borrows must leave scope before it. Host-specific handles must
be closed before its shutdown begins. Repeated `shutdown()` is harmless.

This is the cleanup contract implemented by Runtime, or required of a custom host.
All steps run on the thread owning the `JSRuntime*`, `JSContext*`, and `uv_loop_t`.

1. **Stop executing application JavaScript.** Stop accepting scripts/commands
   that run JS. Finish the current callback before beginning teardown. Do not
   subsequently use `JS_Eval()`, `JS_Call()`, or `JS_ExecutePendingJob()` to run
   application code. Native completion hooks must stop delivering JS too.
2. **Call native cleanup methods while QuickJS is alive.** For example,
   `Timeout::shutdown()` closes its `uv_timer_t` handles and releases timer
   callbacks. `Crypto::shutdown()` releases JS callbacks and detaches worker
   jobs; already-running hashing may continue without accessing JS.
   `FetchClient::shutdown()` cancels curl transfers, releases retained JS values,
   and starts closing its libuv socket watchers, curl deadline timer, and delivery
   `uv_async_t` handle. Successful shutdown also releases service-level context
   and loop borrows. Preserve an existing `pendingError` during cleanup. Failure
   of consuming native cleanup is fatal; it does not transfer an error back to
   the generic owner. Service shutdown must be idempotent and must
   not execute JS or disturb pending JS exceptions.
3. **Finish native asynchronous cleanup.** Keep driving the `uv_loop_t` with
   `uv_run(..., UV_RUN_ONCE)` even when `pendingError` is set, so `uv_close()`
   callbacks can free handle storage and outstanding digest workers can deliver
   native-only completion cleanup. Close the host's `uv_async_t` command receiver
   and other persistent handles too; otherwise the loop remains alive and draining
   cannot finish. Storage must remain valid until the last callback using it
   finishes. Closing libuv registrations releases their weak application payloads
   immediately. Only native storage, self-recovery metadata, and weak loop references
   survive until the close callbacks. Executing callbacks retain a local tracked
   service borrow until they return. Detached digest requests have weak loop references
   and free their own storage even after those references expire.
   Do not execute application JS during this drain.
4. **Destroy QuickJS.** Release remaining host-owned JS values, reset every
   `Owned<QuickJSContext>`, then the `Owned<QuickJSRuntime>`.
   No external context/runtime borrowers may remain. Weak service carriers can
   finalize after their service expires; borrowed ConsoleSink must still exist.
5. **Destroy the native C++ objects.** For example, reset the host's
   `Owned<Timeout>`, `Owned<Crypto>`, and `Owned<FetchClient>`.
   They have already been shut down: their destructors
   must not access the freed `JSContext*` or `JSRuntime*`, including through repeated
   cleanup calls (`shutdown()` for fetch, timeout, and crypto).
6. **Close the libuv loop.** Reset its `Owned<UvLoop>`. This returns void.
   After borrower validation, its consuming `destroy()` drains already-closing
   handles and detached work before freeing native loop storage, including during
   failed-construction unwinding. `Owned` has no automatic shutdown hook.
   It rejects still-open handles and work still attached to JS rather than
   executing application callbacks. Foreign/raw native requests must already be
   completed; this drain is for wrapper-managed handles and accounted work only.
   Outstanding loop borrows or `UV_EBUSY` indicate incomplete native cleanup and
   terminate with diagnostics; the owner never ignores a failed native close.

Ordinary cancellation and host teardown are different. During ordinary operation,
canceling a fetch must settle pending header/read Promises. During host teardown,
release retained Promise functions without invoking them; abandoned Promises do
not need to settle.

## Fetch ownership and transport

Keep three responsibilities separate: `FetchRequest` is copied input,
`FetchResponse` is the lightweight JS-owned handle, and `FetchState` is native
operation storage owned by `FetchClient`. The response weakly references the client and
identifies its state by monotonically allocated `fetchStateID`. The state has no
client back-pointer. Do not merge the state into the response and recreate
mutually referential client/response types. The response instance's opaque slot
owns an `Any` containing `FetchResponse` directly; its finalizer deletes the Any.
References returned by `fromThisValue()` stay within the active callback while
QuickJS retains the receiver. Never store or capture those references for later.

Closing a response clears its own ID before destroying its client-owned state.
IDs are never reused; exhaustion rejects new requests instead of wrapping. Network completion alone does not erase the state:
unread buffered bytes must remain available. Callers must consume or cancel
bodies, preferably in `finally`; merely releasing a reader lock is not cancellation.
JS finalization is fallback cleanup, not the host's explicit cleanup mechanism. Finalizers
mark state for deferred cleanup: delivery allocations can trigger GC, so a finalizer
must not synchronously erase state being used by delivery or execute JS to settle
Promises. After client shutdown(), finalizers find an empty state map and must not schedule
further delivery.

The client shares connections across operations, not numeric request IDs with JS.
It is currently bound to one `JSContext*` and initialized `uv_loop_t`, not a
process-global variable. Curl implements HTTP, TLS, redirects, connection reuse,
and supported HTTP/2 multiplexing; libuv watches curl's sockets and deadlines.
Do not replace this with blocking HTTP in `uv_queue_work()` or a thread per request.
Keep cpp-httplib only where needed for a separate localhost OAuth callback server.

Curl callbacks only collect native results. A separate `uv_async_t` notification
settles native-operation Promises after curl unwinds; otherwise Promise settlement
could reenter JS and cancel a transfer inside curl's callback stack. Scheduling
only signals the handle; the constructor wires its callback to delivery, avoiding
circular helper dependencies. The handle is referenced while delivery is pending
and unreferenced when that notification is consumed, so an idle client does not
keep the loop running. Curl's deadline timer remains a `uv_timer_t`. Delivery drops map
references before host job checkpoints because those jobs may close responses or
close the client. Pause receiving when buffers fill, and enqueue nothing when
returning curl's pause result: curl redelivers that entire block on resume.

The public facade preserves the original JS abort reason, rather than exposing
native close's generic rejection. Native readiness ends at the final response's
headers, not at an informational/redirect header block. No fixed body deadline
is imposed. An invocation host must run libuv to drive fetch, timers, and digests.

## Curl cleanup contract

`FetchState::curlEasyHandle` is a `safe::Owned<safe::CurlEasyHandle>` and
`FetchClient::curlMultiHandle` is a `safe::Owned<safe::CurlMultiHandle>`. The state
map holds `safe::Owned<FetchState>` entries. Easy resources track multi association.
Direct curl calls configure other options, drive transfers, and read results;
do not manually add/remove/clean up wrapped handles or replace their request-storage bindings.
`CurlEasyHandle::appendRequestHeader()` owns and binds the native header list.
`setRequestBody()` moves the upload vector into the easy resource without copying
its bytes; `CURLOPT_POSTFIELDS` borrows that resource's buffer. Configure storage
before attachment, set the body once, and discard the handle on configuration failure.
Consuming `destroy()` detaches and cleans up curl before freeing headers and deleting
its buffer/userdata storage. FetchState has no request-storage cleanup ordering obligation.

An easy registration contains `Any` holding `WeakOwned<FetchState>`, shared by
header/body callback data and `CURLOPT_PRIVATE`. Each callback acquires a tracked
borrow for its operation. State destruction expires weak references before any
of its members are destroyed. Native callback userdata belongs to the easy
resource and survives native cleanup, without a self-borrow cycle. Completion
uses `CURLINFO_PRIVATE` with its historical `char**` output convention to retrieve
the weak reference and borrow the state. Multi and libuv registration payloads
retain `WeakOwned<FetchClient>` and, for polls, the socket value. Callbacks acquire a
tracked borrow before access.

`FetchState` has a default destructor; erasing its owning map entry is sufficient.
`FetchClient::shutdown()` is idempotent, nonthrowing, and returns void.
Owned native resources use consuming, void, nonthrowing cleanup;
failed native detachment/cleanup
terminates rather than permitting dangling callbacks. Do not resume application
JS after a pending native error. `Owned::reset()` expires weak references and
validates active borrowers before invoking consuming `destroy()` or ordinary
deletion. Service destructors perform their own idempotent cleanup; there is no
generic shutdown hook. Weak registration payloads do not obstruct validation;
active callback and external borrows still prevent destruction.

Response close and deferred abandoned-state cleanup move Promise functions into
locals before closing the state, then reject them with AbortError if no native
error is pending. Client teardown instead releases promises without invoking JS.
Close every easy registration before multi cleanup, and keep watchers/timer and
callback targets alive until multi cleanup returns. Prefer an original callback
`pendingError` over curl's generic callback-failure code. Drain deferred libuv
closures before loop destruction, including after failed client creation. The
pending native close callbacks do not access a destroyed service.

Client creation can install callback payloads directly using throwing Any(value)
construction. On any later error or exception, `Owned::reset()` validates
borrowers and destroys the partial object. Its destructor stops registrations
and releases dependencies. Curl cleanup stops native registrations; UV close
schedules deferred deletion and clears application payloads immediately. Registration
payloads are weak, avoiding self-borrow cycles while active callbacks remain tracked.
Factory rollback needs no staged asyncData/timerData/multiData publication step.

On paused-transfer resume failure, close only the easy registration, not the
whole state: retained promises, buffered bytes, and the operation error still
belong to the response. ID-based identity permits this separation.

## Declaration files and checking

Keep `*_impl.d.ts` independent of public facades: it describes the native/JS
boundary, not browser APIs. `global.d.ts` references public exports without
installing them. Prefer inferred facade types unless an explicit declaration is
needed to prevent advertising unsupported APIs, as with `crypto.d.ts`.

Check JS and declarations from the repository root:

```sh
tsc --project tsconfig.json
```

CMake copies runtime JS and declaration files into the build's `javascript/`
directory. Update its distribution list and TypeScript module mappings when
adding or removing modules; keep installed files together.
