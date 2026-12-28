// One text element per code point, and the same element ids in every replica.

#include <lazily/crdt.hpp>
#include <lazily/lossless_tree_crdt.hpp>

#include <cstdio>
#include <cstdlib>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

using namespace lazily;

namespace {

void check(bool ok, const char* what) {
  if (ok) return;
  std::fprintf(stderr, "FAIL: %s\n", what);
  std::exit(1);
}

const std::string kText = "a\u00e9\u65e5\U0001F600b"; // 1, 2, 3, 4 and 1 bytes

void elements() {
  TextCrdt text = TextCrdt::from_str(1, kText);
  check(text.text() == kText, "text");
  check(text.visible_len() == 5, "one element per code point");
  std::multiset<std::string> chars;
  for (const auto& op : text.delta_since({}))
    chars.insert(op.ch);
  check(chars == std::multiset<std::string>{"a", "\u00e9", "\u65e5", "\U0001F600", "b"},
        "each op carries a whole character");
  text.del(3);
  text.insert_str(1, "\u00fc-");
  check(text.text() == "a\u00fc-\u00e9\u65e5b", "indexes count code points");

  const std::string malformed = "a\xff\xe6\x97";
  check(TextCrdt::from_str(1, malformed).text() == malformed, "malformed bytes are kept");
}

// Splits and merges by one peer, edits by another, delivered to a third.
void replicas() {
  const std::string pieces[] = {"\u00e9", "x", "\u65e5", "\U0001F600"};
  for (unsigned seed = 0; seed < 200; ++seed) {
    std::mt19937 random(seed);
    LosslessTreeCrdt one(1), two(2), three(3);
    std::vector<OpId> leaves{
        one.create_node(kTreeRoot, nullptr, TreeNodeSeedLeaf{LeafKind::Raw, kText})};
    two.apply_update(one.diff(three.frontier()));
    for (int step = 0; step < 12; ++step) {
      LosslessTreeCrdt& at = random() % 2 ? one : two;
      LosslessTreeCrdt& other = &at == &one ? two : one;
      const size_t i = random() % leaves.size();
      const std::string text = at.leaf_text(leaves[i]).value();
      std::vector<size_t> bounds;
      for (size_t b = 0; b < text.size(); b += utf8_char_size(text, b))
        bounds.push_back(b);
      bounds.push_back(text.size());
      const size_t from = bounds[random() % bounds.size()];
      switch (random() % 4) {
      case 0:
        if (from > 0 && from < text.size()) {
          leaves.insert(leaves.begin() + static_cast<std::ptrdiff_t>(i) + 1,
                        at.split_leaf(leaves[i], from));
        }
        break;
      case 1:
        if (i + 1 < leaves.size()) {
          at.merge_adjacent_leaves(leaves[i], leaves[i + 1]);
          leaves.erase(leaves.begin() + static_cast<std::ptrdiff_t>(i) + 1);
        }
        break;
      default:
        at.edit_leaf(leaves[i], from, from < text.size() ? utf8_char_size(text, from) : 0,
                     pieces[random() % 4]);
      }
      other.apply_update(at.diff(other.frontier()));
      check(one.render() == two.render(), "two peers render the same text");
    }
    three.apply_update(one.diff(three.frontier()));
    check(three.render() == one.render(), "a late replica renders the same text");
  }
}

void offsets() {
  LosslessTreeCrdt tree(1);
  const OpId leaf =
      tree.create_node(kTreeRoot, nullptr, TreeNodeSeedLeaf{LeafKind::Raw, "\u00e9b"});
  const auto refused = [](auto&& f) {
    try {
      f();
    } catch (const std::out_of_range&) {
      return true;
    }
    return false;
  };
  check(refused([&] { tree.edit_leaf(leaf, 1, 0, "x"); }), "an edit inside a character");
  check(refused([&] { tree.edit_leaf(leaf, 0, 1, ""); }), "deleting half a character");
  check(refused([&] { tree.edit_leaf(leaf, 3, 1, ""); }), "deleting past the end");
  check(refused([&] { (void)tree.split_leaf(leaf, 1); }), "a split inside a character");
  check(tree.render() == "\u00e9b", "a refused edit changes nothing");
}

} // namespace

int main() {
  elements();
  replicas();
  offsets();
  std::puts("PASS text_code_points");
}
