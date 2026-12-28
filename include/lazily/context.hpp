#ifndef LAZILY_CONTEXT_HPP
#define LAZILY_CONTEXT_HPP

#include <lazily/rc_ptr.hpp>
#include <lazily/small_fn.hpp>
#include <lazily/small_vec.hpp>
#include <lazily/types.hpp>

#include <cassert>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace lazily {

// ── Forward declarations ──
template <typename Traits = RcTraits> class ContextImpl;

template <typename Traits = RcTraits> class TeardownScopeImpl;

// The fortified per-recompute compute view (defined below, after ContextImpl).
// It carries the recomputing node id AS A VALUE and is the sole tracking-read
// surface passed to every compute/effect closure (#lzcellkernel, spec
// cell-model.md §"Dependency tracking (the fortified compute view)").
template <typename Traits = RcTraits> class ComputeImpl;

// ── ComputeOps — the compute-time operations subset (#lzcellkernel) ──
//
// The C++17 spelling of lazily-rs's `ComputeOps` trait: the operations subset a
// compute/effect closure may reach, implemented by exactly two types — the
// owning `ContextImpl` (ambient / untracked read surface) and the per-recompute
// `ComputeImpl` view (reads register a dependency edge against the recomputing
// node). C++17 has no `concept`, so the "concept" is a trait plus `enable_if`:
// handle methods (`Source::get(cx)` etc.) are genericized over any `C` for which
// `is_compute_ops_v<C>` holds, so they accept a `Context` or a `Compute` alike.
template <typename C> struct is_compute_ops : std::false_type {};
template <typename Traits> struct is_compute_ops<ContextImpl<Traits>> : std::true_type {};
template <typename Traits> struct is_compute_ops<ComputeImpl<Traits>> : std::true_type {};
template <typename C>
inline constexpr bool is_compute_ops_v =
    is_compute_ops<std::remove_cv_t<std::remove_reference_t<C>>>::value;

// The Cell kernel handles (defined in cell.hpp). Forward declared here so
// `Context`'s constructor surface (`source`/`computed`) can name the return
// types; they are dependent on the member template's own `T`, so an incomplete
// declaration is sufficient at this point.
struct KeepLatest; // defined in merge.hpp
// The default policy lives on THIS forward declaration (a default template
// argument may be specified only once), so `Source<T>` resolves everywhere the
// forward declaration is visible — cell.hpp's definition omits the default.
template <typename T, typename M = KeepLatest> class Source;
template <typename T> class Computed;

/// Default Context — uses non-atomic RcPtr (≈ Rust Rc).
using Context = ContextImpl<RcTraits>;

/// Default fortified compute view (≈ lazily-rs `Compute`) — the sole
/// tracking-read surface handed to a value-threaded compute/effect closure.
using Compute = ComputeImpl<RcTraits>;

/// Default teardown scope — the RAII handle returned by `Context::scope()`.
using TeardownScope = TeardownScopeImpl<RcTraits>;

/// Reading a node that has been disposed (#lzspecedgeindex).
///
/// Thrown by every read path — `get`, `get_cell`, `get_rc`, `get_cell_rc` — when
/// the node behind the handle is gone from the arena, and thrown transitively
/// out of a live reader's recompute when that recompute reads a disposed
/// dependency.
///
/// This is deliberately an error rather than a stale, default, or recycled
/// value. A binding that returns the last-computed value makes "torn down"
/// indistinguishable from "legitimately this value", and a use-after-dispose
/// bug then surfaces as a wrong number far from its cause. Note the
/// asymmetry the corpus pins: *reading* a disposed node throws, but *disposing*
/// one again is a no-op, so teardown paths stay idempotent.
class DisposedError : public std::runtime_error {
public:
  DisposedError()
      : std::runtime_error("lazily: read after dispose — the node behind this handle has been "
                           "torn down") {}
};

using EdgeVec = SmallVec<SlotId, 2>;
// Dogfood the library's own SmallFn primitive for per-effect cleanup closures.
// SmallFn's null state is `vtable_ == nullptr`, so no optional<> wrapper is
// needed. Capturing cleanups up to 32 bytes inline → no per-effect heap alloc
// (#lzcppsmallfncleanup).
using CleanupFn = SmallFn<void(), 32>;

// ── Dependency-edge set (#lzspecedgeindex) ──
//
// Edge registration must be idempotent, so every insert tests membership. A
// linear scan makes that O(degree), and since a recompute removes and
// re-registers every edge, building or notifying a width-N fan-out costs
// ~N^2/2 comparisons. At N=4096 that is a visible regression; at N=1e6 it does
// not finish. Above a measured degree threshold EdgeSet promotes to a hash
// index so insert/remove stay amortized O(1).
//
// The threshold is NOT portable — it is where a scan over contiguous SlotIds
// crosses the cost of one hash probe, and it moves with both the scan's cache
// behaviour and the hash. lazily-rs measured 170 with SipHash and 40 with a
// multiply-shift finalizer; neither number transfers here.
//
// Measured for this binding by sweeping THIS constant and nothing else
// (benches/pubsub_load.cpp, g++ -O2 -march=native, 3 runs averaged, notify ns
// per subscriber). Each column is a fan-out width; each row a promote setting,
// so a cell is indexed when width >= promote and scanned otherwise:
//
//   promote \ width   24    32    40    48    64    80    96
//              24   25.0  25.6  25.7  25.4  25.0  26.2  26.2
//              32   23.3  25.7  25.9  25.6  24.7  26.2  26.3
//              48   23.2  25.2  30.0  25.6  25.0  25.9  26.0
//              64   22.5  25.1  29.5  33.2  24.3  25.8  26.6
//              96   23.5  25.0  30.1  33.9  39.5  45.9  25.1
//             128   22.9  25.3  30.1  33.8  39.9  45.9  50.2
//
// Read down a column: the indexed cells sit at ~25 ns regardless of width, the
// scanned ones climb with it. At width 24 the scan wins by ~2 ns, at 32 it is a
// tie, and from 40 up the index wins and the gap widens. The crossover is
// therefore degree ~32, and promote is set there.
//
// A first attempt measured this as ~96 by comparing an always-indexed build
// against an always-scanning one. That is the wrong experiment: forcing an
// index onto every one-element dependency list charges its overhead to the wide
// dependents list, inflating the apparent crossover ~3x. Only sweeping the
// threshold in isolation gives the real number.
#ifndef LAZILY_EDGE_INDEX_PROMOTE
#define LAZILY_EDGE_INDEX_PROMOTE 32
#endif
// Demote is deliberately far below promote. A dependent list oscillates by one
// on every recompute — edges are removed and re-registered — so a single shared
// boundary makes a list sitting at the threshold tear down and rebuild its whole
// index on every publish. Measured with promote == demote == 96: 145.5 ns/sub at
// width 96 and 141.0 at 97, against 25.8 at width 98 one rung away, a 5.5x spike
// visible at exactly two widths and nowhere else. The 4x gap here puts the whole
// oscillation band inside the indexed regime.
#ifndef LAZILY_EDGE_INDEX_DEMOTE
#define LAZILY_EDGE_INDEX_DEMOTE 8
#endif

// TRADEOFF, measured not assumed. EdgeSet is 32 bytes against EdgeVec's 24 (one
// owning pointer), and a SlotNode holds two of them, so every node grows 16
// bytes whether or not it is ever wide. On the one benchmark that iterates a
// wide dependent list without touching any edge — set_cell_invalidation /
// high_fan_out / 512, which invalidates 512 lazy slots that are never read —
// that costs 20% (2.14 -> 2.58 us, stable over 7 runs). Everything that
// actually registers edges gets faster, including the low-degree cases:
// dependency_fan_out / 32 is 14% faster and / 256 is 15% faster.
//
// Indexing BOTH directions is what buys that, and it is not optional. A variant
// keeping `dependencies` as a plain EdgeVec removes the 20% entirely, but a slot
// reading N distinct cells then keeps the full O(N^2) on its own dependency
// list — measured identical to the unfixed baseline (ns per dependency, one slot
// reading N cells, recompute):
//
//   N            1024    4096   16384   65536  262144
//   dependents-only index  115.1   400.8  1587.1  5932.0 25126.8
//   both indexed            18.6    21.4    22.7    24.8    55.6
//
// Fan-in degree is degree. Half-fixing it would leave the same defect reachable
// from the mirror shape, so the 16 bytes are paid on every node.

/// Ordered, deduplicated set of edges. Scans while small; hash-indexed when
/// wide. The index is owned by the set, so it moves with it, dies with it, and
/// can never be aliased onto a recycled id — unlike a side table keyed by owner.
class EdgeSet {
public:
  static constexpr size_t kPromote = LAZILY_EDGE_INDEX_PROMOTE;
  static constexpr size_t kDemote = LAZILY_EDGE_INDEX_DEMOTE;
  static_assert(kDemote <= kPromote, "demote must not exceed promote");

  EdgeSet() = default;
  ~EdgeSet() = default;
  EdgeSet(EdgeSet&&) noexcept = default;
  EdgeSet& operator=(EdgeSet&&) noexcept = default;

  EdgeSet(const EdgeSet& other) : edges_(other.edges_) {
    if (other.index_) rebuild_index();
  }
  EdgeSet& operator=(const EdgeSet& other) {
    if (this != &other) {
      edges_ = other.edges_;
      index_.reset();
      if (other.index_) rebuild_index();
    }
    return *this;
  }

  // Read API mirrors the plain vector it replaced, so every iteration site is
  // unchanged.
  size_t size() const noexcept { return edges_.size(); }
  bool empty() const noexcept { return edges_.empty(); }
  const SlotId* begin() const noexcept { return edges_.begin(); }
  const SlotId* end() const noexcept { return edges_.end(); }
  const SlotId& operator[](size_t i) const noexcept { return edges_[i]; }

  void clear() noexcept {
    edges_.clear();
    index_.reset();
  }

  /// Insert if absent. Returns true if the edge was added.
  bool insert(SlotId id) {
    if (index_) {
      if (lookup(id) != kNpos) return false;
      edges_.push_back(id);
      index_->live++;
      place(id, edges_.size() - 1);
      if (index_->needs_rehash()) rebuild_index();
      return true;
    }
    const size_t n = edges_.size();
    const SlotId* data = edges_.begin();
    for (size_t i = 0; i < n; ++i)
      if (data[i] == id) return false;
    edges_.push_back(id);
    // Promote once the scan stops paying for itself. uint32_t positions cap the
    // index at 4G edges on one node; beyond that keep scanning (unreachable in
    // practice, and correct either way).
    if (edges_.size() >= kPromote && edges_.size() < kPosMax) rebuild_index();
    return true;
  }

