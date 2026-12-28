#ifndef LAZILY_LOSSLESS_TREE_CRDT_HPP
#define LAZILY_LOSSLESS_TREE_CRDT_HPP

#include <lazily/crdt.hpp>
#include <lazily/types.hpp>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace lazily {

enum class LeafKind { Token, Trivia, Raw, Error };

struct TreeSortKey {
  std::vector<int> frac;
  PeerId peer;

  int compare(const TreeSortKey& o) const {
    size_t min_len = std::min(frac.size(), o.frac.size());
    for (size_t i = 0; i < min_len; ++i) {
      if (frac[i] != o.frac[i]) return frac[i] < o.frac[i] ? -1 : 1;
    }
    if (frac.size() != o.frac.size()) return frac.size() < o.frac.size() ? -1 : 1;
    if (peer != o.peer) return peer < o.peer ? -1 : 1;
    return 0;
  }
  bool operator<(const TreeSortKey& o) const { return compare(o) < 0; }
  bool operator==(const TreeSortKey& o) const { return compare(o) == 0; }
};

struct TreeNodeSeedElement {
  std::string kind;
};
struct TreeNodeSeedLeaf {
  LeafKind kind;
  std::string text;
};
using TreeNodeSeed = std::variant<TreeNodeSeedElement, TreeNodeSeedLeaf>;

struct TreeOpCreateNode {
  OpId id;
  OpId parent;
  TreeSortKey sort;
  TreeNodeSeed seed;
};
struct TreeOpTombstone {
  OpId node;
};
struct TreeOpReorder {
  OpId node;
  TreeSortKey sort;
};
struct TreeOpLeafEdit {
  OpId node;
  OpId prev;
  std::vector<TextOp> ops;
};
struct TreeOpSplitLeaf {
  OpId node;
  OpId new_id;
  TreeSortKey sort;
  int at_char;
  OpId prev;
};
struct TreeOpMergeLeaves {
  OpId left;
  OpId right;
  OpId prev_left;
  OpId prev_right;
};

using TreeOpKind = std::variant<TreeOpCreateNode, TreeOpTombstone, TreeOpReorder, TreeOpLeafEdit,
                                TreeOpSplitLeaf, TreeOpMergeLeaves>;

struct TreeOp {
  OpId id;
  TreeOpKind kind;
};

struct TreeUpdate {
  std::vector<TreeOp> ops;
};

struct TreeDotRange {
  int64_t contiguous = 0;
  std::unordered_set<int64_t> sparse;

  bool contains(int64_t counter) const {
    if (counter <= contiguous) return true;
    return sparse.count(counter) > 0;
  }

  void observe(int64_t counter) {
    if (counter <= contiguous) return;
    sparse.insert(counter);
    while (sparse.count(contiguous + 1)) {
      sparse.erase(contiguous + 1);
      contiguous++;
    }
  }
};

struct TreeVersionFrontier {
  std::unordered_map<PeerId, TreeDotRange> dots;

  bool contains(const OpId& id) const {
    auto it = dots.find(id.peer);
    if (it == dots.end()) return false;
    return it->second.contains(id.counter);
  }

  void observe(const OpId& id) { dots[id.peer].observe(id.counter); }
};

inline const OpId kTreeRoot = {0, 0};

inline std::vector<int> tree_key_between(const std::vector<int>* lo, const std::vector<int>* hi) {
  if (!lo && !hi) return {128};
  if (!lo) {
    if (hi->front() > 1) return {hi->front() / 2};
    std::vector<int> result = *hi;
    result.push_back(128);
    return result;
  }
  if (!hi) {
    std::vector<int> result = *lo;
    result.push_back(128);
    return result;
  }
  size_t min_len = std::min(lo->size(), hi->size());
  for (size_t i = 0; i < min_len; ++i) {
    if (lo->at(i) < hi->at(i) && hi->at(i) - lo->at(i) > 1) {
      std::vector<int> result(lo->begin(), lo->begin() + i + 1);
      result.back() = (lo->at(i) + hi->at(i)) / 2;
      return result;
    }
  }
  std::vector<int> result = *lo;
  result.push_back(128);
  return result;
}

