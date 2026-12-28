# lazily (C++)

Lazy reactive primitives for C++17 — the **Cell kernel**: two concrete handles
`Source<T, M>` / `Computed<T>` and automatic dependency tracking and cache
invalidation, plus the full [`lazily-spec`][spec] wire protocol, CRDT collection
types, keyed cell collections, Harel state charts, and the distributed CRDT
plane.

A C++ port of the lazily reactive family ([`lazily-rs`][rs], [`lazily-py`][py],
[`lazily-kt`][kt], [`lazily-js`][js], [`lazily-dart`][dart], [`lazily-zig`][zig],
[`lazily-go`][go]) — conformant with [`lazily-spec`][spec] and
[`lazily-formal`][formal]. The concurrency surfaces (thread-safe reactive
context, async reactive context, signaling room, CRDT anti-entropy plane) are
built on `std::thread`, `std::recursive_mutex`, and `std::future`.

## Overview

`lazily` is built on the **Cell kernel** (`#lzcellkernel`): two concrete value
handles, plus a value-less sink. `Cell` is a *concept* (a value-bearing reactive
node) — there is no `Cell<T, K>` handle type.

- **Context** — owns all reactive state and manages the dependency graph
- **`Source<T, M>`** — a node written from outside via `set`/`merge`, folding
  accumulated writes under merge policy `M` (default `KeepLatest`).
  `Source ≡ Source<KeepLatest>`.
- **`Computed<T>`** — a value computed from upstream that automatically tracks
  dependencies. **Guarded by default** (an equal recompute does not propagate,
  matching TC39 `Signal.Computed`) and lazy until made eager.
- **Effect** — a value-less side-effect callback that reruns after tracked
  dependencies invalidate. It sits *outside* the cell hierarchy — nothing can
  read it.

Values are **lazy by default**: dependents are marked dirty on invalidation but
only recomputed when accessed. When you need eager push-style semantics —
recompute immediately, observe `v1 -> v2` with no unset window — make the
computed cell **eager**: `ctx.computed(f).eager()` attaches a puller effect.
Eagerness is graph state (an `eager` bit + side table), not a distinct `Signal`
type; `.eager()` is idempotent and returns the same handle, and `.lazy()`
reverts it.

Every cell is **guarded, always** — there is no unguarded mode. A `Source`
suppresses an equal write; a `Computed` suppresses an equal recompute. The
former `memo` constructor is gone (folded into the guarded `computed`).

Writes are **compile-restricted to source cells**: `set`/`merge` live only on
`Source<T, M>`, so `computed.set(...)` does not compile — write protection with
no runtime gate and no shared base class (distinct handle types; see
§ *Write protection*). Multiple updates can be grouped with `ctx.batch(...)` so
invalidation and effect reruns happen once after the outermost batch exits.

What an effect throws leaves the call that ran it: `set`, `batch` or `effect`.
The effects that were still waiting run with the next write, and the one that
threw runs again when something it reads changes.

> **`Slot` is the storage sense only.** `SlotId`, `SlotNode`, the arena
> free-list, and the wire `SlotValue` name the *position that holds a node* of
> any kind — they are unchanged. Only the former reactive-VALUE sense of "slot"
> became `Computed`. The arena still stores nodes by `SlotId`, but the removed
> `CellHandle<T>` / `SlotHandle<T>` value-handle spellings are not an alternate
> public layer: code uses `Source<T, M>` / `Computed<T>` / `Effect` and the
> corresponding `Context` constructors.

### Latest-durable projection egress

`LatestDurableProjectionCore<K, T>` is the deterministic state-machine core for
publishing each key's latest desired projection to a durable sink. It provides
monotone epochs, one in-flight write per key, pending supersession, retryable
failure, reconnect generation fencing, and a monotone `durable_through`
frontier. `LatestDurableProjection`, `ThreadSafeLatestDurableProjection`, and
`AsyncLatestDurableProjection` add reactive entry and generation handles for
their corresponding execution models.

### Reactive egress and generic effect CAS

`EgressCore<T>` (`egress_core.hpp`, core tier) is the transport-agnostic
delivery authority for an ordered outbound stream: monotone sequence
assignment, a bounded unacknowledged window, a cumulative ACK watermark,
bounded retry with doubling backoff and terminal exhaustion, and a
producer-generation fence (`#lzegress`). `EgressCell`, `ThreadSafeEgressCell`,
and `AsyncEgressCell` (`egress.hpp`) expose `pending` / `inflight` /
`acked_through` / `retry` as memoized `Computed`s and attach exactly one
transport Effect per producer incarnation; the async flavor keeps its readers
synchronous and runs only the claim/send loop on the attachment's worker.

