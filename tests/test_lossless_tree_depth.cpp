// Depth of lossless trees. The walks are also compared with recursive ones on small
// random inputs.

#include "depth_support.hpp"

#include <lazily/lossless_tree_crdt.hpp>

#include <algorithm>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace lazily;

namespace {

void deep_lossless_tree() {
  LosslessTreeCrdt tree(1);
  OpId parent = kTreeRoot;
  for (int i = 0; i < kDepth; ++i)
    parent = tree.create_node(parent, nullptr, TreeNodeSeedElement{"e"});
  tree.create_node(parent, nullptr, TreeNodeSeedLeaf{LeafKind::Raw, "leaf"});
  TreeUpdate update = tree.diff({});
  for (bool reversed : {false, true}) {
    if (reversed) std::reverse(update.ops.begin(), update.ops.end());
    LosslessTreeCrdt other(2);
    other.apply_update(update);
    check(other.render() == "leaf", "lossless tree: render");
    check(other.fork(3).render() == "leaf", "lossless tree: fork");
    check(other.diff({}).ops.size() == static_cast<size_t>(kDepth) + 1, "lossless tree: diff");
  }
}

void random_lossless_tree() {
  for (unsigned seed = 0; seed < 200; ++seed) {
    std::mt19937 rng(seed);
    LosslessTreeCrdt tree(1);
    std::vector<OpId> elements{kTreeRoot}, leaves;
    for (int step = 0; step < 40; ++step) {
      const OpId parent = elements[rng() % elements.size()];
      const auto kids = tree.children(parent);
      const OpId* after = !kids.empty() && rng() % 2 == 0 ? &kids[rng() % kids.size()] : nullptr;
      const auto k = rng() % 8;
      if (k < 2) {
        elements.push_back(tree.create_node(parent, after, TreeNodeSeedElement{"e"}));
      } else if (k == 2 && !leaves.empty()) {
        tree.tombstone_node(leaves[rng() % leaves.size()]);
      } else if (k == 3 && !leaves.empty()) {
        tree.edit_leaf(leaves[rng() % leaves.size()], 0, 0, "x");
      } else if (k == 4 && !leaves.empty()) {
        const OpId leaf = leaves[rng() % leaves.size()];
        if (!tree.leaf_text(leaf)->empty()) leaves.push_back(tree.split_leaf(leaf, 1));
      } else {
        leaves.push_back(tree.create_node(
            parent, after, TreeNodeSeedLeaf{LeafKind::Token, "<" + std::to_string(step) + ">"}));
      }
    }
    auto ops = tree.diff({}).ops;
    std::shuffle(ops.begin(), ops.end(), rng);
    if (rng() % 2 == 0) ops.erase(ops.begin());
    ops.insert(ops.end(), ops.begin(), ops.begin() + 5);

    LosslessTreeCrdt got(2), want(2);
    std::vector<TreeOp> waiting;
    while (!ops.empty()) {
      const auto n = static_cast<std::ptrdiff_t>(std::min<size_t>(ops.size(), 1 + rng() % 30));
      got.apply_update(TreeUpdate{{ops.begin(), ops.begin() + n}});
      // The reference: passes over the buffer, one op at a time, until one
      // changes nothing. A fork shows whether an op could be applied.
      for (auto it = ops.begin(); it != ops.begin() + n; ++it)
        if (!want.frontier().contains(it->id)) waiting.push_back(*it);
      for (bool progressed = true; progressed;) {
        progressed = false;
        std::vector<TreeOp> left;
        for (auto& op : waiting) {
          if (want.frontier().contains(op.id)) continue;
          LosslessTreeCrdt trial = want.fork(2);
          trial.apply_update(TreeUpdate{{op}});
          if (trial.frontier().contains(op.id)) {
            want.apply_update(TreeUpdate{{op}});
            progressed = true;
          } else {
            left.push_back(op);
          }
        }
        waiting = std::move(left);
      }
      ops.erase(ops.begin(), ops.begin() + n);
      check(got.render() == want.render(), "random lossless tree: render");
      check(got.diff({}).ops.size() == want.diff({}).ops.size(), "random lossless tree: applied");
    }
  }
}

} // namespace

int main(int argc, char** argv) {
  return run_depth_tests(
      argc, argv,
      {{"deep_lossless_tree", deep_lossless_tree}, {"random_lossless_tree", random_lossless_tree}});
}
