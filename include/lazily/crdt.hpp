#ifndef LAZILY_CRDT_HPP
#define LAZILY_CRDT_HPP

#include <lazily/hlc.hpp>
#include <lazily/types.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lazily {

// -- OpId (unique element identifier for TextCrdt) --

struct OpId {
  int64_t counter = 0;
  PeerId peer = 0;

  bool operator==(const OpId& o) const { return counter == o.counter && peer == o.peer; }
  int compare(const OpId& o) const {
    if (counter != o.counter) return counter < o.counter ? -1 : 1;
    if (peer != o.peer) return peer < o.peer ? -1 : 1;
    return 0;
  }
  bool operator<(const OpId& o) const { return compare(o) < 0; }
  bool operator>(const OpId& o) const { return compare(o) > 0; }
};

} // namespace lazily

namespace std {
template <> struct hash<lazily::OpId> {
  size_t operator()(const lazily::OpId& id) const noexcept {
    return hash<int64_t>{}(id.counter) ^ (hash<int64_t>{}(id.peer) << 1);
  }
};
} // namespace std

namespace lazily {

// -- TextCrdt (Fugue/RGA character CRDT + delta sync) --

struct TextOp {
  OpId id;
  std::string ch;
  std::optional<OpId> origin;
  std::optional<OpId> deleted;
};

struct TextElem {
  std::string ch;
  std::optional<OpId> origin;
  std::optional<OpId> deleted;
};

inline const OpId kTextRootKey = {0, 0};

/// The size in bytes of the UTF-8 character at `at`. A byte that starts no
/// complete character counts as one, so that no input is lost.
inline size_t utf8_char_size(const std::string& s, size_t at) {
  const auto lead = static_cast<unsigned char>(s[at]);
  const size_t size = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
  if (at + size > s.size()) return 1;
  for (size_t i = 1; i < size; ++i) {
    if ((static_cast<unsigned char>(s[at + i]) & 0xC0) != 0x80) return 1;
  }
  return size;
}

class TextCrdt {
public:
  using Value = std::string;
  using VersionVector = std::unordered_map<PeerId, int64_t>;
  using Delta = std::vector<TextOp>;

  explicit TextCrdt(PeerId peer) : peer_(peer), counter_(0) {}

  static TextCrdt from_str(PeerId peer, const std::string& s) {
    TextCrdt crdt(peer);
    crdt.insert_str(0, s);
    return crdt;
  }

  PeerId peer() const { return peer_; }
  OpId clock() const { return {counter_, peer_}; }

  void insert(size_t index, const std::string& ch) {
    if (ch.empty()) return;
    ensure_visible();
    auto origin = find_origin(index);
    OpId id = next_id();
    TextElem elem{ch, origin, std::nullopt};
    elems_[id] = elem;
    by_origin_[origin.value_or(kTextRootKey)].push_back(id);
    // Maintain the visible cache: the new element (highest local OpId) sorts
    // first among its siblings, so it becomes the `index`-th visible element.
    size_t pos = std::min(index, visible_order_.size());
    visible_order_.insert(visible_order_.begin() + pos, id);
  }

  // One element per code point, like every other binding: element ids are part
  // of the replicated state. `index` counts elements.
  void insert_str(size_t index, const std::string& s) {
    for (size_t at = 0; at < s.size(); ++index) {
      const size_t size = utf8_char_size(s, at);
      insert(index, s.substr(at, size));
      at += size;
    }
  }

  void del(size_t index) {
    ensure_visible();
    if (index >= visible_order_.size()) return;
    OpId target = visible_order_[index];
    OpId del_id = next_id();
    auto& elem = elems_[target];
    if (!elem.deleted) {
      elem.deleted = del_id;
    } else {
      // Sticky tombstone: keep smaller delete id
      if (del_id < *elem.deleted) {
        elem.deleted = del_id;
      }
    }
    visible_order_.erase(visible_order_.begin() + index);
  }

  std::string text() const {
    std::string result;
    for (auto& id : visible_ids()) {
      result += elems_.at(id).ch;
    }
    return result;
  }

  // CrdtTree materialized-value alias.
  Value value() const { return text(); }