struct TreeNode {
  OpId id;
  std::optional<OpId> parent;
  TreeSortKey sort;
  OpId sort_stamp;
  bool is_leaf = false;
  LeafKind leaf_kind = LeafKind::Token;
  std::string element_kind;
  std::shared_ptr<TextCrdt> text;
  std::optional<OpId> tomb;
  OpId text_head;
};

class LosslessTreeCrdt {
public:
  explicit LosslessTreeCrdt(PeerId peer) : peer_(peer), counter_(0) {
    TreeNode root;
    root.id = kTreeRoot;
    root.sort = {{128}, peer};
    root.sort_stamp = {0, peer};
    root.is_leaf = false;
    root.element_kind = "root";
    nodes_[kTreeRoot] = root;
  }

  OpId create_node(const OpId& parent, const OpId* after, TreeNodeSeed seed) {
    auto id = next_id();
    auto parent_it = nodes_.find(parent);
    if (parent_it == nodes_.end()) return id;

    auto left = after ? &nodes_[*after].sort : nullptr;
    auto right = find_right_sibling(parent, after);
    auto key = TreeSortKey{
        tree_key_between(left ? &left->frac : nullptr, right ? &right->frac : nullptr), peer_};

    TreeNode node;
    node.id = id;
    node.parent = parent;
    node.sort = key;
    node.sort_stamp = id;

    if (std::holds_alternative<TreeNodeSeedElement>(seed)) {
      node.is_leaf = false;
      node.element_kind = std::get<TreeNodeSeedElement>(seed).kind;
    } else {
      auto& leaf = std::get<TreeNodeSeedLeaf>(seed);
      node.is_leaf = true;
      node.leaf_kind = leaf.kind;
      node.text = std::make_shared<TextCrdt>(peer_);
      node.text->insert_str(0, leaf.text);
      node.text_head = id;
    }

    nodes_[id] = node;
    children_[parent].push_back(id);
    record(TreeOp{id, TreeOpCreateNode{id, parent, key, seed}});
    return id;
  }

  void tombstone_node(const OpId& node_id) {
    auto it = nodes_.find(node_id);
    if (it == nodes_.end()) return;
    if (it->second.tomb) {
      if (it->second.tomb < node_id) return;
    }
    it->second.tomb = next_id();
    record(TreeOp{it->second.tomb.value(), TreeOpTombstone{node_id}});
  }

  void reorder_child(const OpId& node_id, const OpId* after) {
    auto it = nodes_.find(node_id);
    if (it == nodes_.end()) return;
    auto parent = it->second.parent;
    if (!parent) return;

    auto left = after ? &nodes_[*after].sort : nullptr;
    auto right = find_right_sibling(*parent, after);
    auto key = TreeSortKey{
        tree_key_between(left ? &left->frac : nullptr, right ? &right->frac : nullptr), peer_};

    auto stamp = next_id();
    it->second.sort = key;
    it->second.sort_stamp = stamp;
    record(TreeOp{stamp, TreeOpReorder{node_id, key}});
  }

  void edit_leaf(const OpId& node_id, size_t at_byte, size_t delete_bytes,
                 const std::string& insert) {
    auto it = nodes_.find(node_id);
    if (it == nodes_.end() || !it->second.is_leaf || !it->second.text) return;

    // Re-own the leaf's TextCrdt under local peer
    it->second.text = std::make_shared<TextCrdt>(it->second.text->fork(peer_));

    // The per-leaf TextCrdt is BYTE-indexed (one element per byte), so the
    // UTF-8 byte offset is the direct index — converting it to a codepoint index
    // split multibyte characters (`héllo` at byte 3 landed inside `é`).
    // For ASCII this is identical to the old byte_to_char path. #lzcellkernel
    size_t byte_pos = at_byte;
    for (size_t i = 0; i < delete_bytes && byte_pos < it->second.text->visible_len();) {
      it->second.text->del(byte_pos);
      ++i;
    }
    if (!insert.empty()) {
      it->second.text->insert_str(byte_pos, insert);
    }

    auto prev = it->second.text_head;
    auto stamp = next_id();
    it->second.text_head = stamp;
    auto vv = it->second.text->version_vector();
    auto delta = it->second.text->delta_since({});
    record(TreeOp{stamp, TreeOpLeafEdit{node_id, prev, delta}});
  }