`EffectCasCore<K, A, P, R, E>` (`effect_cas_core.hpp`, core tier) is the generic
keyed compare-and-swap effect authority (`#lzeffectcas`): stable effect
identity, opaque expected authority, keyed single-flight, latest-wins
supersession, logical-clock retry, reconnect fencing, exact terminal receipts,
and resumable ordered plans. Backends stay application-owned behind one atomic
compare-and-apply (`EffectApply`).

## Feature Set

Coverage by feature family across every binding, generated from
`coverage.json` in lazily-spec. Legend: ✅ shipped · `~` partial · `—` absent · `⊘` not applicable. The
canonical matrix with per-cell notes and platform carve-outs lives in
[`lazily-spec` § Cross-Language Coverage](https://github.com/lazily-hub/lazily-spec/blob/main/docs/coverage.md).

<!-- coverage-table:start -->
#### Summary — family × language

| Family | Rust | Python | Kotlin | JS | Dart | Zig | Go | C++ | C# | GDScript |
| --------- | :----: | :------: | :------: | :--: | :----: | :---: | :--: | :---: | :--: | :--------: |
| Reactive graph | ✅ | ~ | ~ | ~ | ✅ | ✅ | ✅ | ✅ | ✅ | ~ |
| Materialization | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Family sync | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Statecharts | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| View | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Keyed collections | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Reactive queue | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Broadcast topic | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Work queue | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| CRDT data types | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Lossless tree | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Egress | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ~ |
| Ingress | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Wire codec | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Transport & FFI | ✅ | ~ | ~ | ~ | ~ | ✅ | ✅ | ~ | ✅ | — |
| Message passing | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Reliable sync | ~ | ~ | ~ | ✅ | ~ | ~ | ~ | ~ | ✅ | — |
| Durable owner | ✅ | — | — | — | — | — | — | — | — | — |
| Durable capability tiers | ~ | ~ | ~ | ~ | ~ | ~ | ~ | ~ | ~ | ~ |
| Distributed plane | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Causal receipts | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Security boundary | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Membership | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Coordination | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Presence | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Temporal | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Rate shaping | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Windowing | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Resilience | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Portable stdlib | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Service plane | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |
| Instrumentation | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — |

**Roll-up rule:** a family cell is `✅` only when *every required* row in that family is `✅`; `~` when the family is mixed (some shipped or partial); `—` when no required row is shipped or partial; `⊘` only when every required row in the family is not applicable. Rows the spec marks **MAY** (`optional`) are excluded from the roll-up — declining an optional feature is not a gap.

A family cell summarises 86 feature rows. For row-level marks, per-cell notes, and platform carve-outs see [the canonical coverage matrix in `lazily-spec`](https://github.com/lazily-hub/lazily-spec/blob/main/docs/coverage.md).
<!-- coverage-table:end -->

CRDT convergence and the wire protocol are pinned by the shared conformance fixtures
and JSON Schemas in `lazily-spec` and the Lean models in `lazily-formal`.

`<lazily/sim_consumer_testkit.hpp>` provides the public consumer boundary parity
harness. It runs one materialized generated history through narrow in-memory world
evidence and explicitly selected PostgreSQL, NATS, or external-process adapters,
failing construction on incomplete topology and reporting the first divergent step.
The in-memory evidence is limited to stable identity, step count, and immutable action
trace entries; service probes and exact materialized histories stay on real adapters.

## Benchmark highlights

Micro-benchmarks on `x86_64` with GCC 16, C++17 (`-O3`). Full results in
[BENCHMARKS.md](BENCHMARKS.md).

| Benchmark | Context | ThreadSafeContext |
|---|---:|---:|
| cached read | 23 ns | 22 ns |
| cold first get | 97 ns | 107 ns |
| fan-out 256 | 1.12 us | 1.68 us |
| set_cell high_fan_out 512 | 3.26 us | — |
| memo equality suppression | 34 ns | 38 ns |
| batch storms 64 | 4.22 us | 3.63 us |

**Scale (up to 10M cells — Google Sheets capacity, 20M nodes):** build ~1.4 s,
**cold recalc ~415 ms (~41 ns/formula — ~3× faster than lazily-rs at 1M)**,
viewport recalc (edit 1, read 1k) **~44 us** — independent of sheet size thanks
to the lazy pull-based model. Full table in
[BENCHMARKS.md](BENCHMARKS.md#scale-up-to-10m-cells--google-sheets-capacity--lzscalebench).

**Thread-safe concurrency (v0.5.0):** three opt-in lock policies ship. The
default `ThreadSafeContext` (recursive mutex) is unchanged. `RwThreadSafeContext`
(`shared_mutex`) scales cached reads ~2.6× at 16 threads; the new
`ScalableThreadSafeContext` (`ScalableRwLock`, per-cacheline reader counters)
scales cached reads **near-linearly — ~925 Mops/s at 16 threads (~73× the RW
plateau)**, at the cost of slower writes (writer scans a 128-slot reader pool).
Validated race-free under ThreadSanitizer. Choose by workload — see
[BENCHMARKS.md](BENCHMARKS.md#thread-safe-concurrency--read-scaling).

**Performance roadmap:** [ROADMAP.md](ROADMAP.md) — shipped optimizations
(v0.3.0–v0.5.0), the A3 lock-free analysis, and recommended next paths
(B inline value storage, D/E node-layout, distributed-computing IPC/CRDT paths).

**Cross-process zero-copy transport (v0.7.0):** large payloads cross the IPC
plane as small descriptors (not copies) via a pluggable `BlobBackend` —
`InProcessBackend` (wraps `ShmBlobArena`), `ShmBackend` (POSIX shm, Linux), and
an Apache Arrow adapter (consumer-provided). Wire shrinks ~459× at 64 KB;
resolve is zero-copy. Spec: lazily-spec `zero-copy-transport.md`. See
[BENCHMARKS.md](BENCHMARKS.md#zero-copy-transport-transporthpp).

**Reliable sync (v0.10.0, `#lzsync`):** delivery-reliability over the
`Snapshot`/`Delta`/`CrdtSync` planes — `<lazily/reliable_sync.hpp>`. Three pure
pieces (no I/O, clock, or storage engine): a `ResyncCoordinator` (gap detection →
`ResyncRequest`, multi-epoch-span deltas, idempotent re-delivery for exactly-once
effect), a `DurableOutbox`/`InMemoryOutbox` (append-before-send, replay-from-cursor
on reconnect for at-least-once delivery), and `OrSet`/`WireLwwRegister` liveness
cells on the CRDT plane. The full-duplex `SyncDriver` composes them over a
caller-supplied `IpcSink`/`IpcSource`/`Clock`/`SnapshotProvider` seam — the host
owns threads, cadence, and backoff. `ResyncRequest`/`OutboxAck` are two new
`IpcMessage` variants (FFI kinds 4/5). Pinned by
`lazily-spec/conformance/reliable-sync/` and `lazily-formal` `ReliableSync.lean`.

**Document/outbox parity (v0.16.1):** `CrdtTree<T>` is the C++17 structural
lossless-document contract implemented by `TextCrdt`. `StoredOutbox<Store>` is
the single byte-store-independent acknowledgement/prune/replay protocol;
`InMemoryOutbox` now uses it, and `FileOutbox` supplies a locked append-only
journal whose persisted cursor folds with `max`, including across stale handles.

## Usage

```cpp
#include <lazily/lazily.hpp>

lazily::Context ctx;
auto a = ctx.source(2);                 // Source<int>
auto b = ctx.source(3);
auto sum = ctx.computed<int>([=](lazily::Context& c) {
  return a.get(c) + b.get(c);           // Computed<int>, guarded
});

assert(sum.get(ctx) == 5);
a.set(ctx, 10);
assert(sum.get(ctx) == 13);

// Eager: make the computed cell recompute on every invalidation.
auto eager = ctx.computed<int>([=](lazily::Context& c) {
  return a.get(c) + b.get(c);
}).eager(ctx);
// eager.set(...)  // would NOT compile — writing a computed cell is an error.
```

### The reactive kernel

- **`Source<T, M>`** — a value written from outside via `set`/`merge`, folding
  under merge policy `M` (default `KeepLatest`). Guarded: an equal write is a
  no-op. Invalidates dependent computed cells when it changes.
- **`Computed<T>`** — a value computed from upstream that tracks its
  dependencies and recomputes when read after an upstream change. **Guarded by
  default** (an equal recompute does not propagate); `.eager()` makes it eager,
  `.lazy()` reverts it — retiring `Signal`.
- **Effect** — a value-less side-effect sink outside the cell hierarchy.

Values are **lazy by default**. When you need eager push-style semantics,
`.eager()` the computed cell. Writes are compile-restricted to source cells:
`computed.set(...)` does not build.

### Teardown: disposal, scopes, and degree introspection

Handles are copyable ids, not owners, so dropping every handle to a node
reclaims nothing — the node and its edge on each dependency live as long as the
`Context`. Under subscribe/unsubscribe churn that is unbounded growth in both
memory and propagation cost. Tear nodes down explicitly:

```cpp
ctx.dispose_slot(derived);   // detaches both edge directions, recycles the id
ctx.dispose_cell(source);
ctx.dispose_effect(watcher);
```

Disposal is idempotent and kind-checked: disposing twice is a no-op, and a
stale handle whose id has since been recycled onto a node of another kind will
not tear that node down. **Reading a disposed node throws
`lazily::DisposedError`** — and so does the next recompute of a live reader that
still names one, rather than silently serving a stale value.

`Context::scope()` returns a `TeardownScope`: an RAII guard that disposes the
nodes created through it, in reverse creation order, when it ends.

```cpp
lazily::Context ctx;
auto topic = ctx.cell<long long>(0);
{
  auto conn = ctx.scope();                       // per-connection lifetime
  auto a = conn.computed<long long>([topic](lazily::Context& c) {
    return c.get_cell(topic) + 1;
  });
  conn.effect([a](lazily::Context& c) {
    c.get(a);
    return lazily::CleanupFn([] { /* ... */ });
  });
}                                                // both disposed here
```

`TeardownScope` is **move-only** — a copyable scope would hold two owned-id
lists naming the same nodes and double-dispose. Call `end()` to tear down before
the enclosing block closes, or `disarm()` to cancel teardown entirely, which
leaves the nodes untouched and individually disposable under plain context
ownership.

`end()` disposes every member even when a cleanup throws, and then throws the
first exception. A destructor cannot throw, so the same exception terminates the
program when the enclosing block closes the scope: call `end()` when a cleanup
can throw.

Scoping bounds *teardown*, not visibility: a scope's nodes read parent-owned and
sibling-scope-owned nodes freely, and nodes outside a scope may read into it.
Ending a scope therefore carries the same hazard as disposing its members one at
a time — an outside reader that still names a scoped node throws on its next
recompute.

`dependent_count` / `dependency_count` expose the size of a node's reverse and
forward edge sets, for any handle kind. Counts only, never the sets themselves,
so graph shape is assertable without any path to the arena:

```cpp
assert(ctx.dependent_count(topic) == 8);   // live subscribers, not total created
assert(ctx.dependency_count(derived) == 1);
```

### Keyed reactive collections (`ReactiveMap`)

`ReactiveMap<K, V, H>` is the one keyed primitive: it maps keys to per-entry
reactive nodes of a single handle kind — `Source<V>` (input cells) or
`Computed<V>` (derived values) — with **reactive membership and order**. It has
two specializations (`#reactivemap`):

- **`SourceMap<K, V>`** — input-cell entries. Adds cell-only `set` and eager
  value-minting (`entry` / `entry_with`).
- **`ComputedMap<K, V>`** — derived-slot entries. `get_or_insert_with` mints a slot on
  first access (**lazy materialization**); `materialize_all` pre-mints the keyset
  (**eager**). A slot's value is derived, so `ComputedMap` has no `set`. There is no
  eager/lazy mode flag — lazy is mint-on-access, eager is the pre-mint loop.

```cpp
lazily::Context ctx;
lazily::ComputedMap<uint32_t, uint32_t> slots(ctx);

// Lazy: a slot is minted on first access ("materialize on pull").
assert(slots.present_count() == 0);
assert(slots.get_or_insert_with(ctx, 5, [](const uint32_t& k) { return k * 3; }) == 15);
assert(slots.present_count() == 1);

// Eager: pre-mint the whole keyset up front — observationally identical.
lazily::ComputedMap<uint32_t, uint32_t> eager(ctx);
eager.materialize_all(ctx, {0, 1, 2}, [](const uint32_t& k) { return k * 3; });
assert(eager.present_count() == 3);
```

Minting is **observationally transparent** — a value read is identical whether the
entry was pre-minted or minted on access; eager only changes allocation timing and
memory. Membership is tracked by a dedicated version cell, so `len` / `keys`
readers recompute only on add/remove (or reorder for `keys`), never on a per-entry
value change. The contract is proved in lazily-formal (`Materialization.lean`) and
exercised against the shared lazily-spec `conformance/materialization/*` fixtures.
The `Send + Sync` (`ThreadSafeReactiveMap`) and async (`AsyncReactiveMap`) flavors
carry the same `SourceMap` / `ComputedMap` specializations.

### State charts

```cpp
lazily::Context ctx;
auto def = lazily::ChartBuilder()
  .state(lazily::StateBuilder::compound("root", "off"))
  .state(lazily::StateBuilder::atomic("off").parent("root").on("toggle", "on"))
  .state(lazily::StateBuilder::atomic("on").parent("root").on("toggle", "off"))
  .build().value();

lazily::StateChart chart(ctx, std::move(def));
std::unordered_map<std::string, bool> guards;
assert(chart.active_leaves(ctx)[0] == "off");
chart.send(ctx, "toggle", guards);
assert(chart.active_leaves(ctx)[0] == "on");
```

### CRDTs

```cpp
lazily::TextCrdt a(1);
a.insert_str(0, "hello world");

lazily::TextCrdt b(2);
auto delta = a.delta_since({});
b.apply_delta(delta);
assert(b.text() == "hello world");
```

### Reactive queue

```cpp
lazily::Context ctx;
auto q = lazily::QueueCell<std::string>::bounded(ctx, 2);

q.push(ctx, "a");
q.push(ctx, "b");
assert(q.try_push(ctx, "c") == lazily::PushResult::Full);  // backpressure

// A reactive reader observing the head — invalidated only when head changes.
auto head = ctx.computed<std::optional<std::string>>([&](lazily::Context& c) {
  return q.head(c);
});
assert(ctx.get(head).value() == "a");

assert(q.pop(ctx).value() == "a");
assert(ctx.get(head).value() == "b");  // head reader sees the new head

q.close(ctx);
assert(q.try_pop(ctx).is_closed());    // closed + empty → Closed (≠ Empty)
```

The same Core surface is available as `ThreadSafeQueueCell<T>` on a
`ThreadSafeContext` and `AsyncQueueCell<T>` on an `AsyncContext`. Queue state
itself needs no await, so every flavor exposes synchronous memoized reader
kinds and clears exactly the changed readers in one batched frontier.

### Competing-consumer work queue

`WorkQueueCell<T>` provides exclusive FIFO claims with visibility deadlines,
worker-scoped acknowledgements, tail retries, and bounded dead-letter handling.
Item ids remain stable across retries while every claim receives a fresh
delivery id. Its four reactive readers invalidate independently.

`ThreadSafeWorkQueueCell<T>` and `AsyncWorkQueueCell<T>` expose the same
caller-driven lease clock and operation surface. `ThreadSafeTopicCell<T>` and
`AsyncTopicCell<T>` likewise preserve `TopicCell<T>`'s per-subscriber cursor and
invalidation contract.

```cpp
lazily::WorkQueueCell<std::string> work(ctx, 10, 3);
work.push(ctx, "job");
auto delivery = work.claim(ctx, "worker-a", 100).value();
assert(work.ack(ctx, "worker-a", delivery.delivery_id));
```

## Architecture

- **Context owns all nodes** in a `std::vector<std::optional<Node>>` indexed by
  `SlotId` (uint64_t) — cache-friendly, allocation-light, no hash probes on the
  read path.
- **Lightweight Copy handles** — `Source<T, M>`, `Computed<T>`, and `Effect`
  carry `SlotId`s; every value lives in the `Context`.
- **Write protection by distinct types** — `set`/`merge` are declared only on
  `Source<T, M>`, so `computed.set(...)` fails to compile with no runtime check
  and no base class. Proved by `tests/test_cell_kernel.cpp` (`has_set<>`
  `static_assert`) and the WILL_FAIL build
  `tests/compile_fail_formula_set.cpp`.
- **Eagerness is graph state** — an eager `Computed` (`computed().eager()`)
  carries an `eager` bit on its node plus an `eager_by_` side table in the
  Context (puller effect id), cleared on `.lazy()`/dispose. No `Signal` type.
- **Type erasure** via `std::shared_ptr<void>` + `std::type_index` — the
  Context stores heterogeneous node types in a single `std::variant`.
- **SmallFn** — small-buffer-optimized type-erased callable (replaces
  `std::function` for compute/effect closures, zero heap allocation for typical
  lambdas).
- **SmallVec** — inline edge storage (same 24-byte footprint as `std::vector`
  but zero heap allocation for 0–2 edges, the common dependency fan-out).
- **Pull-based lazy recompute** with dependency tracking, cycle detection, and
  memo equality guard.
- **Batch coalescing** — cell writes inside a batch defer invalidation to the
  outermost boundary, producing one coalesced cascade.
- **Thread-safe context** wraps Context with `std::recursive_mutex`.
- **Async context** uses `std::future`/`std::thread` for async computations with
  revision tracking and stale-completion discard.
- **C-ABI FFI** — `lazily_ffi` shared library exports the `extern "C"` boundary
  (channel send/recv, message validate/kind/clone).

## Build and integration

For local build, test, and benchmark commands, see
[CONTRIBUTING.md](CONTRIBUTING.md).

### CMake integration

```cmake
add_subdirectory(lazily-cpp)
target_link_libraries(your_target PRIVATE lazily)
# For C-ABI FFI:
# target_link_libraries(your_target PRIVATE lazily_ffi)
```

### wasm32 (Emscripten)

```bash
make wasm-core       # single-threaded tier: build + replay conformance under Node
make wasm-threaded   # -pthread tier
make wasm            # both, then audit the capability matrix
```

Include **`<lazily/core.hpp>`** on wasm — the kernel, collections, keyed order,
and statechart, with a closure that is standard library only.
`<lazily/lazily.hpp>` is the **native-only umbrella**: it pulls in
`transport.hpp` (POSIX `shm_open`/`mmap`) and `reliable_sync.hpp` (file-backed
durable outbox), which have no wasm implementation. Both refuse to compile under
`__EMSCRIPTEN__` rather than failing obscurely at link time.

Three explicitly-labelled tiers — **core**, **threaded** (`-pthread`, requiring
SharedArrayBuffer and COOP/COEP headers from the host), and **native-only**
(excluded) — so no build silently drops features. The per-family capability
matrix in [WASM.md](WASM.md) is generated from the fixture manifests the wasm
runs actually produced and is CI-enforced; wasm benchmark numbers live in their
own section of [BENCHMARKS.md](BENCHMARKS.md) and are not comparable to native.

## Modules

| Header | Module |
|--------|--------|
| `cell.hpp` | The Cell kernel — the two concrete handles `Source<T, M>` / `Computed<T>` (guarded), `.eager()`/`.lazy()` transitions (`#lzcellkernel`) |
| `context.hpp` | Reactive graph engine (Context, `source`/`computed`/`.eager()`, eager side table, Effect, batch; internal Slot/Cell nodes + handles) |
| `small_fn.hpp` | SmallFn — small-buffer-optimized type-erased callable |
| `small_any.hpp` | SmallAny — small-buffer type-erased value (inline value storage, optimization B) |
| `small_vec.hpp` | SmallVec — inline edge storage (0–2 elements inline, heap fallback) |
| `rc_ptr.hpp` | RcPtr/ArcPtr smart pointers (closures), RcTraits/ArcTraits value-storage traits |
| `state_machine.hpp` | Flat state machine (Cell-backed FSM) |
| `statechart.hpp` | Full Harel/SCXML state charts (compound, parallel, history, actions, guards) |
| `collections.hpp` | SourceTree, keyed reconciliation (LIS) (re-exports `SourceMap` / `ComputedMap` / `ReactiveMap`) |
| `reactive_family.hpp` | `ReactiveMap<K, V, H>` — unified keyed cell/slot collection with reactive membership + order; `SourceMap` (`set` + eager `entry`) and `ComputedMap` (`get_or_insert_with` lazy mint / `materialize_all` eager pre-mint) specializations (`#reactivemap`) |
| `thread_safe_reactive_family.hpp` | `ThreadSafeReactiveMap` — `Send + Sync` keyed collection over ThreadSafeContext (mutex-guarded present set); `ThreadSafeSourceMap` / `ThreadSafeComputedMap` (`#reactivemap`) |
| `async_reactive_family.hpp` | `AsyncReactiveMap` — keyed collection over AsyncContext (`observe` → `std::optional<V>`, eventual transparency); `AsyncSourceMap` / `AsyncComputedMap` (`#reactivemap`) |
| `queue.hpp` | QueueCell (SPSC/MPSC reactive queue) + QueueStorage adapter + VecDequeStorage |
| `work_queue.hpp` | WorkQueueCell competing-consumer claims, leases, retries, and dead letters |
| `relay.hpp` | RelayCell conflating relay + `BackpressurePolicy` + `SpillStore` + `Transport` (InProc/Framed) + Outbox/Inbox roles + Rate/Window/Expiry/Priority/`KeyedRelay` policies (`#relaycell`) |
| `sim_consumer_testkit.hpp` | Consumer simulation parity harness over narrow world evidence and selected real/external boundaries |
| `sem_tree.hpp` | Memoized semantic tree (incremental fold, memo equality guard) |
| `thread_safe.hpp` | `BasicThreadSafeContext<Policy>` — `ThreadSafeContext` (recursive_mutex, default) + `RwThreadSafeContext` (shared_mutex) + `ScalableThreadSafeContext` (reader-scalable lock) |
| `async_context.hpp` | AsyncContext (Empty/Computing/Resolved/Error lifecycle) |
| `hlc.hpp` | Hybrid logical clock, StampFrontier |
| `crdt.hpp` | TextCrdt (+ delta sync), SeqCrdt, LwwRegister, MvRegister, PnCounter |
| `crdt_tree.hpp` | C++17 `CrdtTree<T>` structural contract (`#lzcrdttree`) |
| `lossless_tree_crdt.hpp` | LosslessTreeCrdt (M1, dotted-frontier anti-entropy) |
| `stable_id.hpp` | Manufactured identity (anchors, content hashes, word-LCS alignment) |
| `ipc.hpp` | IPC wire types (Snapshot/Delta/CrdtSync), NodeKey, ShmBlobArena, PeerPermissions, CapabilityHandshake (carrying a negotiated `Codec`, not a free string) |
| `codec.hpp` | Private internal framing — `encode`/`decode` the `IpcMessage` tree as an internally-tagged MessagePack envelope. Same-binding serialization only; **not** the spec's `msgpack` wire (`#lzcppmsgpackwire`) |
| `msgpack_codec.hpp` | `msgpack` **cross-language binary default** — `encode_msgpack`/`decode_msgpack` the externally-tagged, named-field `IpcMessage` frame (protocol.md § Frame codecs, `#lzcppmsgpackwire`) |
| `msgpack.hpp` | Minimal zero-dependency MessagePack packer/unpacker backing both |
| `codec_dispatch.hpp` | `codec_encode`/`codec_decode` and `negotiated_encode`/`negotiated_decode` — the negotiated `Codec` selects the encoder, so the private framing is unreachable from a token (`#lzcppcodecdispatch`) |
| `json_codec.hpp` | `json` **reference codec** — `encode_json`/`decode_json` the externally-tagged `IpcMessage` envelope (protocol.md § Frame codecs, `#lzcppjsoncodec`) |
| `json.hpp` | Minimal zero-dependency JSON DOM/parser/writer backing the reference codec |
| `reliable_sync.hpp` | Reliable sync plus `OutboxStore`, `StoredOutbox<S>`, `InMemoryStore`, and locked `FileOutboxStore` |
| `transport.hpp` | Cross-process zero-copy transport — pluggable `BlobBackend` (`InProcessBackend`/`ShmBackend`), spill/resolve, `BlobRouter` |
| `receipt.hpp` | Causal receipts, StateProjectionMirror |
| `command.hpp` | Command plane (command-plane-v1), CrdtPlaneRuntime, instrumentation |
| `signaling.hpp` | WebRTC signaling room (peer discovery, SDP/ICE relay) |
| `temporal.hpp` | Temporal sources over a logical clock — `TimerCell` / `IntervalCell` / `CronCell` / `DeadlineCell` (+ `TimelineSource` cores, `ManualClock`) (`#lztime`) |
| `rateshape.hpp` | Rate-shaping operators — `DebounceCell` / `ThrottleCell` / `SampleCell` / `ProbabilisticSampleCell` (+ compute cores, deterministic `Lcg`) (`#lzrateshape`) |
| `membership.hpp` | Membership + Phi-accrual failure detection — `MembershipCell` / `PeerSet` / `PeerChangeEvent` / `PhiAccrual` (`#lzmemb`) |
| `coordination.hpp` | Distributed coordination — `LeaseCell` / `LeaderCell` / `LockCell` / `SemaphoreCell` / `BarrierCell` (+ `quorum`) with monotone fencing tokens (`#lzcoord`) |
| `presence.hpp` | Presence + ephemeral plane — `PresenceCell` / `AwarenessCell` / `EphemeralCell` + `Ephemeral`/`Durable` markers over TTL (`#lzpresence`) |
| `windowing.hpp` | Stream windowing — `TumblingCountWindow` / `TumblingTimeWindow` / `SlidingWindow` / `SessionWindow` over the merge algebra (`#lzwindow`) |
| `resilience.hpp` | Fault tolerance — `CircuitBreakerCell` / `RetryPolicyCell` / `BulkheadCell` / `TimeoutCell` (`#lzresilience`) |
| `service.hpp` | Embedded-service plane — `HealthCell` / `ReadinessCell` / `DiscoveryCell` / `ServiceRegistry` (`#lzservice`) |
| `ingress.hpp` | Transport-agnostic reactive ingress — `IngressCore` admission algebra + `IngressCell` / `ThreadSafeIngressCell` / `AsyncIngressCell` shells; keyed lifecycle scopes, generation fence, reorder buffer, freshness horizon, three receipt channels, and the `IngressTransportSeam` / `InProcIngress` delivery seam (`#designimplementtransport`) |
| `egress_core.hpp` | Reactive egress delivery authority — `EgressCore` (sequence, window, cumulative ACK, retry budget, generation fence); std-only, core tier (`#lzegress`) |
| `egress.hpp` | Reactive egress shells — `EgressCell` / `ThreadSafeEgressCell` / `AsyncEgressCell` + `EgressTransport` attachment, one transport Effect per incarnation (`#lzegress`) |
| `effect_cas_core.hpp` | Generic keyed effect compare-and-swap — `EffectCasCore` / `EffectIntent` / `EffectPlan` / `EffectApply`; std-only, core tier (`#lzeffectcas`) |
| `ffi.hpp` | C-ABI FFI boundary (LazilyFfiChannel, extern "C" exports) |

## The lazily family

`lazily` is one reactive model — the Cell kernel, keyed collections, state
charts, CRDTs, and the distributed plane — implemented natively per language and
held to the same behaviour by a shared conformance corpus.

- [`lazily-spec`][spec] — the language-agnostic wire protocol, JSON Schemas, and
  the canonical conformance corpus every binding replays. It also carries the
  generated cross-language feature matrix; that table is the one to read rather
  than any per-binding copy.
- [`lazily-formal`][formal] — the **Lean 4 formal model**. Not a binding: it is
  the neutral formal home every binding depends on *equally*, and this C++
  implementation is one of its consumers.

| Repo | Language |
|---|---|
| [`lazily-rs`][rs] | Rust — the reference implementation |
| [`lazily-py`][py] | Python |
| [`lazily-go`][go] | Go |
| [`lazily-kt`][kt] | Kotlin / JVM |
| [`lazily-js`][js] | JavaScript / TypeScript |
| [`lazily-cs`][cs] | C# / .NET |
| **`lazily-cpp`** | C++ — you are here |
| [`lazily-zig`][zig] | Zig |
| [`lazily-dart`][dart] | Dart / Flutter |
| [`lazily-react`][react] | React / Preact bindings layered over [`lazily-js`][js] — not a separate language binding |

## License

Apache-2.0 — see [LICENSE](LICENSE) and [NOTICE](NOTICE).

[spec]: https://github.com/lazily-hub/lazily-spec
[formal]: https://github.com/lazily-hub/lazily-formal
[rs]: https://github.com/lazily-hub/lazily-rs
[py]: https://github.com/lazily-hub/lazily-py
[kt]: https://github.com/lazily-hub/lazily-kt
[js]: https://github.com/lazily-hub/lazily-js
[cs]: https://github.com/lazily-hub/lazily-cs
[dart]: https://github.com/lazily-hub/lazily-dart
[zig]: https://github.com/lazily-hub/lazily-zig
[go]: https://github.com/lazily-hub/lazily-go
[react]: https://github.com/lazily-hub/lazily-react