  size_t visible_len() const {
    ensure_visible();
    return visible_order_.size();
  }
  bool is_empty() const { return visible_len() == 0; }
  size_t tombstone_count() const {
    size_t count = 0;
    for (auto& [_, elem] : elems_) {
      if (elem.deleted) ++count;
    }
    return count;
  }

  TextCrdt fork(PeerId new_peer) const {
    TextCrdt clone(new_peer);
    clone.counter_ = counter_;
    clone.elems_ = elems_;
    clone.by_origin_ = by_origin_;
    return clone;
  }

  TextCrdt clone() const { return fork(peer_); }

  bool merge(const TextCrdt& other) {
    visible_valid_ = false; // remote ops restructure the visible order
    bool changed = false;
    for (auto& [id, elem] : other.elems_) {
      auto it = elems_.find(id);
      if (it == elems_.end()) {
        elems_[id] = elem;
        by_origin_[elem.origin.value_or(kTextRootKey)].push_back(id);
        if (!elem.deleted) changed = true;
        if (id.counter > counter_) counter_ = id.counter;
      } else {
        // Merge tombstones (sticky: keep smaller)
        if (elem.deleted && !it->second.deleted) {
          it->second.deleted = elem.deleted;
          changed = true;
        } else if (elem.deleted && it->second.deleted) {
          if (*elem.deleted < *it->second.deleted) {
            it->second.deleted = elem.deleted;
          }
        }
        if (elem.deleted && elem.deleted->counter > counter_) counter_ = elem.deleted->counter;
      }
    }
    return changed;
  }

  // CrdtTree join alias.
  bool merge_from(const TextCrdt& other) { return merge(other); }

  // -- Delta sync (#lztextsync) --

  VersionVector version_vector() const {
    VersionVector vv;
    for (auto& [id, elem] : elems_) {
      vv[id.peer] = std::max(vv[id.peer], id.counter);
      if (elem.deleted) {
        vv[elem.deleted->peer] = std::max(vv[elem.deleted->peer], elem.deleted->counter);
      }
    }
    return vv;
  }

  std::vector<TextOp> delta_since(const VersionVector& their_vv) const {
    std::vector<TextOp> ops;
    for (auto& [id, elem] : elems_) {
      int64_t their = 0;
      auto it = their_vv.find(id.peer);
      if (it != their_vv.end()) their = it->second;
      if (id.counter > their) {
        ops.push_back({id, elem.ch, elem.origin, elem.deleted});
        continue;
      }
      // Check for fresh deletion of an already-shared element
      if (elem.deleted) {
        int64_t their_del = 0;
        auto dit = their_vv.find(elem.deleted->peer);
        if (dit != their_vv.end()) their_del = dit->second;
        if (elem.deleted->counter > their_del) {
          ops.push_back({id, elem.ch, elem.origin, elem.deleted});
        }
      }
    }
    return ops;
  }

  bool apply_delta(const std::vector<TextOp>& ops) {
    visible_valid_ = false; // remote ops restructure the visible order
    bool changed = false;
    for (auto& op : ops) {
      auto it = elems_.find(op.id);
      if (it == elems_.end()) {
        elems_[op.id] = {op.ch, op.origin, op.deleted};
        by_origin_[op.origin.value_or(kTextRootKey)].push_back(op.id);
        if (!op.deleted) changed = true;
        if (op.id.counter > counter_) counter_ = op.id.counter;
      } else {
        if (op.deleted && !it->second.deleted) {
          it->second.deleted = op.deleted;
          changed = true;
        } else if (op.deleted && it->second.deleted) {
          if (*op.deleted < *it->second.deleted) {
            it->second.deleted = op.deleted;
          }
        }
        if (op.deleted && op.deleted->counter > counter_) counter_ = op.deleted->counter;
      }
    }
    return changed;
  }