  /// Remove if present. Returns true if an edge was removed.
  bool remove(SlotId id) {
    if (!index_) {
      for (size_t i = 0; i < edges_.size(); ++i) {
        if (edges_[i] == id) {
          edges_[i] = edges_[edges_.size() - 1];
          edges_.pop_back();
          return true;
        }
      }
      return false;
    }

    const size_t slot = probe(id);
    if (slot == kNpos) return false;
#ifdef LAZILY_NAIVE_EDGE_REMOVE
    // Audit-only: force the position lookup back to the linear scan this index
    // exists to remove, changing nothing else. Every other line below — the
    // tombstone, the swap, the moved-id fixup, demote and rehash — runs
    // identically, so a measured delta is the scan and only the scan. Never
    // define this in a shipping build; see the #lzspecedgeindex audit.
    size_t pos = kNpos;
    for (size_t i = 0; i < edges_.size(); ++i)
      if (edges_[i] == id) {
        pos = i;
        break;
      }
    if (pos == kNpos) return false;
#else
    const size_t pos = size_t(index_->slots[slot]) - 1;
#endif

    // Tombstone the departing id BEFORE the swap. Afterwards edges_[pos] holds
    // the moved id, so this slot would compare equal to it and the moved id's
    // position could be written to the wrong slot.
    index_->slots[slot] = kTomb;
    index_->live--;
    index_->tomb++;

    const size_t last = edges_.size() - 1;
    if (pos != last) {
      const SlotId moved = edges_[last];
      edges_[pos] = moved;
      const size_t moved_slot = probe(moved);
      // The tombstoned slot is skipped by probe(), so this finds the moved id's
      // own slot and nothing else.
      if (moved_slot != kNpos) index_->slots[moved_slot] = static_cast<uint32_t>(pos + 1);
    }
    edges_.pop_back();

    if (edges_.size() <= kDemote)
      index_.reset(); // hysteresis: well below kPromote, so a list oscillating
                      // by one at the promote boundary never rebuilds.
    else if (index_->needs_rehash())
      rebuild_index();
    return true;
  }

private:
  struct Index {
    std::vector<uint32_t> slots; // 0 = empty, kTomb = deleted, else pos + 1
    size_t live = 0;
    size_t tomb = 0;
    bool needs_rehash() const {
      return (live + tomb) * 2 >= slots.size() || tomb * 4 >= slots.size();
    }
  };

  static constexpr size_t kNpos = size_t(-1);
  static constexpr uint32_t kTomb = 0xFFFFFFFFu;
  static constexpr size_t kPosMax = 0xFFFFFFFEu;

  // Multiply-shift finalizer. SlotIds are dense and contiguous, so the low bits
  // alone would collide catastrophically under a power-of-two mask; this is
  // also markedly cheaper than a general-purpose string-capable hash.
  static uint64_t mix(uint64_t x) noexcept {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 29;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 32;
    return x;
  }

  /// Slot holding `id`, or kNpos. Stops at the first empty slot; skips
  /// tombstones, which is what keeps deletion from truncating probe chains.
  size_t probe(SlotId id) const {
    const size_t mask = index_->slots.size() - 1;
    size_t i = size_t(mix(id.value)) & mask;
    for (;;) {
      const uint32_t v = index_->slots[i];
      if (v == 0) return kNpos;
      if (v != kTomb && edges_[size_t(v) - 1] == id) return i;
      i = (i + 1) & mask;
    }
  }

  size_t lookup(SlotId id) const {
    const size_t slot = probe(id);
    return slot == kNpos ? kNpos : size_t(index_->slots[slot]) - 1;
  }

  /// Write `pos` for an id already known to be absent.
  void place(SlotId id, size_t pos) {
    const size_t mask = index_->slots.size() - 1;
    size_t i = size_t(mix(id.value)) & mask;
    while (index_->slots[i] != 0 && index_->slots[i] != kTomb)
      i = (i + 1) & mask;
    if (index_->slots[i] == kTomb) index_->tomb--;
    index_->slots[i] = static_cast<uint32_t>(pos + 1);
  }

  void rebuild_index() {
    size_t cap = 16;
    while (cap < edges_.size() * 4)
      cap <<= 1; // load factor <= 0.5 after growth
    index_ = std::unique_ptr<Index>(new Index());
    index_->slots.assign(cap, 0);
    index_->live = edges_.size();
    index_->tomb = 0;
    for (size_t i = 0; i < edges_.size(); ++i)
      place(edges_[i], i);
  }

  EdgeVec edges_;
  // 8 bytes per edge list when unused; the index itself is one uint32 per hash
  // slot at load factor <= 0.5, i.e. ~8 bytes per edge — not a node-per-entry
  // hash map, which would dominate per-subscriber memory at wide fan-out.
  std::unique_ptr<Index> index_;
};

inline bool edge_insert(EdgeSet& edges, SlotId id) { return edges.insert(id); }

inline bool edge_remove(EdgeSet& edges, SlotId id) { return edges.remove(id); }

/// Scheduler queue for pending effects: FIFO at the head, swap-remove in the
/// middle. Scans while shallow, position-indexed when deep — the same shape as
/// EdgeSet, for the same reason (#lzspecedgeindex).
///
/// Removal used to be a bare linear scan. That is O(depth) per dispose, and the
/// shape that hits it is disposing effects from inside a flush — an effect
/// tearing down its siblings while the rest of a wide cascade is still queued.
/// There the depth IS the fan-out width, so a width-W teardown cost W^2/2
/// comparisons: measured 134,225,920 iterations at W=16384 against W^2/2 =
/// 134,217,728.
///
/// The effect_scheduled_ bitset alone does not fix it. It answers "is this
/// queued" in O(1), which skips the scan for an effect that is not queued — but
/// in the biting shape every disposed effect IS queued, so the guard says yes
/// and the scan still runs. Measured: guard alone left iterations unchanged at
/// 134,225,920. The position index is what removes the quadratic; the guard is
/// kept as well because it is free and does fix the not-queued case.
///
/// Positions are absolute (base_ + offset) because pop_front shifts every
/// index; base_ counts pops so stored positions survive them.
class PendingQueue {
public:
  bool empty() const noexcept { return q_.empty(); }
  size_t size() const noexcept { return q_.size(); }

  void push_back(SlotId id) {
    q_.push_back(id);
    // No promote check here: the index is built lazily by the first erase that
    // needs it, so a queue that is only ever pushed and popped — which is what
    // a plain publish does — never allocates or hashes at all.
    if (index_) (*index_)[id.value] = base_ + q_.size() - 1;
  }

  SlotId pop_front() {
    const SlotId id = q_.front();
    q_.pop_front();
    ++base_;
    if (index_) {
      index_->erase(id.value);
      if (q_.size() <= kDemote) index_.reset();
    }
    return id;
  }

  /// Remove `id` if present. Swap-with-back, matching the previous linear
  /// implementation exactly — removal has never preserved FIFO order here.
  void erase(SlotId id) {
    if (!index_) {
      // Shallow: scanning beats building an index for a queue this size.
      if (q_.size() < kPromote) {
        for (size_t i = 0; i < q_.size(); ++i) {
          if (q_[i] == id) {
            q_[i] = q_.back();
            q_.pop_back();
            return;
          }
        }
        return;
      }
      build_index(); // pay O(depth) once, then every erase in this teardown
                     // is O(1) — that is what turns W^2/2 into W.
    }
    auto it = index_->find(id.value);
    if (it == index_->end()) return;
    const uint64_t abs = it->second;
    const uint64_t last_abs = base_ + q_.size() - 1;
    if (abs != last_abs) {
      const SlotId moved = q_.back();
      q_[size_t(abs - base_)] = moved;
      (*index_)[moved.value] = abs;
    }
    index_->erase(it);
    q_.pop_back();
    if (q_.size() <= kDemote) index_.reset();
  }

private:
  // Deep enough that the index earns its allocation; a queue this shallow is
  // scanned faster than it is hashed. Hysteresis, as in EdgeSet, so a queue
  // oscillating at the boundary does not rebuild on every publish.
  //
  // Eager promotion on push_back was measured and rejected: it regressed wide
  // notify 28-38 -> 45-57 ns/sub (~1.5x), because a wide cascade pushes every
  // effect through a hash insert and pops it through a hash erase to fix a
  // teardown-only defect that notify never triggers.
  static constexpr size_t kPromote = 64;
  static constexpr size_t kDemote = 16;

  void build_index() {
    index_ = std::unique_ptr<std::unordered_map<uint64_t, uint64_t>>(
        new std::unordered_map<uint64_t, uint64_t>());
    index_->reserve(q_.size() * 2);
    for (size_t i = 0; i < q_.size(); ++i)
      (*index_)[q_[i].value] = base_ + i;
  }

  std::deque<SlotId> q_;
  uint64_t base_ = 0; // absolute index of q_.front()
  // Allocated only while the queue is deep, so a shallow queue — the common
  // case — pays one pointer and no hashing.
  std::unique_ptr<std::unordered_map<uint64_t, uint64_t>> index_;
};

// ── Handle types (Traits-independent occupant identities) ──
//
// `#lzcellkernel`: the former engine handle structs `SlotHandle<T>` and
// `CellHandle<T>` are DELETED and everything is collapsed onto the two public
// handles `Computed<T>` and `Source<T, M>` (cell.hpp), matching lazily-rs.
// `Effect` stays — it is a sink, outside the value hierarchy.

struct Effect {
  SlotId id;
  uint64_t generation = 0;
  Effect() = default;
  explicit Effect(SlotId id_) : id(id_) {}
  Effect(SlotId id_, uint64_t generation_) : id(id_), generation(generation_) {}
  void dispose(Context& ctx) const;
  // Liveness is `ctx.is_effect_active(eff)` — the former `Effect::is_active`
  // member (and the whole `SignalHandle` type) are retired (`#lzcellkernel`).
};

// ═══════════════════════════════════════════════════════════════════════════
// ContextImpl — the reactive graph engine.
//
// Templated on Traits to select Rc (non-atomic, default) or Arc (atomic)
// reference counting for type-erased values. Context = ContextImpl<RcTraits>.
// ThreadSafeContext wraps Context with a recursive_mutex; the mutex makes
// non-atomic counting safe.
// ═══════════════════════════════════════════════════════════════════════════