  OpId split_leaf(const OpId& node_id, size_t at_byte) {
    auto it = nodes_.find(node_id);
    if (it == nodes_.end() || !it->second.is_leaf || !it->second.text) return {};

    auto text = it->second.text->text();
    size_t char_pos = byte_to_char(text, at_byte);
    std::string head = text.substr(0, at_byte);
    std::string tail = text.substr(at_byte);

    // ONE id, used as both the op stamp and the tail node's identity — the same
    // shape as lazily-rs (`let new = TreeNodeId(op_id)`). Minting two ids left
    // the first one attached to no op at all, so it was a permanent hole in this
    // replica's frontier; once `apply_update` gates a `LeafEdit` on
    // `frontier.contains(prev)` (#lzcppapplyupdatelamport), an edit to the tail
    // carried a `prev` no partner could ever hold and buffered forever. It also
    // made the tail's `text_head` differ between the local and the applied path
    // (`apply_op` has always used the op id there).
    auto stamp = next_id();
    auto new_id = stamp;
    auto parent = it->second.parent.value_or(kTreeRoot);

    // Re-seed head
    it->second.text = std::make_shared<TextCrdt>(peer_);
    it->second.text->insert_str(0, head);
    auto prev = it->second.text_head;
    it->second.text_head = stamp;

    // Create tail node
    TreeNode tail_node;
    tail_node.id = new_id;
    tail_node.parent = parent;
    tail_node.sort = TreeSortKey{tree_key_between(&it->second.sort.frac, nullptr), peer_};
    tail_node.sort_stamp = new_id;
    tail_node.is_leaf = true;
    tail_node.leaf_kind = it->second.leaf_kind;
    tail_node.text = std::make_shared<TextCrdt>(new_id.peer);
    tail_node.text->insert_str(0, tail);
    tail_node.text_head = stamp;
    nodes_[new_id] = tail_node;
    children_[parent].push_back(new_id);

    record(TreeOp{
        stamp, TreeOpSplitLeaf{node_id, new_id, tail_node.sort, static_cast<int>(char_pos), prev}});
    return new_id;
  }

  void merge_adjacent_leaves(const OpId& left_id, const OpId& right_id) {
    auto lit = nodes_.find(left_id);
    auto rit = nodes_.find(right_id);
    if (lit == nodes_.end() || rit == nodes_.end()) return;
    if (!lit->second.is_leaf || !rit->second.is_leaf) return;

    std::string merged = lit->second.text->text() + rit->second.text->text();
    lit->second.text = std::make_shared<TextCrdt>(peer_);
    lit->second.text->insert_str(0, merged);

    auto prev_left = lit->second.text_head;
    auto prev_right = rit->second.text_head;
    auto stamp = next_id();
    lit->second.text_head = stamp;

    // Tombstone right node
    rit->second.tomb = next_id();

    record(TreeOp{stamp, TreeOpMergeLeaves{left_id, right_id, prev_left, prev_right}});
  }

  std::string render() const {
    std::string result;
    // An explicit stack: a peer decides how deep elements nest.
    std::vector<OpId> stack{kTreeRoot};
    while (!stack.empty()) {
      const OpId id = stack.back();
      stack.pop_back();
      auto it = nodes_.find(id);
      if (it == nodes_.end() || it->second.tomb) continue;
      if (it->second.is_leaf && it->second.text) {
        result += it->second.text->text();
        continue;
      }
      push_sorted_children(id, stack);
    }
    return result;
  }