  size_t gc_with(std::function<bool(OpId)> is_stable) {
    visible_valid_ = false; // removing tombstones changes the element set
    size_t collected = 0;
    // Collecting an element can free the one it was typed after, so a deleted
    // run unravels from its end. Count what still hangs off each element and
    // follow the origins, as lazily-rs does.
    std::unordered_map<OpId, size_t> dependents;
    for (auto& [_, elem] : elems_) {
      if (elem.origin) ++dependents[*elem.origin];
    }
    std::vector<OpId> collectable;
    for (auto& [id, elem] : elems_) {
      if (elem.deleted && !dependents.count(id) && is_stable(*elem.deleted)) {
        collectable.push_back(id);
      }
    }
    std::unordered_set<OpId> origins;
    while (!collectable.empty()) {
      auto it = elems_.find(collectable.back());
      collectable.pop_back();
      const auto origin = it->second.origin;
      elems_.erase(it);
      ++collected;
      origins.insert(origin.value_or(kTextRootKey));
      if (!origin || --dependents[*origin] != 0) continue;
      auto left = elems_.find(*origin);
      if (left != elems_.end() && left->second.deleted && is_stable(*left->second.deleted)) {
        collectable.push_back(*origin);
      }
    }
    for (auto& origin : origins) {
      auto bucket = by_origin_.find(origin);
      if (bucket == by_origin_.end()) continue;
      auto& ids = bucket->second;
      ids.erase(std::remove_if(ids.begin(), ids.end(),
                               [this](const OpId& id) { return !elems_.count(id); }),
                ids.end());
      if (ids.empty()) by_origin_.erase(bucket);
    }
    return collected;
  }

private:
  PeerId peer_;
  int64_t counter_;
  // Hash-indexed (OpId has std::hash). Order is not relied upon: visible order
  // is established by traverse() which sorts children explicitly, and merge /
  // apply_delta / delta_since are order-independent (idempotent per op). Using
  // unordered_map drops per-element RB-tree node allocation + O(log n) ops to
  // O(1) avg — a direct win on every insert / merge / delta-apply.
  std::unordered_map<OpId, TextElem> elems_;
  std::unordered_map<OpId, std::vector<OpId>> by_origin_;

  // Lazily-rebuilt cache of the visible (non-deleted) OpId sequence in visible
  // order. Makes local insert/del/visible_len O(1) lookup instead of a full
  // O(n) traverse per op (insertion was O(n^2) for a build). Invariant: local
  // ops use strictly-increasing OpIds, so a newly inserted element always sorts
  // first among its siblings → splicing at the insertion index matches traverse.
  // Remote ops (merge/apply_delta) and gc carry arbitrary OpIds / restructure
  // elems_, so they invalidate the cache; the next access rebuilds via traverse.
  mutable std::vector<OpId> visible_order_;
  mutable bool visible_valid_ = false;

  void rebuild_visible() const {
    visible_order_.clear();
    traverse(visible_order_);
    visible_valid_ = true;
  }
  void ensure_visible() const {
    if (!visible_valid_) rebuild_visible();
  }

  OpId next_id() { return {++counter_, peer_}; }

  std::optional<OpId> find_origin(size_t visible_index) const {
    ensure_visible();
    if (visible_index == 0) return std::nullopt;
    if (visible_index - 1 < visible_order_.size()) {
      return visible_order_[visible_index - 1];
    }
    if (!visible_order_.empty()) return visible_order_.back();
    return std::nullopt;
  }

  std::vector<OpId> visible_ids() const {
    ensure_visible();
    return visible_order_;
  }