template <typename Traits> class ContextImpl {
public:
  using AnyValue = typename Traits::AnyValue;
  using Compute = ComputeImpl<Traits>;
  // The stored compute/effect closures receive the fortified `Compute` view
  // (value-threaded tracking) as their SOLE tracking surface, NOT the ambient
  // `ContextImpl&` (#lzcellkernel). A closure authored as `(Compute&)` or a
  // generic `(auto&)` binds the value-threaded view directly; a closure that
  // takes a raw `Context&` no longer tracks and is rejected by a `static_assert`
  // at construction (`slot_with_equals` / `effect`). The ambient tracking stack
  // is deleted — `ContextImpl` is now purely the untracked read surface.
  using ComputeFn = SmallFn<AnyValue(Compute&)>;
  // Non-atomic ref counting for the compute/effect closures (≈ Rust Rc).
  // Safe: Context is single-threaded; ThreadSafeContext guards it with a mutex.
  // Each slot/effect creation previously paid an atomic control-block via
  // std::shared_ptr; RcPtr<RcBox<...>> drops that to a plain integer inc/dec.
  using ComputeFnPtr = RcPtr<RcBox<ComputeFn>>;
  using EqualsFn = bool (*)(const void*, const void*);
  using EffectFn = SmallFn<CleanupFn(Compute&)>;
  using EffectFnPtr = RcPtr<RcBox<EffectFn>>;

private:
  struct SlotNode {
    AnyValue value;
#ifndef NDEBUG
    std::type_index type_id;
#endif
    ComputeFnPtr compute;
    EqualsFn equals = nullptr;
    EdgeSet dependencies;
    EdgeSet dependents;
    bool dirty;
    bool force_recompute;
    bool in_progress;
    // "Am I eager?" (#lzcellkernel §9.3.3). Lands in the existing padded bool
    // region — the node does not grow. The pulling effect's id lives in the
    // `eager_by_` side table, not on the node, so a lazy computed costs nothing.
    bool eager;

    SlotNode()
        :
#ifndef NDEBUG
          type_id(std::type_index(typeid(void))),
#endif
          dirty(false), force_recompute(false), in_progress(false), eager(false) {
    }
  };

  struct CellNode {
    AnyValue value;
#ifndef NDEBUG
    std::type_index type_id;
#endif
    EdgeSet dependents;

    CellNode()
#ifndef NDEBUG
        : type_id(std::type_index(typeid(void)))
#endif
    {
    }
  };

  struct EffectNode {
    EffectFnPtr run;
    EdgeSet dependencies;
    CleanupFn cleanup;
    bool force_run;

    EffectNode() : force_run(false) {}
  };

  // Pragmatic SoA-flavoured node-storage compaction (#lzcppsoa):
  //
  // The full per-kind SoA split (separate slot/cell/effect vectors with the
  // kind encoded in the SlotId) touches every call site in the engine and is
  // a larger surgery than is safe to land in one cycle. The high-value,
  // low-risk subset is to drop the `std::optional<Node>` wrapper in favour of
  // an in-variant Empty alternative. That removes ~8 bytes per node
  // (`sizeof(optional<variant>) == 104` vs `sizeof(variant) == 96` on the
  // libstdc++ layout used here) — ~8% RSS reduction at scale, and the code
  // stops paying the optional's engaged-flag check / `.value()`
  // indirection on every node access. The Empty state is the variant's
  // default-constructed index, so `nodes_.resize(N)` produces Empty entries
  // for free (same shape as the previous optional default of nullopt).
  struct EmptyNode {};

  using Node = std::variant<EmptyNode, SlotNode, CellNode, EffectNode>;
  using ScheduledEffect = std::pair<SlotId, bool>;
  using EffectList = SmallVec<ScheduledEffect, 4>;

public:
  ContextImpl() = default;
  ContextImpl(const ContextImpl&) = delete;
  ContextImpl& operator=(const ContextImpl&) = delete;

  // The fortified compute view reaches `register_dependency` and
  // `node_generation` to thread tracking by value (#lzcellkernel).
  template <typename> friend class ComputeImpl;

  // -- Derived (Computed) constructors (`#lzcellkernel`) --
  //
  // Both return the one derived handle, `Computed<T>`. `slot(f)` is the
  // UNGUARDED pass-through — every recompute propagates; `computed(f)` (in the
  // cell-kernel constructor surface below) is the guarded form. `slot` is kept
  // as lazily-rs's bound-free primitive and is deliberately NOT forced guarded.
  // (`memo` is DELETED — `computed` IS the guarded form.)
  template <typename T, typename F> Computed<T> slot(F&& compute) {
    return slot_with_equals<T>(std::forward<F>(compute), nullptr);
  }

  // -- Private engine reads/writes, keyed on SlotId --
  //
  // The public handle-typed `get`/`set`/`get_rc` (and the deprecated
  // `get_cell`/`set_cell`) all funnel through these.
  template <typename T> T read_cell(SlotId id) {
    auto* cell = get_cell_node(id);
    if (!cell) throw DisposedError();
    assert(cell->type_id == std::type_index(typeid(T)));
    return *Traits::template cast<T>(cell->value);
  }

  template <typename T> std::shared_ptr<T> read_cell_rc(SlotId id) {
    auto* cell = get_cell_node(id);
    if (!cell) throw DisposedError();
    assert(cell->type_id == std::type_index(typeid(T)));
    return std::make_shared<T>(*Traits::template cast<T>(cell->value));
  }

  template <typename T> std::shared_ptr<T> read_slot_rc(SlotId id) {
    refresh_slot(id);
    auto* slot = get_slot_node(id);
    if (!slot) throw DisposedError();
    assert(slot->value && "get_rc on unset slot");
    assert(slot->type_id == std::type_index(typeid(T)));
    return std::make_shared<T>(*Traits::template cast<T>(slot->value));
  }

  template <typename T> void write_cell(SlotId id, T new_value) {
    bool changed;
    {
      auto* cell = get_cell_node(id);
      assert(cell && "set on non-cell");
      assert(cell->type_id == std::type_index(typeid(T)));
      changed = (*Traits::template cast<T>(cell->value) != new_value);
    }
    if (!changed) return;
    {
      auto* cell = get_cell_node_mut(id);
      cell->value = Traits::template make<T>(std::move(new_value));
    }
    if (is_batching()) {
      batched_cells_.insert(id);
    } else {
      // Store-without-cascade: dirty-mark the dependent cone, then flush
      // effects ONLY when the cone actually contains an active Effect.
      // Effects are also pending after another one threw. They may wait for a
      // computed that is dirty already, and then the walk does not find them.
      if (invalidate_cell_dependents_now(id) || !pending_effects_.empty()) flush_effects();
    }
  }

  // -- Unified cell read/write (canonical, `#lzcellkernel` §3) --
  //
  // `get` reads *any* cell handle — a `Source` returns its stored value, a
  // `Computed` refreshes then returns — and `set` writes the one kind that has
  // a write, a `Source`. Dispatch is a compile-time overload; because only a
  // `Source` overload of `set` exists, `ctx.set(computed, v)` is a plain
  // "no matching overload" compile error (write protection without a base
  // class, matching lazily-rs's `Write` trait bound).
  template <typename T, typename M> T get(const Source<T, M>& handle) {
    return read_cell<T>(handle.id());
  }
  template <typename T> T get(const Computed<T>& handle) { return get_slot<T>(handle.id()); }
  template <typename T, typename M> std::shared_ptr<T> get_rc(const Source<T, M>& handle) {
    return read_cell_rc<T>(handle.id());
  }
  template <typename T> std::shared_ptr<T> get_rc(const Computed<T>& handle) {
    return read_slot_rc<T>(handle.id());
  }
  template <typename T, typename M> void set(const Source<T, M>& handle, T value) {
    write_cell<T>(handle.id(), std::move(value));
  }

  // -- Deprecated cell read/write aliases (superseded by `get`/`set`) --
  template <typename T, typename M>
  [[deprecated("use Context::get — the unified cell read (#lzcellkernel)")]]
  T get_cell(const Source<T, M>& handle) {
    return read_cell<T>(handle.id());
  }
  // `get_cell_rc` has no deprecation (no `get_rc` churn intended); retyped onto
  // the `Source` handle for the collapse.
  template <typename T, typename M> std::shared_ptr<T> get_cell_rc(const Source<T, M>& handle) {
    return read_cell_rc<T>(handle.id());
  }
  template <typename T, typename M>
  [[deprecated("use Context::set — the unified cell write (#lzcellkernel)")]]
  void set_cell(const Source<T, M>& handle, T new_value) {
    write_cell<T>(handle.id(), std::move(new_value));
  }

  // ── Read-only cache peeks (no mutation) ──
  //
  // Safe to call under a shared lock: they neither mutate node state nor copy
  // the ref-counted AnyValue handle. Used by ThreadSafeContext's shared read
  // fast path.
  template <typename T> std::optional<T> try_get_cached(const Computed<T>& handle) const {
    auto idx = node_index(handle.id());
    if (!idx || *idx >= nodes_.size()) return std::nullopt;
    auto& n = nodes_[*idx];
    if (std::holds_alternative<EmptyNode>(n)) return std::nullopt;
    const SlotNode* slot = std::get_if<SlotNode>(&n);
    if (!slot || !slot->value || slot->dirty || slot->force_recompute) return std::nullopt;
    return *Traits::template cast<T>(slot->value);
  }

  template <typename T, typename M> std::optional<T> peek_cell(const Source<T, M>& handle) const {
    auto idx = node_index(handle.id());
    if (!idx || *idx >= nodes_.size()) return std::nullopt;
    auto& n = nodes_[*idx];
    if (std::holds_alternative<EmptyNode>(n)) return std::nullopt;
    const CellNode* cell = std::get_if<CellNode>(&n);
    if (!cell || !cell->value) return std::nullopt;
    return *Traits::template cast<T>(cell->value);
  }

  // -- Batch API --
  //
  // The effects run when the outermost batch ends, and what one of them throws
  // leaves `batch`. When `run` throws, its writes still count and its own
  // exception is the one that leaves.
  template <typename F> auto batch(F&& run) {
    batch_depth_++;
    struct Guard {
      ContextImpl* ctx;
      bool finished = false;
      void finish() {
        finished = true;
        ctx->finish_batch();
      }
      ~Guard() {
        if (finished) return;
        try {
          finish();
        } catch (...) { // `run` threw already
        }
      }
    } guard{this};
    if constexpr (std::is_void_v<decltype(run(*this))>) {
      run(*this);
      guard.finish();
    } else {
      auto result = run(*this);
      guard.finish();
      return result;
    }
  }

  bool is_batching() { return batch_depth_ > 0; }

  // -- Effect API --
  template <typename F> Effect effect(F&& run) {
    static_assert(std::is_invocable_v<F&, Compute&>,
                  "#lzcellkernel: an effect closure must run through the "
                  "value-threaded Compute view — take (Compute&) or (auto&), "
                  "not (Context&). The ambient tracking bridge is deleted.");
    auto run_fn = EffectFn([f = std::forward<F>(run)](Compute& cv) -> CleanupFn {
      return f(cv); // fortified: effect tracks through its compute view
    });
    const Effect handle = add_effect(std::move(run_fn));
    flush_effects();
    return handle;
  }

  template <typename F> Effect effect_void(F&& run) {
    static_assert(std::is_invocable_v<F&, Compute&>,
                  "#lzcellkernel: an effect closure must run through the "
                  "value-threaded Compute view — take (Compute&) or (auto&), "
                  "not (Context&). The ambient tracking bridge is deleted.");
    auto run_fn = EffectFn([f = std::forward<F>(run)](Compute& cv) -> CleanupFn {
      f(cv);
      return CleanupFn{};
    });
    const Effect handle = add_effect(std::move(run_fn));
    flush_effects();
    return handle;
  }

  void dispose_effect(const Effect& handle) {
    EdgeSet old_deps;
    CleanupFn cleanup;
    {
      auto idx = node_index(handle.id);
      if (!idx || *idx >= nodes_.size() || std::holds_alternative<EmptyNode>(nodes_[*idx])) return;
      if (node_generation(handle.id) != handle.generation) return;
      auto& node = nodes_[*idx];
      // Read the kind from the arena BEFORE touching anything. A stale handle
      // whose id has since been recycled onto a node of another kind must be a
      // no-op, not a silent teardown of an unrelated node.
      auto* eff = std::get_if<EffectNode>(&node);
      if (!eff) return;
      remove_pending_effect(handle.id);
      old_deps = std::move(eff->dependencies);
      cleanup = std::move(eff->cleanup);
      bump_generation(handle.id);
      nodes_[*idx] = EmptyNode{};
      free_ids_.push_back(handle.id.value);
    }
    for (auto dep_id : old_deps)
      remove_dependent_edge(dep_id, handle.id);
    if (cleanup) cleanup();
  }

  bool is_effect_active(const Effect& handle) {
    if (node_generation(handle.id) != handle.generation) return false;
    auto* node = get_node(handle.id);
    return node && std::holds_alternative<EffectNode>(*node);
  }

  // ── Node disposal (#lzspecedgeindex) ──────────────────────────────────────
  //
  // Without these a Slot or Cell is permanent. Handles are copyable occupant
  // identities, not owners, so dropping every handle to a node reclaims
  // nothing: the node and its edge on each dependency live as long as the
  // context. Under
  // subscribe/unsubscribe churn that is unbounded growth in both memory and
  // propagation cost — a source's dependent list keeps lengthening even though
  // the live subscriber count is constant, and every publish walks the whole
  // list.

  /// Tear down a derived slot: detach both edge directions, dirty the surviving
  /// dependent cone, clear the node, and recycle its id.
  ///
  /// A no-op if `handle` names no node, has a stale generation, or names one of
  /// another kind — a stale handle whose id has been recycled must not destroy
  /// the new occupant.
  /// Disposing twice is therefore a no-op too, which keeps teardown paths
  /// idempotent.
  ///
  /// Callers must ensure nothing still reads the slot in a live compute:
  /// reading a disposed node throws `DisposedError`, and so does a surviving
  /// reader's next recompute if it still names one.
  template <typename T> void dispose_slot(const Computed<T>& handle) {
    if (node_generation(handle.id()) != handle.generation()) return;
    dispose_slot_id(handle.id());
  }

  /// Tear down a source cell: detach its dependents, dirty the surviving cone,
  /// clear the node, and recycle its id.
  ///
  /// Cells are pure sources with no dependencies, so only downstream edges need
  /// detaching. Same contract as `dispose_slot` in every other respect.
  template <typename T, typename M> void dispose_cell(const Source<T, M>& handle) {
    if (node_generation(handle.id()) != handle.generation()) return;
    dispose_cell_id(handle.id());
  }

  /// Tear down the current occupant of `id`, dispatching on the kind recorded
  /// in the arena. This raw-id helper deliberately snapshots the current
  /// generation; handle-based disposal must use the typed overloads above so a
  /// stale occupant identity remains fenced.
  ///
  /// A no-op for an id that names nothing.
  void dispose_id(SlotId id) {
    auto* node = get_node(id);
    if (!node) return;
    if (std::holds_alternative<SlotNode>(*node)) {
      dispose_slot_id(id);
    } else if (std::holds_alternative<CellNode>(*node)) {
      dispose_cell_id(id);
    } else if (std::holds_alternative<EffectNode>(*node)) {
      dispose_effect(Effect(id, node_generation(id)));
    }
  }

  // ── Degree introspection (#lzspecedgeindex) ───────────────────────────────
  //
  // Counts, never collections. The edge sets themselves stay private, so a
  // caller can assert on graph *shape* — which is what the disposal contract is
  // written against — without any path to the arena or to a set it could
  // mutate. Nothing about how an edge set is stored (linear scan, promoted hash
  // index, arena layout) is pinned by exposing a size.
  //
  // The overload set is the C++ spelling of lazily-rs's sealed `GraphNode`
  // trait: exactly the three handle types are accepted and there is no
  // `SlotId` overload, so the introspection surface cannot be widened by a
  // caller-side implementation the way an open interface could.

  /// How many nodes currently depend on this one — the size of its reverse edge
  /// set.
  ///
  /// This is the observable the churn contract is written against: a
  /// subscribe/unsubscribe cycle that disposes what it creates must leave this
  /// at its starting value no matter how many cycles run. A binding that leaks
  /// shows total-ever-created here instead of live-subscriber count.
  ///
  /// Returns 0 for a disposed or unknown node.
  template <typename T> size_t dependent_count(const Computed<T>& handle) const {
    return dependent_count_id(handle.id());
  }
  template <typename T, typename M> size_t dependent_count(const Source<T, M>& handle) const {
    return dependent_count_id(handle.id());
  }
  /// Always 0: effects are pure sinks, so nothing can read one.
  size_t dependent_count(const Effect& handle) const { return dependent_count_id(handle.id); }

  /// How many nodes this one currently depends on — the size of its forward
  /// edge set.
  ///
  /// Counterpart to `dependent_count`. Disposal must detach both directions,
  /// and a binding that detaches only one leaves a dangling half-edge visible
  /// here.
  ///
  /// Returns 0 for a disposed or unknown node, and for source cells, which have
  /// no dependencies by construction.
  template <typename T> size_t dependency_count(const Computed<T>& handle) const {
    return dependency_count_id(handle.id());
  }
  template <typename T, typename M> size_t dependency_count(const Source<T, M>& handle) const {
    return dependency_count_id(handle.id());
  }
  size_t dependency_count(const Effect& handle) const { return dependency_count_id(handle.id); }

  /// Open a teardown scope: nodes created through it are disposed when it ends.
  ///
  /// Defined out of line below, once `TeardownScopeImpl` is complete.
  TeardownScopeImpl<Traits> scope();

  // -- Eager-computed convenience (`#lzcellkernel`, §9.3) --
  //
  // The `Signal` *kind* is retired: `signal(f)` is now exactly a guarded
  // `computed(f)` made eager (`.eager()`), i.e. a `Computed` plus a puller
  // `Effect`, and returns the eager `Computed<T>`. Read it with `.get` /
  // `ctx.get`, de-eager it with `.lazy`, inspect it with `.is_eager`. The former
  // `SignalHandle`/`get_signal`/`dispose_signal`/`is_signal_active` are gone —
  // eagerness is graph state on the `Computed`, not a separate handle type.
  // Because the puller is an ordinary scheduled effect, N invalidations in one
  // batch coalesce into ONE recompute (the `#lzsignaleager` per-write-puller
  // defect is structurally unwritable).
  template <typename T, typename F> Computed<T> signal(F&& compute) {
    Computed<T> c = computed<T>(std::forward<F>(compute));
    c.eager(*this);
    return c;
  }

  // -- Cell kernel constructor surface (`#lzcellkernel`, §9.3) --
  //
  // `source`/`computed` are the canonical constructors returning the two public
  // handles from cell.hpp. `cell` is a deprecated alias toward `source`; `memo`
  // is DELETED — `computed` IS the guarded form.

  /// Create a `Source<T>` (a plain keep-latest input cell) holding `value`. The
  /// default-policy form of `source`; use `source_with<M>` for a folding policy.
  template <typename T> Source<T, KeepLatest> source(T value) {
    const SlotId id = make_cell_node<T>(std::move(value));
    return Source<T, KeepLatest>(id, node_generation(id));
  }

  /// Create a `Source<T, M>` whose writes fold under policy `M`
  /// (`source_with<Sum>(v)` is the former `merge_cell<Sum>(v)`). `M` cannot be
  /// defaulted on a function template, so this is a distinct name from `source`.
  template <typename M, typename T> Source<T, M> source_with(T value) {
    const SlotId id = make_cell_node<T>(std::move(value));
    return Source<T, M>(id, node_generation(id));
  }

  /// Deprecated alias for `source` (`#lzcellkernel`) — the former `cell(v)`.
  template <typename T>
  [[deprecated("use Context::source — the canonical source-cell constructor (#lzcellkernel)")]]
  Source<T, KeepLatest> cell(T value) {
    return source<T>(std::move(value));
  }

  /// Create a **guarded** `Computed<T>` computed from upstream. Guarded by
  /// default (§9.3, DECIDED 2026-07-21) — an equal recompute does not
  /// propagate — folding in the former `memo`; there is no unguarded mode.
  /// Lazy until `.eager()`.
  template <typename T, typename F> Computed<T> computed(F&& compute) {
    EqualsFn eq = [](const void* a, const void* b) {
      return *static_cast<const T*>(a) == *static_cast<const T*>(b);
    };
    return slot_with_equals<T>(std::forward<F>(compute), eq);
  }

  /// Like `computed`, but downstream propagation (the *ripple*) is gated by an
  /// explicit PURE predicate `changed(old, new)` instead of the value's natural
  /// `==`: `changed` returns `true` to **propagate** the recompute downstream,
  /// `false` to **suppress** it. So `computed(f) ≡ computed_ripple_when(f, !=)`
  /// and `slot(f) ≡ computed_ripple_when(f, [](auto&,auto&){return true;})`
  /// (always propagate). (`#lzcellkernel`)
  ///
  /// The value is **always computed** (the predicate needs `new`); the guard
  /// gates only the cascade, not the computation. `changed` MUST be pure in
  /// `(old, new)` — reading value-carried state (a version/counter/hash) stays
  /// deterministic; capturing external mutable state does not.
  ///
  /// Implemented over the guarded engine by installing the equality guard
  /// `!changed` (the engine's guard is "equal ⇒ suppress"); the predicate lives
  /// in the `ripple_by_` side table so a plain `computed`/`slot` pays nothing.
  template <typename T, typename F, typename C>
  Computed<T> computed_ripple_when(F&& compute, C&& changed) {
    Computed<T> handle = slot_with_equals<T>(std::forward<F>(compute), nullptr);
    ripple_by_[handle.id().value] = SmallFn<bool(const void*, const void*)>(
        [changed = std::forward<C>(changed)](const void* a, const void* b) -> bool {
          // engine guard: true = equal = suppress; that is `!changed`.
          return !changed(*static_cast<const T*>(a), *static_cast<const T*>(b));
        });
    return handle;
  }

  // -- Eager-computed engine (`#lzcellkernel`, §9.3.1/§9.3.3/§9.3.4) --
  //
  // Eagerness is an eager `Computed`, not a `Signal` kind: `make_eager` attaches
  // a puller `Effect` that re-materializes the computed cell on invalidation.
  // Because the puller is an ordinary scheduled effect, N invalidations in a
  // batch coalesce into ONE recompute — the `#lzsignaleager` per-write-puller
  // defect cannot be constructed. Eagerness is split like the `EdgeIndex`
  // precedent: an `eager` bit on the node (free, makes the transition idempotent
  // with no lookup) and the puller's id in the `eager_by_` side table (one entry
  // per eager computed).

  /// Ensure the computed cell named by `id` is eager. Idempotent — a second
  /// call is a no-op. Ignores ids that name no slot node.
  template <typename T> void make_eager(SlotId id) {
    {
      auto* slot = get_slot_node(id);
      if (!slot) return;       // not a computed cell (or disposed): ignore
      if (slot->eager) return; // bit alone makes the transition idempotent
    }
    // Attach the puller. `add_effect` may reallocate `nodes_`, so set the bit
    // AFTER, re-fetching the node.
    auto slot_handle = Computed<T>(id, node_generation(id));
    Effect eff = add_effect(EffectFn([slot_handle](Compute& ctx) -> CleanupFn {
      ctx.template get_rc<T>(slot_handle);
      return CleanupFn{};
    }));
    if (auto* slot = get_slot_node(id)) slot->eager = true;
    eager_by_[id.value] = eff;
    // Last, because the computed may throw. It is eager then too, and `lazy`
    // finds the puller.
    flush_effects();
  }

  /// Make the computed cell named by `id` lazy: dispose its puller, clear the
  /// bit, and remove its `eager_by_` entry. No-op if not eager.
  void make_lazy(SlotId id) {
    auto it = eager_by_.find(id.value);
    if (it == eager_by_.end()) return;
    Effect eff = it->second;
    eager_by_.erase(it);
    if (auto* slot = get_slot_node(id)) slot->eager = false;
    dispose_effect(eff);
  }

  /// Whether the computed cell named by `id` currently has an active puller.
  bool is_eager(SlotId id) {
    auto* slot = get_slot_node(id);
    return slot && slot->eager;
  }

  // -- Clearing --
  template <typename T> bool is_set(const Computed<T>& handle) {
    auto* slot = get_slot_node(handle.id());
    return slot && slot->value && !slot->dirty && !slot->force_recompute;
  }

  void clear_slot(SlotId id) {
    if (is_batching()) {
      batched_slots_.insert(id);
      return;
    }
    clear_slot_now(id);
  }

  void flush_effects_after_invalidation() {
    if (!is_batching()) flush_effects();
  }

  void clear_cell_dependents(SlotId id) {
    if (is_batching()) {
      batched_cell_clears_.insert(id);
      return;
    }
    clear_cell_dependents_now(id);
    flush_effects();
  }

  SlotId alloc_id() {
    if (!free_ids_.empty()) {
      auto id = SlotId(free_ids_.back());
      free_ids_.pop_back();
      return id;
    }
    return SlotId(next_id_++);
  }

  /// Pre-allocate node capacity. Call before bulk-inserting cells/slots
  /// to avoid repeated vector reallocations.
  void reserve(size_t capacity) { nodes_.reserve(capacity); }

private:
  // Per #lzcppsoa: a flat vector of `Node` (variant with an Empty alternative
  // standing in for the old `std::optional<Node>` nullopt). Empty entries are
  // produced by `resize` (the variant's default-constructed index is Empty)
  // and re-entered via `alloc_id` from `free_ids_`.
  std::vector<Node> nodes_;
  uint64_t next_id_ = 0;
  std::vector<uint64_t> free_ids_;
  // Eager-computed side table (`#lzcellkernel` §9.3.3): an eager computed cell's
  // slot id -> its puller effect's occupant identity. One entry per EAGER
  // computed, zero per lazy one. Owner-keyed, so it MUST be cleared on disposal
  // / `make_lazy` (done in `dispose_slot_id`/`make_lazy`) or a recycled id would
  // alias the disposed computed cell's puller.
  std::unordered_map<uint64_t, Effect> eager_by_;
  // Ripple-guard side table (`#lzcellkernel`): a `computed_ripple_when` cell's
  // slot id -> its stored equality guard (`!changed(old, new)`; true = suppress).
  // One entry per ripple-guarded computed, zero for plain `computed`/`slot` (which
  // use the inline fn-ptr `equals` / no guard). Owner-keyed, so it MUST be cleared
  // on disposal (done in `dispose_slot_id`) or a recycled id would alias the guard.
  // The recompute hot path gates on `!empty()`, so a graph with no ripple cell
  // pays nothing beyond one branch (the `eager_by_`/`EdgeIndex` precedent).
  std::unordered_map<uint64_t, SmallFn<bool(const void*, const void*)>> ripple_by_;
  PendingQueue pending_effects_;
  // Mark bitset over the node id space (mirrors BatchSet below): a set bit
  // means the effect node is already queued in pending_effects_. Cheaper than
  // unordered_set (no per-insert bucket alloc, cache-friendly). The bit is
  // cleared on pop/dispose; ids recycle via free_ids_ but always enter clean.
  std::vector<bool> effect_scheduled_;
  bool flushing_effects_ = false;
  int batch_depth_ = 0;
  // Alloc-free batch bookkeeping (optimization E): a mark bitset over the node
  // id space + an insertion-ordered list. Capacity persists across batches, so
  // there is no per-batch or per-insert allocation (vs unordered_set's bucket
  // allocs). Marks are cleared only for touched ids during flush.
  struct BatchSet {
    std::vector<bool> mark;
    std::vector<SlotId> order;
    void insert(SlotId id) {
      if (id.value >= mark.size()) mark.resize(id.value + 1, false);
      if (!mark[id.value]) {
        mark[id.value] = true;
        order.push_back(id);
      }
    }
  };
  BatchSet batched_cells_;
  BatchSet batched_cell_clears_;
  BatchSet batched_slots_;
  // Per-node generation stamp (see `node_generation`/`bump_generation`). Grows
  // lazily; stamped into handles on construction, checked before handle-based
  // disposal, and captured by a `Compute` for tracked reads.
  std::vector<uint64_t> generations_;

  static std::optional<size_t> node_index(SlotId id) {
    if (id.value > static_cast<uint64_t>(SIZE_MAX)) return std::nullopt;
    return static_cast<size_t>(id.value);
  }

  Node* get_node(SlotId id) {
    auto idx = node_index(id);
    if (!idx || *idx >= nodes_.size()) return nullptr;
    auto& n = nodes_[*idx];
    if (std::holds_alternative<EmptyNode>(n)) return nullptr;
    return &n;
  }

  SlotNode* get_slot_node(SlotId id) {
    auto* node = get_node(id);
    if (!node) return nullptr;
    return std::get_if<SlotNode>(node);
  }

  SlotNode* get_slot_node_mut(SlotId id) { return get_slot_node(id); }

  CellNode* get_cell_node(SlotId id) {
    auto* node = get_node(id);
    if (!node) return nullptr;
    return std::get_if<CellNode>(node);
  }

  CellNode* get_cell_node_mut(SlotId id) { return get_cell_node(id); }

  const Node* get_node_const(SlotId id) const {
    auto idx = node_index(id);
    if (!idx || *idx >= nodes_.size()) return nullptr;
    const auto& n = nodes_[*idx];
    if (std::holds_alternative<EmptyNode>(n)) return nullptr;
    return &n;
  }

  size_t dependent_count_id(SlotId id) const {
    const auto* node = get_node_const(id);
    if (!node) return 0;
    if (const auto* s = std::get_if<SlotNode>(node)) return s->dependents.size();
    if (const auto* c = std::get_if<CellNode>(node)) return c->dependents.size();
    return 0; // effects are pure sinks
  }

  size_t dependency_count_id(SlotId id) const {
    const auto* node = get_node_const(id);
    if (!node) return 0;
    if (const auto* s = std::get_if<SlotNode>(node)) return s->dependencies.size();
    if (const auto* e = std::get_if<EffectNode>(node)) return e->dependencies.size();
    return 0; // cells are pure sources
  }

  void dispose_slot_id(SlotId id) {
    EdgeSet deps;
    EdgeSet dependents;
    std::optional<Effect> puller;
    {
      auto idx = node_index(id);
      if (!idx || *idx >= nodes_.size()) return;
      // Kind check first — a stale handle whose id was recycled onto a cell or
      // an effect must not tear that node down.
      auto* slot = std::get_if<SlotNode>(&nodes_[*idx]);
      if (!slot) return;
      deps = std::move(slot->dependencies);
      dependents = std::move(slot->dependents);
      // Disposing an eager computed cell tears down its puller first, so no
      // poisoned effect is stranded, and clears the owner-keyed `eager_by_`
      // entry so a recycled id never aliases its puller (`#lzcellkernel` §9.3.4).
      if (slot->eager) {
        auto it = eager_by_.find(id.value);
        if (it != eager_by_.end()) {
          puller = it->second;
          eager_by_.erase(it);
        }
        slot->eager = false;
      }
      // Clear any ripple guard so a recycled id never inherits it.
      if (!ripple_by_.empty()) ripple_by_.erase(id.value);
    }
    if (puller) dispose_effect(*puller);
    // Detach both directions before the node goes away.
    for (auto dep_id : deps)
      remove_dependent_edge(dep_id, id);
    for (auto dpt_id : dependents)
      remove_dependency_edge(dpt_id, id);
    // Then dirty what survives. The roots are the saved copy, so the walk is
    // unaffected by the detach above; everything below the roots is untouched.
    invalidate_disposed_dependents(dependents);
    // Clear the node last: it owns the compute closure, and anything that
    // closure captured is destroyed here.
    auto idx = node_index(id);
    bump_generation(id); // a Compute stamped at the old generation stops tracking
    nodes_[*idx] = EmptyNode{};
    free_ids_.push_back(id.value);
  }

  void dispose_cell_id(SlotId id) {
    EdgeSet dependents;
    {
      auto idx = node_index(id);
      if (!idx || *idx >= nodes_.size()) return;
      auto* cell = std::get_if<CellNode>(&nodes_[*idx]);
      if (!cell) return;
      dependents = std::move(cell->dependents);
    }
    // Cells are pure sources: only the downstream half exists to detach.
    for (auto dpt_id : dependents)
      remove_dependency_edge(dpt_id, id);
    invalidate_disposed_dependents(dependents);
    auto idx = node_index(id);
    bump_generation(id); // a Compute stamped at the old generation stops tracking
    nodes_[*idx] = EmptyNode{};
    free_ids_.push_back(id.value);
  }

  /// Insert an effect and schedule its first run, without running it.
  Effect add_effect(EffectFn run) {
    const SlotId id = alloc_id();
    EffectNode node;
    node.run = EffectFnPtr(new RcBox<EffectFn>(std::move(run)), typename EffectFnPtr::adopt_t{});
    node.force_run = true;
    insert_node(id, Node(std::move(node)));
    schedule_effect(id, false);
    return Effect(id, node_generation(id));
  }

  void insert_node(SlotId id, Node node) {
    auto idx = node_index(id);
    assert(idx && "SlotId overflow");
    if (nodes_.size() <= *idx) nodes_.resize(*idx + 1);
    nodes_[*idx] = std::move(node);
  }

  // ── Node generation stamps (#lzcellkernel fortification) ──
  //
  // Every public handle captures its occupant generation. Disposal checks that
  // generation before consulting kind or mutating graph, scheduling, or cleanup
  // state. A `Compute` also captures the recomputing node's generation and
  // refuses to register an edge once it changes: the node was disposed (and its
  // id perhaps recycled) mid-recompute, so an edge against it would
  // misattribute to an unrelated node. `generations_` is grown lazily and
  // bumped on every dispose; a never-disposed node stays at generation 0.
  uint64_t node_generation(SlotId id) const {
    auto idx = node_index(id);
    if (!idx || *idx >= generations_.size()) return 0;
    return generations_[*idx];
  }
  void bump_generation(SlotId id) {
    auto idx = node_index(id);
    if (!idx) return;
    if (*idx >= generations_.size()) generations_.resize(*idx + 1, 0);
    ++generations_[*idx];
  }

  void register_dependency(SlotId dependency_id, SlotId dependent_id) {
    if (dependency_id == dependent_id) return;
    auto* dep_node = get_node(dependency_id);
    if (dep_node) {
      if (auto* s = std::get_if<SlotNode>(dep_node))
        edge_insert(s->dependents, dependent_id);
      else if (auto* c = std::get_if<CellNode>(dep_node))
        edge_insert(c->dependents, dependent_id);
    }
    auto* dpt_node = get_node(dependent_id);
    if (dpt_node) {
      if (auto* s = std::get_if<SlotNode>(dpt_node))
        edge_insert(s->dependencies, dependency_id);
      else if (auto* e = std::get_if<EffectNode>(dpt_node))
        edge_insert(e->dependencies, dependency_id);
    }
  }

  void remove_dependent_edge(SlotId dependency_id, SlotId dependent_id) {
    auto* dep_node = get_node(dependency_id);
    if (dep_node) {
      if (auto* s = std::get_if<SlotNode>(dep_node))
        edge_remove(s->dependents, dependent_id);
      else if (auto* c = std::get_if<CellNode>(dep_node))
        edge_remove(c->dependents, dependent_id);
    }
  }

  // The mirror of remove_dependent_edge: drop `dependency_id` from the *forward*
  // edge set of `dependent_id`.
  //
  // Disposal must detach both directions. Detaching only the upstream half
  // leaves the surviving reader holding a forward edge to a cleared arena slot,
  // which its next recompute walks — reading a node that is gone or, once the id
  // is recycled, an unrelated one.
  void remove_dependency_edge(SlotId dependent_id, SlotId dependency_id) {
    auto* dpt_node = get_node(dependent_id);
    if (dpt_node) {
      if (auto* s = std::get_if<SlotNode>(dpt_node))
        edge_remove(s->dependencies, dependency_id);
      else if (auto* e = std::get_if<EffectNode>(dpt_node))
        edge_remove(e->dependencies, dependency_id);
    }
  }

  // Dirty the cone that survives a disposal — WITHOUT scheduling any effect the
  // walk reaches (#lzspecedgeindex).
  //
  // Two halves, and both are load-bearing:
  //
  // 1. The cone MUST be dirtied. Detaching edges alone leaves a live reader
  //    permanently frozen on a cache computed from a node that no longer
  //    exists, because the edge that would have carried the invalidation is the
  //    one disposal just removed. That defect shipped in lazily-rs (5db90d2)
  //    and lazily-js (4d20670) before the corpus caught it. This reuses the
  //    ordinary publish cascade rather than a second walk, so the two can never
  //    disagree about what the cone is.
  //
  // 2. The effects it reaches MUST NOT be scheduled. Disposal is not a publish.
  //    Running an effect mid-teardown re-enters a compute that reads the node
  //    being disposed, and in C++ the arena entry may already be Empty or the
  //    disposed node's value may be mid-destruction — so the outcome is
  //    destruction-order-dependent, not merely surprising. mark_frontier_locked
  //    *collects* effects and leaves scheduling to its caller; this caller
  //    deliberately drops the list. The effects stay dirty and will run on the
  //    next real publish that reaches them, which is the point.
  void invalidate_disposed_dependents(const EdgeSet& dependents) {
    if (dependents.empty()) return;
    EffectList unscheduled = mark_frontier_locked(dependents);
    (void)unscheduled; // deliberately dropped — see (2) above.
  }

  template <typename T, typename F> Computed<T> slot_with_equals(F&& compute, EqualsFn eq) {
    auto id = alloc_id();
    SlotNode node;
#ifndef NDEBUG
    node.type_id = std::type_index(typeid(T));
#endif
    // The closure reads through the value-threaded Compute view, so every edge
    // attributes to `cv.node()`. This is the sole tracking surface — a closure
    // that takes a raw `Context&` no longer tracks and is rejected here.
    static_assert(std::is_invocable_v<F&, Compute&>,
                  "#lzcellkernel: a compute closure must read through the "
                  "value-threaded Compute view — take (Compute&) or (auto&), "
                  "not (Context&). The ambient tracking bridge is deleted.");
    auto compute_fn = ComputeFn([f = std::forward<F>(compute)](Compute& cv) -> AnyValue {
      return Traits::template make<T>(f(cv));
    });
    node.compute =
        ComputeFnPtr(new RcBox<ComputeFn>(std::move(compute_fn)), typename ComputeFnPtr::adopt_t{});
    node.equals = eq;
    insert_node(id, Node(std::move(node)));
    return Computed<T>(id, node_generation(id));
  }

  /// Create a source-cell node holding `value`; returns its id. Backs `source`
  /// / `source_with` (and the deprecated `cell`). (`#lzcellkernel`)
  template <typename T> SlotId make_cell_node(T value) {
    auto id = alloc_id();
    CellNode node;
    node.value = Traits::template make<T>(std::move(value));
#ifndef NDEBUG
    node.type_id = std::type_index(typeid(T));
#endif
    insert_node(id, Node(std::move(node)));
    return id;
  }

  template <typename T> T get_slot(SlotId id) {
    refresh_slot(id);
    auto* slot = get_slot_node(id);
    if (!slot) throw DisposedError();
    assert(slot->value && "get_slot on unset slot");
    assert(slot->type_id == std::type_index(typeid(T)));
    return *Traits::template cast<T>(slot->value);
  }

  bool refresh_slot(SlotId id) {
    // Fast path: clean cache hit. When the slot holds a value and is
    // neither dirty nor force-recompute, no upstream value can have
    // changed since the last compute — invalidation always sets dirty on
    // dependents. The dependency-refresh walk, the cycle guard, and the
    // dirty-flag clear are therefore all unnecessary on this path. This is
    // the hot path for cached slot reads.
    if (is_clean(id)) return false;

    // Dependencies first, depth first. An explicit stack, because a chain of
    // computeds is as long as the data it was built from.
    RefreshWalk walk{this, {}};
    if (!walk.enter(id)) return false;
    for (;;) {
      auto& top = walk.frames.back();
      if (top.next < top.dependencies.size()) {
        const SlotId dep_id = top.dependencies[top.next++];
        if (is_slot_node(dep_id) && !is_clean(dep_id)) (void)walk.enter(dep_id);
        continue;
      }

      bool changed = false;
      const SlotId current = top.id;
      if (auto* slot = get_slot_node(current)) {
        if (!slot->value || slot->force_recompute || top.dependency_changed)
          changed = recompute_slot_now(current);
        else
          clear_slot_dirty_flags(current);
      }
      walk.leave();
      if (walk.frames.empty()) return changed;
      if (changed) walk.frames.back().dependency_changed = true;
    }
  }

  bool is_clean(SlotId id) {
    auto* slot = get_slot_node(id);
    return slot && slot->value && !slot->dirty && !slot->force_recompute;
  }

  struct RefreshFrame {
    SlotId id;
    // Read-only snapshot: the ids, not the EdgeSet, so a wide dependency list
    // does not rebuild a hash index nobody queries (#lzspecedgeindex).
    EdgeVec dependencies;
    size_t next = 0; // index of the next dependency
    bool dependency_changed = false;
  };

  // The slots whose refresh is in progress. Leaves them all when a compute
  // function throws.
  struct RefreshWalk {
    ContextImpl* ctx;
    SmallVec<RefreshFrame, 2> frames;

    ~RefreshWalk() {
      while (!frames.empty())
        leave();
    }
    bool enter(SlotId id) {
      auto* slot = ctx->get_slot_node(id);
      if (!slot) return false;
      assert(!slot->in_progress && "lazily: circular dependency detected");
      if (slot->in_progress) return false;
      slot->in_progress = true;
      RefreshFrame frame;
      frame.id = id;
      for (SlotId dep : slot->dependencies)
        frame.dependencies.push_back(dep);
      frames.push_back(std::move(frame));
      return true;
    }
    void leave() {
      if (auto* slot = ctx->get_slot_node(frames.back().id)) slot->in_progress = false;
      frames.pop_back();
    }
  };

  bool is_slot_node(SlotId id) {
    auto* node = get_node(id);
    return node && std::holds_alternative<SlotNode>(*node);
  }

  // Let the next write through `id` and what it depends on.
  //
  // A write stops at a slot that is dirty, because the readers of that slot were
  // told before and have not read it since. That is not so for a reader that an
  // exception stopped: it is not waiting for a run any more. So the slots it did
  // not get to are no longer dirty, but still have to be computed.
  void rearm_after_error(SlotId id) {
    SmallVec<SlotId, 16> stack;
    stack.push_back(id);
    while (!stack.empty()) {
      auto* slot = get_slot_node(stack.back());
      stack.pop_back();
      if (!slot || !slot->dirty) continue;
      slot->dirty = false;
      slot->force_recompute = true;
      for (SlotId dep : slot->dependencies)
        stack.push_back(dep);
    }
  }

  void clear_slot_dirty_flags(SlotId id) {
    if (auto* slot = get_slot_node(id)) {
      slot->dirty = false;
      slot->force_recompute = false;
    }
  }

  bool recompute_slot_now(SlotId id) {
    ComputeFnPtr compute;
    EdgeSet old_deps;
    {
      auto* slot = get_slot_node(id);
      if (!slot) return false;
      old_deps = std::move(slot->dependencies);
      compute = slot->compute;
    }
    for (auto dep_id : old_deps)
      remove_dependent_edge(dep_id, id);

    AnyValue result;
    {
      // Value-threaded tracking: reads through the Compute view register an edge
      // against `id`; reads through the owning context register none.
      Compute cv(*this, id, node_generation(id));
      result = (*compute).value(cv);
    }

    bool changed;
    {
      auto* slot = get_slot_node(id);
      if (!slot) return false;
      bool had_value = static_cast<bool>(slot->value);
      bool unchanged = false;
      if (slot->value) {
        // A `computed_ripple_when` cell's guard lives in `ripple_by_`; a plain
        // `computed` uses the inline fn-ptr `equals`; `slot` has neither. Gated
        // on `!empty()` so a graph with no ripple cell never hashes here.
        if (!ripple_by_.empty()) {
          auto it = ripple_by_.find(id.value);
          if (it != ripple_by_.end())
            unchanged = it->second(slot->value.raw(), result.raw());
          else if (slot->equals != nullptr)
            unchanged = slot->equals(slot->value.raw(), result.raw());
        } else if (slot->equals != nullptr) {
          unchanged = slot->equals(slot->value.raw(), result.raw());
        }
      }
      slot->dirty = false;
      slot->force_recompute = false;
      if (unchanged) {
        changed = false;
      } else {
        slot->value = std::move(result);
        changed = had_value;
      }
    }

    if (changed) notify_slot_value_changed(id);
    return changed;
  }

  void notify_slot_value_changed(SlotId id) { invalidate_dependents_now(id); }

  // Iterative DFS dirty-marking. Roots get force=true; transitive descendants
  // get force=false (matching the former recursive semantics). Returns
  // (effect_id, force) pairs for the caller to schedule after the walk.
  // Stack-based DFS iterates each node's dependents directly without copying
  // the EdgeSet, and mutates dirty/force flags in place (#lzbatchborrow).
  EffectList mark_frontier_locked(const EdgeSet& roots) {
    EffectList effects;
    SmallVec<SlotId, 16> stack;
    SmallVec<bool, 16> force_stack;
    for (SlotId root : roots) {
      stack.push_back(root);
      force_stack.push_back(true);
    }
    while (!stack.empty()) {
      SlotId id = stack.back();
      bool force = force_stack.back();
      stack.pop_back();
      force_stack.pop_back();
      auto* node = get_node(id);
      if (!node) continue;
      auto* slot = std::get_if<SlotNode>(node);
      if (slot) {
        bool should_propagate = !slot->dirty || (force && !slot->force_recompute);
        slot->dirty = true;
        if (force) slot->force_recompute = true;
        if (should_propagate) {
          for (SlotId dep_id : slot->dependents) {
            stack.push_back(dep_id);
            force_stack.push_back(false);
          }
        }
      } else if (std::holds_alternative<EffectNode>(*node)) {
        effects.push_back({id, force});
      }
    }
    return effects;
  }

  // Iterative DFS value-clearing. Clears slot values and dirty flags,
  // collecting effects to schedule. Iterates dependents directly without
  // copying the EdgeSet (#lzbatchborrow).
  EffectList clear_frontier_locked(const EdgeSet& roots) {
    EffectList effects;
    SmallVec<SlotId, 16> stack;
    for (SlotId root : roots) {
      stack.push_back(root);
    }
    while (!stack.empty()) {
      SlotId id = stack.back();
      stack.pop_back();
      auto* node = get_node(id);
      if (!node) continue;
      auto* slot = std::get_if<SlotNode>(node);
      if (slot) {
        if (!slot->value && !slot->dirty) continue;
        slot->value.reset();
        slot->dirty = false;
        slot->force_recompute = false;
        for (SlotId dep_id : slot->dependents) {
          stack.push_back(dep_id);
        }
      } else if (std::holds_alternative<EffectNode>(*node)) {
        effects.push_back({id, true});
      }
    }
    return effects;
  }

  // Iterative batched invalidation: marks all reachable slots dirty via a
  // single stack-based DFS, then schedules collected effects. Returns true
  // iff at least one Effect was scheduled (the store-without-cascade fast
  // path: a cell with no Effect-bearing dependent cone stores its latest
  // value and dirty-marks lazy Slot dependents, but pays no effect flush).
  bool invalidate_dependents_now(SlotId id) {
    auto* node = get_node(id);
    if (!node) return false;
    const EdgeSet* roots;
    if (auto* c = std::get_if<CellNode>(node))
      roots = &c->dependents;
    else if (auto* s = std::get_if<SlotNode>(node))
      roots = &s->dependents;
    else
      return false;
    if (roots->empty()) return false;
    EffectList effects = mark_frontier_locked(*roots);
    bool scheduled = !effects.empty();
    for (auto& entry : effects)
      schedule_effect(entry.first, entry.second);
    return scheduled;
  }

  bool invalidate_cell_dependents_now(SlotId id) { return invalidate_dependents_now(id); }

  void clear_cell_dependents_now(SlotId id) {
    auto* cell = get_cell_node(id);
    if (!cell) return;
    EffectList effects = clear_frontier_locked(cell->dependents);
    for (auto& entry : effects)
      schedule_effect(entry.first, entry.second);
  }

  void clear_slot_now(SlotId id) {
    EdgeSet roots;
    roots.insert(id);
    EffectList effects = clear_frontier_locked(roots);
    for (auto& entry : effects)
      schedule_effect(entry.first, entry.second);
  }

  void schedule_effect(SlotId id, bool force) {
    auto* node = get_node(id);
    if (!node) return;
    auto* eff = std::get_if<EffectNode>(node);
    if (!eff) return;
    if (force) eff->force_run = true;
    if (id.value >= effect_scheduled_.size()) effect_scheduled_.resize(id.value + 1, false);
    if (!effect_scheduled_[id.value]) {
      effect_scheduled_[id.value] = true;
      pending_effects_.push_back(id);
    }
  }

  void unschedule_effect(SlotId id) {
    if (id.value < effect_scheduled_.size()) effect_scheduled_[id.value] = false;
  }

  void remove_pending_effect(SlotId id) {
    // The second linear scan on the wide-fan-out notify path, and only visible
    // once the edge index removed the first (#lzspecedgeindex). flush_effects
    // pops the front and unschedules it, then run_effect calls this — which
    // scanned the whole remaining queue to find an id that is provably not in
    // it. With W pending effects that is O(W) per effect, O(W^2) per publish.
    // effect_scheduled_ already answers "is it queued" in O(1); ask it first.
    if (id.value >= effect_scheduled_.size() || !effect_scheduled_[id.value]) return;
    pending_effects_.erase(id);
    unschedule_effect(id);
  }

  // What an effect throws leaves the flush. The effects behind it stay pending
  // for the next one.
  void flush_effects() {
    if (flushing_effects_) return;
    flushing_effects_ = true;
    struct Guard {
      bool& flushing;
      ~Guard() { flushing = false; }
    } guard{flushing_effects_};
    while (!pending_effects_.empty()) {
      const SlotId id = pending_effects_.pop_front();
      unschedule_effect(id);
      run_effect(id);
    }
  }

  void run_effect(SlotId id) {
    const Effect self(id, node_generation(id));
    bool should_run;
    try {
      should_run = effect_should_run(id);
    } catch (...) {
      if (auto* effect = failed_effect(self)) {
        remove_pending_effect(id);
        for (SlotId dep : effect->dependencies)
          rearm_after_error(dep);
      }
      throw;
    }
    if (!should_run) return;
    remove_pending_effect(id);

    EffectFnPtr run;
    EdgeSet old_deps;
    CleanupFn cleanup;
    {
      auto* node = get_node(id);
      if (!node) return;
      auto* effect = std::get_if<EffectNode>(node);
      if (!effect) return;
      old_deps = std::move(effect->dependencies);
      cleanup = std::move(effect->cleanup);
      effect->force_run = false;
      run = effect->run;
    }

    for (auto dep_id : old_deps)
      remove_dependent_edge(dep_id, id);
    if (cleanup) {
      try {
        cleanup();
      } catch (...) {
        // The effect reads nothing now, so no write would reach it. It keeps its
        // place in the queue instead.
        if (failed_effect(self)) schedule_effect(id, true);
        throw;
      }
    }

    CleanupFn next_cleanup;
    try {
      Compute cv(*this, id, self.generation);
      next_cleanup = (*run).value(cv);
    } catch (...) {
      (void)failed_effect(self);
      throw;
    }

    auto* node = get_node(id);
    if (node) {
      auto* effect = std::get_if<EffectNode>(node);
      if (effect) {
        effect->cleanup = std::move(next_cleanup);
      } else if (next_cleanup) {
        next_cleanup();
      }
    } else if (next_cleanup) {
      next_cleanup();
    }
  }

  // An effect that did not finish its run: the next write that reaches it runs
  // it, even when that write changes no value. Null when it is disposed.
  EffectNode* failed_effect(const Effect& handle) {
    if (!is_effect_active(handle)) return nullptr;
    auto* effect = std::get_if<EffectNode>(get_node(handle.id));
    effect->force_run = true;
    return effect;
  }

  bool effect_should_run(SlotId id) {
    auto* node = get_node(id);
    if (!node) return false;
    auto* effect = std::get_if<EffectNode>(node);
    if (!effect) return false;
    if (effect->force_run) return true;
    for (auto dep_id : effect->dependencies) {
      if (is_slot_node(dep_id) && refresh_slot(dep_id)) return true;
    }
    return false;
  }

  void finish_batch() {
    assert(batch_depth_ > 0);
    batch_depth_--;
    if (batch_depth_ == 0) flush_batched_invalidations();
  }

  void flush_batched_invalidations() {
    for (SlotId id : batched_cells_.order) {
      batched_cells_.mark[id.value] = false;
      invalidate_cell_dependents_now(id);
    }
    batched_cells_.order.clear();
    for (SlotId id : batched_cell_clears_.order) {
      batched_cell_clears_.mark[id.value] = false;
      clear_cell_dependents_now(id);
    }
    batched_cell_clears_.order.clear();
    for (SlotId id : batched_slots_.order) {
      batched_slots_.mark[id.value] = false;
      clear_slot_now(id);
    }
    batched_slots_.order.clear();
    flush_effects();
  }
};

