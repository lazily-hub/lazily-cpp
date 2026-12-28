#ifndef LAZILY_SEM_TREE_HPP
#define LAZILY_SEM_TREE_HPP

#include <lazily/cell.hpp>
#include <lazily/collections.hpp>
#include <lazily/context.hpp>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace lazily {

template <typename V, typename D> struct SemNode {
  std::string id;
  Source<V> value_cell;
  Source<int> child_keys_cell;
  std::vector<std::string> child_order;
  std::unordered_map<std::string, std::shared_ptr<SemNode<V, D>>> children;
  Computed<D> slot;
  int child_version;

  // Releases the nodes below in a loop: the implicit destructor calls itself
  // once per level.
  ~SemNode() {
    std::vector<std::shared_ptr<SemNode>> released;
    release_children(released);
    while (!released.empty()) {
      auto node = std::move(released.back());
      released.pop_back();
      if (node.use_count() == 1) node->release_children(released);
    }
  }

private:
  void release_children(std::vector<std::shared_ptr<SemNode>>& out) {
    for (auto& [_, child] : children)
      out.push_back(std::move(child));
    children.clear();
  }
};

template <typename V, typename D> class SemTree {
public:
  using FoldFn = std::function<D(const V&, const std::vector<D>&)>;

  SemTree(Context& ctx, const std::string& root_id, V root_value, FoldFn fold)
      : ctx_(ctx), fold_(std::move(fold)) {
    root_ = std::make_shared<SemNode<V, D>>();
    root_->id = root_id;
    root_->value_cell = ctx_.source(std::move(root_value));
    root_->child_version = 0;
    root_->child_keys_cell = ctx_.source(0);
    root_->slot = build_fold_computed(root_);
    index_[root_id].push_back(root_);
  }

  void add_child(const std::string& parent_id, const std::string& child_id, V value) {
    auto parent = find_node(parent_id);
    if (!parent) return;
    auto child = std::make_shared<SemNode<V, D>>();
    child->id = child_id;
    child->value_cell = ctx_.source(std::move(value));
    child->child_version = 0;
    child->child_keys_cell = ctx_.source(0);
    child->slot = build_fold_computed(child);
    parent->child_order.push_back(child_id);
    auto& held = parent->children[child_id];
    if (held) forget(held);
    held = child;
    index_[child_id].push_back(child);
    parent->child_version++;
    ctx_.set(parent->child_keys_cell, parent->child_version);
  }

  void set_value(const std::string& id, V value) {
    auto node = find_node(id);
    if (!node) return;
    ctx_.set(node->value_cell, std::move(value));
  }

  void remove_child(const std::string& parent_id, const std::string& child_id) {
    auto parent = find_node(parent_id);
    if (!parent) return;
    parent->child_order.erase(
        std::remove(parent->child_order.begin(), parent->child_order.end(), child_id),
        parent->child_order.end());
    auto removed = parent->children.find(child_id);
    if (removed != parent->children.end()) {
      forget(removed->second);
      parent->children.erase(removed);
    }
    parent->child_version++;
    ctx_.set(parent->child_keys_cell, parent->child_version);
  }

  D value() { return ctx_.get(root_->slot); }

  std::optional<D> node_value(const std::string& id) {
    auto node = find_node(id);
    if (!node) return std::nullopt;
    return ctx_.get(node->slot);
  }

  bool is_cached(const std::string& id) {
    auto node = find_node(id);
    if (!node) return false;
    return ctx_.is_set(node->slot);
  }

  Computed<D> root_handle() { return root_->slot; }

  std::optional<Computed<D>> node_handle(const std::string& id) {
    auto node = find_node(id);
    if (!node) return std::nullopt;
    return node->slot;
  }

private:
  Context& ctx_;
  FoldFn fold_;
  std::shared_ptr<SemNode<V, D>> root_;
  // The nodes of the tree by id, oldest first. An id can occur more than once,
  // and then names the oldest node, which is never below another one of that id.
  std::unordered_map<std::string, std::vector<std::shared_ptr<SemNode<V, D>>>> index_;

  Computed<D> build_fold_computed(std::shared_ptr<SemNode<V, D>> node) {
    auto value_cell = node->value_cell;
    auto child_keys_cell = node->child_keys_cell;
    auto fold = fold_;

    return ctx_.computed<D>([=](Compute& ctx) -> D {
      (void)ctx.get(child_keys_cell);
      V val = ctx.get(value_cell);
      compute_below(ctx, *node);
      std::vector<D> child_vals;
      // Capture children at compute time
      auto n = node;
      for (auto& child_id : n->child_order) {
        auto it = n->children.find(child_id);
        if (it != n->children.end()) {
          child_vals.push_back(ctx.get(it->second->slot));
        }
      }
      return fold(val, child_vals);
    });
  }

  using NodeList = std::vector<SemNode<V, D>*>;

  // Computes the uncached nodes below `node`, children first and left to right:
  // the order in which nested reads compute them. The reads that follow find
  // every child cached, so no read nests deeper than one level.
  static void compute_below(Compute& ctx, SemNode<V, D>& node) {
    auto& context = ctx.untracked();
    NodeList stack;
    push_uncached(context, node, stack);
    if (stack.empty()) return;
    // Parents first and right to left: the reverse of the order to compute in.
    NodeList order;
    while (!stack.empty()) {
      auto* below = stack.back();
      stack.pop_back();
      order.push_back(below);
      push_uncached(context, *below, stack);
    }
    try {
      for (; !order.empty(); order.pop_back())
        (void)context.get(order.back()->slot);
    } catch (...) {
      // The fold of the last node threw. Nested reads would have subscribed
      // every node on the way down to it, so that an edit below still reaches
      // the readers above.
      order.push_back(&node);
      for (auto* reader : order) {
        const auto self = reader->slot.id();
        ctx.track_for(self, reader->value_cell.id());
        ctx.track_for(self, reader->child_keys_cell.id());
        for (auto& [_, child] : reader->children)
          ctx.track_for(self, child->slot.id());
      }
      throw;
    }
  }

  // Pushes the children of `node` that a read would compute.
  static void push_uncached(Context& context, SemNode<V, D>& node, NodeList& out) {
    for (auto& child_id : node.child_order) {
      auto it = node.children.find(child_id);
      if (it != node.children.end() && !context.is_set(it->second->slot))
        out.push_back(it->second.get());
    }
  }

  std::shared_ptr<SemNode<V, D>> find_node(const std::string& id) const {
    auto it = index_.find(id);
    return it == index_.end() ? nullptr : it->second.front();
  }

  // Drops `top` and the nodes below it, which are leaving the tree, from the
  // index.
  void forget(const std::shared_ptr<SemNode<V, D>>& top) {
    NodeList stack{top.get()};
    while (!stack.empty()) {
      auto* node = stack.back();
      stack.pop_back();
      for (auto& [_, child] : node->children)
        stack.push_back(child.get());
      auto it = index_.find(node->id);
      auto& nodes = it->second;
      nodes.erase(std::find_if(nodes.begin(), nodes.end(),
                               [node](const auto& held) { return held.get() == node; }));
      if (nodes.empty()) index_.erase(it);
    }
  }
};

} // namespace lazily

#endif // LAZILY_SEM_TREE_HPP