  // Depth first with an explicit stack: a chain of left-origins is as long as
  // the text. The smallest id goes on the stack first, so that the most recent
  // sibling comes off first.
  void traverse(std::vector<OpId>& out) const {
    std::vector<OpId> stack;
    auto push_children = [&](const OpId& origin) {
      auto it = by_origin_.find(origin);
      if (it == by_origin_.end()) return;
      const auto first = static_cast<std::ptrdiff_t>(stack.size());
      stack.insert(stack.end(), it->second.begin(), it->second.end());
      std::sort(stack.begin() + first, stack.end());
    };
    push_children(kTextRootKey);
    while (!stack.empty()) {
      const OpId id = stack.back();
      stack.pop_back();
      auto it = elems_.find(id);
      if (it == elems_.end()) continue;
      if (!it->second.deleted) out.push_back(id);
      // A malformed op can carry the id that stands for the document start. Its
      // children are being walked already.
      if (!(id == kTextRootKey)) push_children(id);
    }
  }
};

// -- LWW Register --

template <typename V> class LwwRegister {
public:
  LwwRegister(V value, HlcStamp stamp) : value_(std::move(value)), stamp_(stamp) {}

  bool set(V new_value, HlcStamp new_stamp) {
    if (new_stamp > stamp_) {
      value_ = std::move(new_value);
      stamp_ = new_stamp;
      return true;
    }
    return false;
  }

  bool merge_from(const LwwRegister<V>& other) { return set(other.value_, other.stamp_); }

  const V& value() const { return value_; }
  const HlcStamp& stamp() const { return stamp_; }
  LwwRegister<V> copy() const { return *this; }

private:
  V value_;
  HlcStamp stamp_;
};

// -- MV Register (multi-value) --

/// Concurrent writes are all kept, and a write replaces the values it observed.
/// The stamps of one peer must increase from write to write, as `Hlc` ensures.
template <typename V> class MvRegister {
public:
  /// Replaces the values whose stamps are in `observed`. The others were
  /// written concurrently and stay.
  void write(V value, HlcStamp stamp, const std::unordered_set<HlcStamp>& observed) {
    drop_if([&](const HlcStamp& held) { return held == stamp || observed.count(held) > 0; });
    values_.push_back(std::move(value));
    stamps_.push_back(stamp);
    see(stamp);
  }

  /// A value that either side has replaced is dropped. Returns whether the
  /// values held here changed.
  bool merge(const MvRegister<V>& other) {
    if (this == &other) return false;
    bool changed =
        drop_if([&](const HlcStamp& held) { return other.has_seen(held) && !other.holds(held); });
    for (size_t i = 0; i < other.values_.size(); ++i) {
      // A stamp seen here is still held or was replaced. Two entries of one
      // peer can be new at once, so `seen_` is updated after the loop.
      if (has_seen(other.stamps_[i])) continue;
      values_.push_back(other.values_[i]);
      stamps_.push_back(other.stamps_[i]);
      changed = true;
    }
    for (const auto& entry : other.seen_)
      see(entry.second);
    return changed;
  }

  std::vector<V> values() const { return values_; }

  /// The stamps of the current values: what a write that replaces them all has
  /// observed.
  std::unordered_set<HlcStamp> observed_stamps() const { return {stamps_.begin(), stamps_.end()}; }

private:
  std::vector<V> values_;
  std::vector<HlcStamp> stamps_;
  // The greatest stamp per peer that this replica has held, live or replaced.
  // It tells a value that was replaced here from one that is new.
  std::unordered_map<PeerId, HlcStamp> seen_;

  bool holds(const HlcStamp& stamp) const {
    return std::find(stamps_.begin(), stamps_.end(), stamp) != stamps_.end();
  }

  bool has_seen(const HlcStamp& stamp) const {
    auto it = seen_.find(stamp.peer);
    return it != seen_.end() && it->second >= stamp;
  }

  void see(const HlcStamp& stamp) {
    if (!has_seen(stamp)) seen_[stamp.peer] = stamp;
  }

  template <typename Drop> bool drop_if(Drop drop) {
    std::vector<V> values;
    std::vector<HlcStamp> stamps;
    for (size_t i = 0; i < stamps_.size(); ++i) {
      if (drop(stamps_[i])) continue;
      values.push_back(std::move(values_[i]));
      stamps.push_back(stamps_[i]);
    }
    const bool dropped = stamps.size() < stamps_.size();
    values_ = std::move(values);
    stamps_ = std::move(stamps);
    return dropped;
  }
};

// -- PN Counter --

class PnCounter {
public:
  explicit PnCounter(PeerId peer) : peer_(peer) {}

  void increment() { positive_[peer_]++; }
  void decrement() { negative_[peer_]++; }
  void increment_by(int64_t n) { positive_[peer_] += n; }
  void decrement_by(int64_t n) { negative_[peer_] += n; }

  int64_t value() const {
    int64_t sum = 0;
    for (auto& [_, v] : positive_)
      sum += v;
    for (auto& [_, v] : negative_)
      sum -= v;
    return sum;
  }

  /// Per-peer maximum. Returns whether the value changed.
  bool merge(const PnCounter& other) {
    const int64_t before = value();
    for (auto& [k, v] : other.positive_)
      positive_[k] = std::max(positive_[k], v);
    for (auto& [k, v] : other.negative_)
      negative_[k] = std::max(negative_[k], v);
    return value() != before;
  }

  PnCounter copy() const { return *this; }

  /// A copy that counts under its own peer. Two replicas that count under one
  /// peer lose tallies when they merge.
  PnCounter fork(PeerId peer) const {
    PnCounter out = *this;
    out.peer_ = peer;
    return out;
  }