// ═══════════════════════════════════════════════════════════════════════════
// Compute — the fortified per-recompute compute view (#lzcellkernel)
//
// The C++ analog of lazily-rs's `Compute`: dependency tracking is threaded as a
// VALUE (the recomputing node id), not ambient. A `Compute` is constructed by
// the engine for one recompute, carries `{context, node, generation}`, and is
// the SOLE tracking-read surface handed to a value-threaded compute/effect
// closure. A read through it (`get`/`get_rc`) registers a dependency edge
// against `node_`; a read through `untracked()` (the owning `Context`) registers
// none. It implements the same `ComputeOps` operation subset as `Context`
// (`is_compute_ops` is specialized for it above), so the handle methods
// (`Source::get(cx)` …) accept a `Compute` or a `Context` interchangeably.
//
// ## Fortification (misattribution prevented by construction, not convention)
//
// - **Sole tracking surface** — the only way to register an edge from inside a
//   value-threaded closure is a read on the `Compute`; the untracked escape is
//   the explicit `untracked()`.
// - **Non-escapable** — copy, move, AND heap allocation are all deleted, and the
//   engine only ever creates one as a named local in the recompute frame. It
//   therefore cannot be copied out, moved out, `new`-ed onto the heap, or
//   otherwise stored to be replayed against the wrong node after the recompute
//   ends. This is the C++ spelling of lazily-rs binding it by lifetime + `!Send`.
//   `tests/compute_fortification.cpp` locks the non-copyability with a
//   `static_assert`, and `compile_fail_compute_escape.cpp` is a WILL_FAIL build.
// - **Generation-stamped** — a read after the recomputing node was disposed (and
//   perhaps its id recycled) mid-recompute registers no edge, so it can never
//   misattribute to the node that inherited the id.
// ═══════════════════════════════════════════════════════════════════════════