  size_t live_node_count() const {
    // The synthetic ROOT container is not a document node — exclude it, matching
    // lazily-rs `live_node_count` and the spec. #lzcellkernel
    size_t count = 0;
    for (auto& [id, node] : nodes_) {
      if (!(id == kTreeRoot) && !node.tomb) ++count;
    }
    return count;
  }

  const TreeVersionFrontier& frontier() const { return frontier_; }

  std::optional<std::string> element_kind(const OpId& node) const {
    auto it = nodes_.find(node);
    if (it == nodes_.end() || it->second.is_leaf) return std::nullopt;
    return it->second.element_kind;
  }

  std::optional<LeafKind> leaf_kind(const OpId& node) const {
    auto it = nodes_.find(node);
    if (it == nodes_.end() || !it->second.is_leaf) return std::nullopt;
    return it->second.leaf_kind;
  }

  std::vector<OpId> children(const OpId& parent) const {
    std::vector<OpId> result;
    auto it = children_.find(parent);
    if (it != children_.end()) {
      for (auto& c : it->second) {
        if (nodes_.at(c).tomb) continue;
        result.push_back(c);
      }
    }
    return result;
  }

  std::optional<std::string> leaf_text(const OpId& node) const {
    auto it = nodes_.find(node);
    if (it == nodes_.end() || !it->second.is_leaf || !it->second.text) return std::nullopt;
    return it->second.text->text();
  }

  // Ops this replica holds that `their` frontier lacks, in canonical
  // (counter, peer) order.
  //
  // The sort is a CROSS-BINDING CONTRACT, not a local tidiness choice. The
  // shared corpus addresses the returned ops POSITIONALLY —
  // `lossless-tree/non_contiguous_anti_entropy.json` says
  // `deliver.only: [0, 2]`, which indexes into whatever `diff` returns — so the
  // fixture only means the same thing in every binding while every binding
  // returns the same order. lazily-rs, -py, -js, -go and -zig all sort here;
  // lazily-cpp returned raw LOG order until #lzdifforderallbindings, and log
  // order is arrival order: a remote op with a lower counter that arrives after
  // a local op with a higher one is appended LAST by `record` while sorting
  // EARLIER. The corpus cannot catch the difference (applying an update is
  // order-tolerant by design, and two indices select the same SET either way),
  // so tests/test_lossless_tree_diff_order.cpp pins it directly.
  TreeUpdate diff(const TreeVersionFrontier& their) const {
    TreeUpdate update;
    for (auto& op : log_) {
      if (!their.contains(op.id)) {
        update.ops.push_back(op);
      }
    }
    std::sort(update.ops.begin(), update.ops.end(),
              [](const TreeOp& a, const TreeOp& b) { return a.id.compare(b.id) < 0; });
    return update;
  }

  // Apply a batch of remote ops. Idempotent (already-held ops are skipped) and
  // order-tolerant (an op whose target/parent or `prev` has not arrived is
  // buffered and retried). Advances the Lamport counter past every observed op.
  //
  // BOTH of those clauses were missing until #lzcppapplyupdatelamport, and the
  // shared corpus discriminated neither:
  //
  // * The counter never advanced, so a replica that received a higher-counter
  //   remote op and then edited locally minted an id at or below one it already
  //   held — colliding with it, or sorting before it and losing every LWW
  //   comparison (`Reorder`'s `op.id > sort_stamp`, `Tombstone`'s smaller-id
  //   wins). No fixture makes a local edit AFTER receiving a higher-counter
  //   remote op, so nothing caught it.
  // * `buffered_` was declared and never touched, so an op whose parent had not
  //   arrived was applied against a missing node and silently DROPPED by
  //   `apply_op`'s existence guards — never retried, gone from the tree while
  //   `record` told the frontier it was held, so no later diff re-requested it.
  //   `non_contiguous_anti_entropy.json` delivers a gap but every delivered op's
  //   parent is already present, so nothing caught that either.
  //
  // The contract is lazily-spec docs/lossless-tree-crdt.md ("the counter advances
  // past every observed op"; "`apply_update` is idempotent … and buffers ops whose
  // parent/target or `prev` has not arrived yet"), and lazily-rs, -go, -py, -zig
  // and -js all implement exactly this shape. tests/test_lossless_tree_apply_update.cpp
  // pins both directly, since the corpus cannot.
  void apply_update(const TreeUpdate& update) {
    for (auto& op : update.ops) {
      // Advance BEFORE the idempotence skip: an op we already hold still tells
      // us a peer's clock ran that far, and the four reference bindings all
      // advance unconditionally.
      if (op.id.counter > counter_) counter_ = op.id.counter;
      if (frontier_.contains(op.id)) continue; // already known — idempotent
      buffered_.push_back(op);
    }
    drain_buffered();
  }