  PeerId peer() const { return peer_; }

private:
  PeerId peer_;
  std::unordered_map<PeerId, int64_t> positive_;
  std::unordered_map<PeerId, int64_t> negative_;
};

// -- SeqCrdt (move-aware sequence CRDT) --

struct Position {
  std::vector<uint8_t> frac;
  PeerId peer = 0;

  int compare(const Position& o) const {
    size_t min_len = std::min(frac.size(), o.frac.size());
    for (size_t i = 0; i < min_len; ++i) {
      if (frac[i] != o.frac[i]) return frac[i] < o.frac[i] ? -1 : 1;
    }
    if (frac.size() != o.frac.size()) return frac.size() < o.frac.size() ? -1 : 1;
    if (peer != o.peer) return peer < o.peer ? -1 : 1;
    return 0;
  }
  bool operator<(const Position& o) const { return compare(o) < 0; }
  bool operator==(const Position& o) const { return compare(o) == 0; }
};

/// A key strictly between `lo` and `hi`; null is an open end. Keys compare digit
/// by digit, a prefix first, so nothing fits between `k` and `k` followed by
/// zeros only. No key returned here ends in zero.
template <typename Digit>
std::vector<Digit> fractional_key_between(const std::vector<Digit>* lo,
                                          const std::vector<Digit>* hi) {
  const size_t cap = (lo ? lo->size() : 0) + (hi ? hi->size() : 0) + 2;
  bool open = hi == nullptr; // only `lo` still bounds the rest
  std::vector<Digit> key;
  for (size_t i = 0; i <= cap; ++i) {
    const int a = lo && i < lo->size() ? (*lo)[i] : 0;
    const int b = open ? 256 : i < hi->size() ? (*hi)[i] : 0;
    if (a + 1 < b) {
      key.push_back(static_cast<Digit>((a + b) / 2));
      return key;
    }
    key.push_back(static_cast<Digit>(a));
    if (a < b) open = true;
  }
  // `lo` is not below `hi`.
  key.push_back(128);
  return key;
}

inline std::vector<uint8_t> key_between(const std::vector<uint8_t>* lo,
                                        const std::vector<uint8_t>* hi) {
  return fractional_key_between(lo, hi);
}

template <typename Id, typename V> struct SeqEntry {
  LwwRegister<V> value;
  LwwRegister<Position> position;
  LwwRegister<bool> deleted;

  SeqEntry(V v, Position pos, HlcStamp stamp)
      : value(std::move(v), stamp), position(std::move(pos), stamp), deleted(false, stamp) {}

  HlcStamp max_stamp() const {
    HlcStamp m = value.stamp();
    if (position.stamp() > m) m = position.stamp();
    if (deleted.stamp() > m) m = deleted.stamp();
    return m;
  }
};

template <typename Id, typename V> class SeqCrdt {
public:
  explicit SeqCrdt(PeerId peer) : peer_(peer), hlc_(peer) {}

  PeerId peer() const { return peer_; }

  void insert_between(const Id& id, V value, const Id* left, const Id* right, int64_t now_micros) {
    auto stamp = hlc_.tick(now_micros);
    auto left_pos = left ? &entries_.at(*left).position.value() : nullptr;
    auto right_pos = right ? &entries_.at(*right).position.value() : nullptr;
    auto pos = Position{
        key_between(left_pos ? &left_pos->frac : nullptr, right_pos ? &right_pos->frac : nullptr),
        peer_};
    entries_.emplace(id, SeqEntry<Id, V>(std::move(value), pos, stamp));
  }

  void insert_back(const Id& id, V value, int64_t now_micros) {
    auto ord = order();
    const Id* left = ord.empty() ? nullptr : &ord.back();
    insert_between(id, std::move(value), left, nullptr, now_micros);
  }

  void insert_front(const Id& id, V value, int64_t now_micros) {
    auto ord = order();
    const Id* right = ord.empty() ? nullptr : &ord.front();
    insert_between(id, std::move(value), nullptr, right, now_micros);
  }

  bool set_value(const Id& id, V value, int64_t now_micros) {
    auto it = entries_.find(id);
    if (it == entries_.end()) return false;
    auto stamp = hlc_.tick(now_micros);
    return it->second.value.set(std::move(value), stamp);
  }

  bool move_between(const Id& id, const Id* left, const Id* right, int64_t now_micros) {
    auto it = entries_.find(id);
    if (it == entries_.end()) return false;
    auto stamp = hlc_.tick(now_micros);
    auto left_pos = left ? &entries_.at(*left).position.value() : nullptr;
    auto right_pos = right ? &entries_.at(*right).position.value() : nullptr;
    auto pos = Position{
        key_between(left_pos ? &left_pos->frac : nullptr, right_pos ? &right_pos->frac : nullptr),
        peer_};
    return it->second.position.set(std::move(pos), stamp);
  }

  bool remove(const Id& id, int64_t now_micros) {
    auto it = entries_.find(id);
    if (it == entries_.end()) return false;
    auto stamp = hlc_.tick(now_micros);
    return it->second.deleted.set(true, stamp);
  }

  // Live membership: a tombstoned entry is NOT contained (matches lazily-rs
  // `SeqCrdt::contains` and the spec — `get`/`order` already exclude tombstones,
  // so an inclusive `contains` was an inconsistency). #lzcellkernel
  bool contains(const Id& id) const {
    auto it = entries_.find(id);
    return it != entries_.end() && !it->second.deleted.value();
  }

  std::optional<V> get(const Id& id) const {
    auto it = entries_.find(id);
    if (it == entries_.end() || it->second.deleted.value()) return std::nullopt;
    return it->second.value.value();
  }

  std::vector<Id> order() const {
    std::vector<std::pair<Position, Id>> live;
    for (auto& [id, entry] : entries_) {
      if (!entry.deleted.value()) live.push_back({entry.position.value(), id});
    }
    std::sort(live.begin(), live.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<Id> result;
    for (auto& [_, id] : live)
      result.push_back(id);
    return result;
  }

  size_t len() const {
    size_t count = 0;
    for (auto& [_, e] : entries_)
      if (!e.deleted.value()) ++count;
    return count;
  }

  size_t tombstone_count() const {
    size_t count = 0;
    for (auto& [_, e] : entries_)
      if (e.deleted.value()) ++count;
    return count;
  }

  bool merge(const SeqCrdt<Id, V>& other, int64_t now_micros) {
    // Advance HLC past every remote stamp
    for (auto& [_, entry] : other.entries_) {
      hlc_.observe(entry.max_stamp(), now_micros);
    }
    bool changed = false;
    for (auto& [id, entry] : other.entries_) {
      auto it = entries_.find(id);
      if (it == entries_.end()) {
        entries_.emplace(id, entry);
        changed = true;
      } else {
        changed |= it->second.value.merge_from(entry.value);
        changed |= it->second.position.merge_from(entry.position);
        changed |= it->second.deleted.merge_from(entry.deleted);
      }
    }
    return changed;
  }

  // A fork carries the source's causal POSITION but stamps under its OWN peer.
  // `SeqCrdt<Id, V> clone(new_peer)` alone left the new replica on a FRESH Hlc
  // at (0, 0), discarding a clock position it has demonstrably observed — it is
  // holding the source's entries. Its next local op then supplies a
  // `now_micros` below the source's last wall (ordinary clock skew, the reason
  // an HLC exists), `tick` bumps the logical counter off zero, and the fork
  // mints a stamp causally BEHIND state it already holds. LWW adopts only on
  // strictly greater, so the fork's own write is silently dropped.
  //
  // Copying `hlc_` wholesale is the opposite error: it would carry the source's
  // PEER, and two replicas stamping under one peer id can mint the identical
  // (wall, logical, peer) triple — neither adopts, and they diverge
  // permanently. `Hlc::forked` is exactly this pair. Both failure modes are
  // covered by tests/test_crdt.cpp. (`#lzzigforkhlcpeer`)
  SeqCrdt<Id, V> fork(PeerId new_peer) const {
    SeqCrdt<Id, V> clone(new_peer);
    clone.hlc_ = hlc_.forked(new_peer);
    clone.entries_ = entries_;
    return clone;
  }

private:
  PeerId peer_;
  Hlc hlc_;
  std::unordered_map<Id, SeqEntry<Id, V>> entries_;
};

} // namespace lazily

#endif // LAZILY_CRDT_HPP