template <typename Traits> class ComputeImpl {
public:
  using ContextType = ContextImpl<Traits>;

  // Constructed by the engine (`recompute_slot_now` / `run_effect`) only.
  ComputeImpl(ContextType& ctx, SlotId node, uint64_t generation)
      : ctx_(&ctx), node_(node), gen_(generation) {}

  // Non-escapable by construction — see the fortification note above.
  ComputeImpl(const ComputeImpl&) = delete;
  ComputeImpl& operator=(const ComputeImpl&) = delete;
  ComputeImpl(ComputeImpl&&) = delete;
  ComputeImpl& operator=(ComputeImpl&&) = delete;
  static void* operator new(std::size_t) = delete;
  static void* operator new[](std::size_t) = delete;
  static void operator delete(void*) = delete;
  static void operator delete[](void*) = delete;

  /// The explicit untracked escape: the owning context, whose reads register no
  /// dependency edge (the spec's "reading through the owning context registers
  /// no edge").
  ContextType& untracked() const noexcept { return *ctx_; }

  /// The node this view attributes reads to.
  SlotId node() const noexcept { return node_; }

  // ── Tracked reads (register an edge against `node_`) ──
  template <typename T, typename M> T get(const Source<T, M>& h) const {
    track(h.id());
    return ctx_->get(h);
  }
  template <typename T> T get(const Computed<T>& h) const {
    track_refreshed(h.id());
    return ctx_->get(h);
  }
  template <typename T, typename M> std::shared_ptr<T> get_rc(const Source<T, M>& h) const {
    track(h.id());
    return ctx_->get_rc(h);
  }
  template <typename T> std::shared_ptr<T> get_rc(const Computed<T>& h) const {
    track_refreshed(h.id());
    return ctx_->get_rc(h);
  }
  template <typename T, typename M> std::optional<T> peek_cell(const Source<T, M>& h) const {
    return ctx_->peek_cell(h);
  }

  // ── Untracked compute-time ops (writes/constructors never track) ──
  template <typename T, typename M> void set(const Source<T, M>& h, T v) const {
    ctx_->set(h, std::move(v));
  }
  template <typename T> Source<T, KeepLatest> source(T v) const {
    return ctx_->template source<T>(std::move(v));
  }
  template <typename M, typename T> Source<T, M> source_with(T v) const {
    return ctx_->template source_with<M>(std::move(v));
  }
  template <typename T, typename F> Computed<T> computed(F&& f) const {
    return ctx_->template computed<T>(std::forward<F>(f));
  }
  template <typename T, typename F, typename C>
  Computed<T> computed_ripple_when(F&& f, C&& changed) const {
    return ctx_->template computed_ripple_when<T>(std::forward<F>(f), std::forward<C>(changed));
  }
  template <typename T, typename F> Computed<T> slot(F&& f) const {
    return ctx_->template slot<T>(std::forward<F>(f));
  }
  template <typename T, typename F> Computed<T> signal(F&& f) const {
    return ctx_->template signal<T>(std::forward<F>(f));
  }
  template <typename F> Effect effect(F&& f) const { return ctx_->effect(std::forward<F>(f)); }
  template <typename F> Effect effect_void(F&& f) const {
    return ctx_->effect_void(std::forward<F>(f));
  }
  template <typename F> auto batch(F&& f) const { return ctx_->batch(std::forward<F>(f)); }
  template <typename T> void dispose_slot(const Computed<T>& h) const { ctx_->dispose_slot(h); }
  template <typename T, typename M> void dispose_cell(const Source<T, M>& h) const {
    ctx_->dispose_cell(h);
  }
  void dispose_id(SlotId id) const { ctx_->dispose_id(id); }
  void dispose_effect(const Effect& h) const { ctx_->dispose_effect(h); }

private:
  template <typename, typename> friend class SemTree;

  /// Register an edge from `dep` to a node other than the recomputing one, for a
  /// SemTree that computes its nodes in a loop.
  void track_for(SlotId node, SlotId dep) const { ctx_->register_dependency(dep, node); }

  /// Register a dependency edge `dep -> node_`, unless the recomputing node was
  /// disposed mid-recompute (its generation moved), in which case an edge would
  /// misattribute to whatever inherited the id.
  void track(SlotId dep) const {
    if (ctx_->node_generation(node_) != gen_) return;
    ctx_->register_dependency(dep, node_);
  }

  /// Refresh the computed `dep`, then track it. The other way round, the refresh
  /// would report its change to `node_` too, which is about to read the new
  /// value, and an effect would run a second time for the same write.
  void track_refreshed(SlotId dep) const {
    if (!ctx_->is_clean(dep)) {
      try {
        (void)ctx_->refresh_slot(dep);
      } catch (...) {
        ctx_->rearm_after_error(dep);
        track(dep); // a reader of a computed that threw stays subscribed
        throw;
      }
    }
    track(dep);
  }

  ContextType* ctx_;
  SlotId node_;
  uint64_t gen_;
};