  // Observe a locally-produced or newly-applied op into this replica's frontier
  // AND append it to the log, so `diff` excludes ops the replica already knows
  // and can forward applied ops onward (matches lazily-rs `record`). #lzcellkernel
  void record(TreeOp op) {
    frontier_.observe(op.id);
    log_.push_back(std::move(op));
  }

  LosslessTreeCrdt fork(PeerId new_peer) const {
    LosslessTreeCrdt clone(new_peer);
    clone.counter_ = counter_;
    clone.nodes_ = nodes_;
    clone.children_ = children_;
    clone.log_ = log_;
    clone.frontier_ = frontier_;
    clone.buffered_ = buffered_; // matches lazily-rs `fork`: undelivered
                                 // dependencies survive the fork.
    return clone;
  }

private:
  PeerId peer_;
  int64_t counter_;
  // Hash-indexed (OpId has std::hash — see crdt.hpp). Mirrors the TextCrdt
  // v0.6.x migration: drops per-node RB-tree allocation + O(log n) ops to O(1)
  // avg on every insert / lookup / iteration. Tree ordering is established
  // explicitly by `render` / `find_right_sibling` (which sort children by
  // `TreeSortKey`), so map iteration order is not relied upon
  // (#lzcppunorderedmap).
  std::unordered_map<OpId, TreeNode> nodes_;
  std::unordered_map<OpId, std::vector<OpId>> children_;
  std::vector<TreeOp> log_;
  TreeVersionFrontier frontier_;
  // Ops received whose dependencies have not arrived yet. Drained (and retried)
  // by `drain_buffered`; an op leaves this vector only by being applied.
  std::vector<TreeOp> buffered_;

  OpId next_id() { return {++counter_, peer_}; }

  // Apply every buffered op whose dependencies are present, in the order of
  // repeated passes over the buffer. An op that has to wait is tried again only
  // when what it waits for arrives, so an update that lists children before
  // their parents does not cost one pass per level.
  void drain_buffered() {
    using Turn = std::pair<size_t, size_t>; // a pass, and the op's index in it
    std::vector<TreeOp> pending;
    pending.swap(buffered_);
    std::priority_queue<Turn, std::vector<Turn>, std::greater<Turn>> turns;
    for (size_t i = 0; i < pending.size(); ++i)
      turns.push({0, i});
    std::unordered_map<OpId, std::vector<size_t>> waiting_for_node;
    std::unordered_map<OpId, std::vector<size_t>> waiting_for_op;
    std::vector<bool> held(pending.size(), false);
    while (!turns.empty()) {
      const auto [pass, index] = turns.top();
      turns.pop();
      TreeOp& op = pending[index];
      held[index] = false;
      if (frontier_.contains(op.id)) continue;
      if (auto missing = missing_dependency(op)) {
        held[index] = true;
        (missing->is_node ? waiting_for_node : waiting_for_op)[missing->id].push_back(index);
        continue;
      }
      apply_op(op);
      record(op); // observe into the frontier AND append to the log so this
                  // replica can forward the op transitively (anti-entropy).
      auto wake = [&, pass = pass, index = index](auto& waiting, const OpId& id) {
        auto it = waiting.find(id);
        if (it == waiting.end()) return;
        for (size_t waiter : it->second)
          turns.push({waiter > index ? pass : pass + 1, waiter});
        waiting.erase(it);
      };
      wake(waiting_for_op, op.id);
      if (auto* k = std::get_if<TreeOpCreateNode>(&op.kind)) wake(waiting_for_node, k->id);
      if (auto* k = std::get_if<TreeOpSplitLeaf>(&op.kind)) wake(waiting_for_node, k->new_id);
    }
    for (size_t i = 0; i < pending.size(); ++i) {
      if (held[i] && !frontier_.contains(pending[i].id)) buffered_.push_back(std::move(pending[i]));
    }
  }