// ═══════════════════════════════════════════════════════════════════════════
// TeardownScope — RAII grouping for disposal (#lzspecedgeindex)
//
// ## Why RAII
//
// The spec models a scope as "a set and a moment": it names some nodes and
// disposes exactly those, at one point in time. Of the eight bindings, C++ is
// the one whose native lifetime story matches lazily-rs's `Drop` exactly —
// destruction is deterministic and happens at a syntactically visible point —
// so a scope guard whose destructor tears down is not merely a convenient
// spelling here, it is the same construct. Python needed `with`, Go needed an
// explicit `defer`-able `Close`; C++ needs neither, and an explicit `end()` is
// offered only because the corpus's `end_scope` op names a moment earlier than
// the enclosing block's close.
//
// ## Move-only, deliberately
//
// Copying is deleted. A copyable teardown scope would hold two owned-identity
// lists naming the same nodes and would attempt every disposal twice. Identity
// checks make the second attempt inert, but duplicating ownership remains a
// misleading and unnecessary lifetime model.
// Moving is allowed and is what makes `Context::scope()` returnable by value:
// the moved-from scope is left owning nothing, so its destructor is a no-op and
// exactly one teardown happens.
//
// ## Scoping bounds teardown, not visibility
//
// A scope's nodes read parent-owned and sibling-scope-owned nodes freely, and
// nodes outside a scope may read into it. Ending a scope carries the same
// hazard as disposing its members one at a time — an outside reader that still
// names a scoped node throws on its next recompute — and that is contract, not
// an accident: a binding that kept such nodes alive would be safer and still
// non-conforming, because callers would write code against behaviour only some
// bindings have.
// ═══════════════════════════════════════════════════════════════════════════

template <typename Traits> class TeardownScopeImpl {
public:
  using ContextType = ContextImpl<Traits>;

  explicit TeardownScopeImpl(ContextType& ctx) : ctx_(&ctx) {}

  ~TeardownScopeImpl() { end(); }

  // Copying would double-dispose — see the header comment above.
  TeardownScopeImpl(const TeardownScopeImpl&) = delete;
  TeardownScopeImpl& operator=(const TeardownScopeImpl&) = delete;

  TeardownScopeImpl(TeardownScopeImpl&& other) noexcept
      : ctx_(other.ctx_), owned_(std::move(other.owned_)) {
    other.owned_.clear();
  }

  TeardownScopeImpl& operator=(TeardownScopeImpl&& other) noexcept {
    if (this != &other) {
      // The scope being overwritten reaches its end of life here.
      end();
      ctx_ = other.ctx_;
      owned_ = std::move(other.owned_);
      other.owned_.clear();
    }
    return *this;
  }

  // ── Node creation. Identical to the context's, plus ownership. ──

  /// Create a **guarded** `Computed<T>` (`#lzcellkernel`) owned by this scope.
  template <typename T, typename F> Computed<T> computed(F&& compute) {
    auto handle = ctx_->template computed<T>(std::forward<F>(compute));
    owned_.push_back({handle.id(), handle.generation(), OwnedKind::Computed});
    return handle;
  }

  /// Unguarded pass-through derived cell owned by this scope (`#lzcellkernel`).
  template <typename T, typename F> Computed<T> slot(F&& compute) {
    auto handle = ctx_->template slot<T>(std::forward<F>(compute));
    owned_.push_back({handle.id(), handle.generation(), OwnedKind::Computed});
    return handle;
  }

  /// Create a `Source<T>` owned by this scope (the canonical source cell).
  template <typename T> Source<T, KeepLatest> source(T value) {
    auto handle = ctx_->template source<T>(std::move(value));
    owned_.push_back({handle.id(), handle.generation(), OwnedKind::Source});
    return handle;
  }

  template <typename F> Effect effect(F&& run) {
    auto handle = ctx_->effect(std::forward<F>(run));
    owned_.push_back({handle.id, handle.generation, OwnedKind::Effect});
    return handle;
  }

  template <typename F> Effect effect_void(F&& run) {
    auto handle = ctx_->effect_void(std::forward<F>(run));
    owned_.push_back({handle.id, handle.generation, OwnedKind::Effect});
    return handle;
  }

  /// The context this scope belongs to.
  ContextType& context() const { return *ctx_; }

  /// How many nodes this scope currently owns.
  size_t size() const noexcept { return owned_.size(); }
  bool empty() const noexcept { return owned_.empty(); }

  /// Cancel this scope's teardown. The nodes are untouched — they keep their
  /// values, their edges, and their ability to propagate, and they stay
  /// individually disposable. The only thing that changes is whether this scope
  /// fires at end of life, which is the sense the name carries: disarming the
  /// guard, not releasing the nodes. Ending a disarmed scope disposes nothing,
  /// and its former members revert to plain context ownership — the state every
  /// unscoped node is already in.
  void disarm() noexcept { owned_.clear(); }

  /// Tear down this scope's nodes now. Idempotent: ending twice, or ending a
  /// disarmed or moved-from scope, disposes nothing. The destructor calls this,
  /// so an explicit call is only needed to end a scope before its block does.
  ///
  /// A cleanup that throws does not stop the teardown. Its exception leaves
  /// `end()` when all nodes are gone; of several, the first. The destructor and
  /// the move assignment are `noexcept`, so there it terminates the program:
  /// call `end()` when a cleanup can throw.
  void end() {
    if (owned_.empty()) return;
    std::vector<Owned> owned;
    owned.swap(owned_);
    // Reverse creation order: dependents before what they read, so the scope
    // never transiently dangles inside itself while tearing down. This ordering
    // is observable only through effect cleanup order — a derived slot runs no
    // cleanup callback — which is exactly what the corpus pins as
    // `cleanup_order`, and it is why disposing forward would still leave every
    // edge and readability assertion in the corpus green.
    std::exception_ptr first;
    for (auto it = owned.rbegin(); it != owned.rend(); ++it) {
      try {
        switch (it->kind) {
        case OwnedKind::Source:
          ctx_->dispose_cell(Source<unsigned char>(it->id, it->generation));
          break;
        case OwnedKind::Computed:
          ctx_->dispose_slot(Computed<unsigned char>(it->id, it->generation));
          break;
        case OwnedKind::Effect:
          ctx_->dispose_effect(Effect(it->id, it->generation));
          break;
        }
      } catch (...) {
        if (!first) first = std::current_exception();
      }
    }
    if (first) std::rethrow_exception(first);
  }

private:
  enum class OwnedKind : uint8_t { Source, Computed, Effect };
  struct Owned {
    SlotId id;
    uint64_t generation;
    OwnedKind kind;
  };

  ContextType* ctx_;
  // Retain the complete occupant identity. A member disposed individually and
  // replaced before scope teardown is skipped even if its slot and kind match
  // the successor; an effect successor's cleanup cannot run through stale scope
  // membership.
  std::vector<Owned> owned_;
};

template <typename Traits> inline TeardownScopeImpl<Traits> ContextImpl<Traits>::scope() {
  return TeardownScopeImpl<Traits>(*this);
}

// ═══════════════════════════════════════════════════════════════════════════
// Handle method implementations — use Context (= ContextImpl<RcTraits>)
// ═══════════════════════════════════════════════════════════════════════════

inline void Effect::dispose(Context& ctx) const { ctx.dispose_effect(*this); }

} // namespace lazily

#endif // LAZILY_CONTEXT_HPP