  struct Dependency {
    bool is_node; // a node, or else an op
    OpId id;
  };

  // The first thing an op needs present before `apply_op` can do anything but
  // drop it. Split and merge reseed a leaf's text destructively, so per-leaf text
  // ops form a causal chain: each carries the prior text-op id (`prev`) and waits
  // for it.
  std::optional<Dependency> missing_dependency(const TreeOp& op) const {
    auto node = [this](const OpId& id) -> std::optional<Dependency> {
      if (nodes_.count(id)) return std::nullopt;
      return Dependency{true, id};
    };
    auto prev = [this](const OpId& id) -> std::optional<Dependency> {
      if (frontier_.contains(id)) return std::nullopt;
      return Dependency{false, id};
    };
    if (auto* k = std::get_if<TreeOpCreateNode>(&op.kind)) return node(k->parent);
    if (auto* k = std::get_if<TreeOpTombstone>(&op.kind)) return node(k->node);
    if (auto* k = std::get_if<TreeOpReorder>(&op.kind)) return node(k->node);
    if (auto* k = std::get_if<TreeOpLeafEdit>(&op.kind)) {
      if (auto missing = node(k->node)) return missing;
      return prev(k->prev);
    }
    if (auto* k = std::get_if<TreeOpSplitLeaf>(&op.kind)) {
      if (auto missing = node(k->node)) return missing;
      return prev(k->prev);
    }
    auto& k = std::get<TreeOpMergeLeaves>(op.kind);
    if (auto missing = node(k.left)) return missing;
    if (auto missing = node(k.right)) return missing;
    if (auto missing = prev(k.prev_left)) return missing;
    return prev(k.prev_right);
  }

  const TreeSortKey* find_right_sibling(const OpId& parent, const OpId* after) const {
    auto it = children_.find(parent);
    if (it == children_.end()) return nullptr;
    bool found_after = (after == nullptr);
    for (auto& c : it->second) {
      auto nit = nodes_.find(c);
      if (nit == nodes_.end() || nit->second.tomb) continue;
      if (found_after) return &nit->second.sort;
      if (after && c == *after) found_after = true;
    }
    return nullptr;
  }

  static size_t byte_to_char(const std::string& s, size_t byte_offset) {
    size_t char_count = 0;
    for (size_t i = 0; i < byte_offset && i < s.size(); ++i) {
      if ((s[i] & 0xC0) != 0x80) ++char_count;
    }
    return char_count;
  }

  // Pushes the live children of `id`, the last one first, so that the first one
  // comes off the stack first.
  void push_sorted_children(const OpId& id, std::vector<OpId>& stack) const {
    auto cit = children_.find(id);
    if (cit == children_.end()) return;
    std::vector<std::pair<TreeSortKey, OpId>> sorted_children;
    for (auto& c : cit->second) {
      auto nit = nodes_.find(c);
      if (nit == nodes_.end() || nit->second.tomb) continue;
      sorted_children.push_back({nit->second.sort, c});
    }
    std::sort(sorted_children.begin(), sorted_children.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    for (auto it = sorted_children.rbegin(); it != sorted_children.rend(); ++it)
      stack.push_back(it->second);
  }

  void apply_op(const TreeOp& op) {
    if (std::holds_alternative<TreeOpCreateNode>(op.kind)) {
      auto& k = std::get<TreeOpCreateNode>(op.kind);
      if (nodes_.count(k.id)) return;
      TreeNode node;
      node.id = k.id;
      node.parent = k.parent;
      node.sort = k.sort;
      node.sort_stamp = op.id;
      if (std::holds_alternative<TreeNodeSeedElement>(k.seed)) {
        node.is_leaf = false;
        node.element_kind = std::get<TreeNodeSeedElement>(k.seed).kind;
      } else {
        auto& leaf = std::get<TreeNodeSeedLeaf>(k.seed);
        node.is_leaf = true;
        node.leaf_kind = leaf.kind;
        node.text = std::make_shared<TextCrdt>(k.id.peer);
        node.text->insert_str(0, leaf.text);
        node.text_head = k.id;
      }
      nodes_[k.id] = node;
      children_[k.parent].push_back(k.id);
    } else if (std::holds_alternative<TreeOpTombstone>(op.kind)) {
      auto& k = std::get<TreeOpTombstone>(op.kind);
      auto it = nodes_.find(k.node);
      if (it != nodes_.end()) {
        if (!it->second.tomb || op.id < *it->second.tomb) {
          it->second.tomb = op.id;
        }
      }
    } else if (std::holds_alternative<TreeOpReorder>(op.kind)) {
      auto& k = std::get<TreeOpReorder>(op.kind);
      auto it = nodes_.find(k.node);
      if (it != nodes_.end() && op.id > it->second.sort_stamp) {
        it->second.sort = k.sort;
        it->second.sort_stamp = op.id;
      }
    } else if (std::holds_alternative<TreeOpLeafEdit>(op.kind)) {
      auto& k = std::get<TreeOpLeafEdit>(op.kind);
      auto it = nodes_.find(k.node);
      if (it != nodes_.end() && it->second.is_leaf && it->second.text) {
        it->second.text->apply_delta(k.ops);
        it->second.text_head = op.id;
      }
    } else if (std::holds_alternative<TreeOpSplitLeaf>(op.kind)) {
      auto& k = std::get<TreeOpSplitLeaf>(op.kind);
      auto it = nodes_.find(k.node);
      if (it != nodes_.end() && it->second.is_leaf && it->second.text) {
        std::string text = it->second.text->text();
        size_t byte_pos = char_to_byte(text, k.at_char);
        std::string head = text.substr(0, byte_pos);
        std::string tail = text.substr(byte_pos);
        it->second.text = std::make_shared<TextCrdt>(k.node.peer);
        it->second.text->insert_str(0, head);
        it->second.text_head = op.id;
        TreeNode tail_node;
        tail_node.id = k.new_id;
        tail_node.parent = it->second.parent;
        tail_node.sort = k.sort;
        tail_node.sort_stamp = op.id;
        tail_node.is_leaf = true;
        tail_node.leaf_kind = it->second.leaf_kind;
        tail_node.text = std::make_shared<TextCrdt>(k.new_id.peer);
        tail_node.text->insert_str(0, tail);
        tail_node.text_head = op.id;
        nodes_[k.new_id] = tail_node;
        if (it->second.parent) {
          children_[*it->second.parent].push_back(k.new_id);
        }
      }
    } else if (std::holds_alternative<TreeOpMergeLeaves>(op.kind)) {
      auto& k = std::get<TreeOpMergeLeaves>(op.kind);
      auto lit = nodes_.find(k.left);
      auto rit = nodes_.find(k.right);
      if (lit != nodes_.end() && rit != nodes_.end() && lit->second.is_leaf &&
          rit->second.is_leaf) {
        std::string merged = lit->second.text->text() + rit->second.text->text();
        lit->second.text = std::make_shared<TextCrdt>(peer_);
        lit->second.text->insert_str(0, merged);
        lit->second.text_head = op.id;
        rit->second.tomb = op.id;
      }
    }
  }

  static size_t char_to_byte(const std::string& s, size_t char_offset) {
    size_t byte_pos = 0;
    size_t char_count = 0;
    while (byte_pos < s.size() && char_count < char_offset) {
      if ((s[byte_pos] & 0xC0) != 0x80) ++char_count;
      ++byte_pos;
    }
    return byte_pos;
  }
};

} // namespace lazily

#endif // LAZILY_LOSSLESS_TREE_CRDT_HPP
