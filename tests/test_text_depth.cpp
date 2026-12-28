// Depth of text. The walks are also compared with recursive ones on small
// random inputs.

#include "depth_support.hpp"

#include <lazily/crdt.hpp>

#include <algorithm>
#include <functional>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace lazily;

namespace {

std::string letters(int count) {
  std::string out;
  for (int i = 0; i < count; ++i)
    out += static_cast<char>('a' + i % 26);
  return out;
}

std::vector<TextOp> typed(const std::string& text, int authors) {
  std::vector<TextOp> ops;
  for (size_t i = 0; i < text.size(); ++i) {
    TextOp op{};
    op.id = OpId{static_cast<int64_t>(i + 1), 1 + static_cast<PeerId>(i % authors)};
    op.ch = text[i];
    if (i > 0) op.origin = ops.back().id;
    ops.push_back(op);
  }
  return ops;
}

void deep_text() {
  const std::string text = letters(kDepth);
  for (int authors : {1, 2}) {
    TextCrdt crdt(3);
    crdt.apply_delta(typed(text, authors));
    check(crdt.text() == text, "text: read");
    TextCrdt fork = crdt.fork(4);
    fork.insert_str(text.size() / 2, "|");
    fork.del(0);
    crdt.merge(fork);
    std::string want = text;
    want.insert(text.size() / 2, "|");
    want.erase(0, 1);
    check(crdt.text() == want, "text: merge");
    TextCrdt other(5);
    other.apply_delta(crdt.delta_since({}));
    check(other.text() == want, "text: remote ops");
  }
  auto ops = typed(text, 1);
  for (auto& op : ops)
    op.deleted = OpId{kDepth + 1, 1};
  TextCrdt deleted(3);
  deleted.apply_delta(ops);
  check(deleted.gc_with([](OpId) { return true; }) == text.size(), "text: collect a run");

  // An op with the id that stands for the document start.
  TextOp root{};
  root.ch = 'a';
  TextOp first{};
  first.id = OpId{1, 1};
  first.ch = 'b';
  first.origin = OpId{0, 0};
  TextCrdt odd(3);
  odd.apply_delta({root, first});
  check(odd.text() == "ba", "text: an op with the root id");
}

void random_text() {
  for (unsigned seed = 0; seed < 300; ++seed) {
    std::mt19937 rng(seed);
    std::vector<TextOp> ops;
    for (int i = 1; i <= 40; ++i) {
      TextOp op{};
      op.id = OpId{i, 1 + static_cast<PeerId>(rng() % 3)};
      op.ch = static_cast<char>('a' + i % 26);
      if (!ops.empty() && rng() % 5 != 0)
        op.origin = ops[ops.size() - 1 - rng() % std::min<size_t>(ops.size(), 4)].id;
      if (rng() % 3 == 0) op.deleted = OpId{100 + i, 1 + static_cast<PeerId>(rng() % 2)};
      ops.push_back(op);
    }
    std::function<std::string(const std::optional<OpId>&)> walk =
        [&](const std::optional<OpId>& origin) {
          std::vector<TextOp> kids;
          for (const auto& op : ops)
            if (op.origin == origin) kids.push_back(op);
          std::sort(kids.begin(), kids.end(),
                    [](const TextOp& a, const TextOp& b) { return b.id < a.id; });
          std::string out;
          for (const auto& kid : kids) {
            if (!kid.deleted) out += kid.ch;
            out += walk(kid.id);
          }
          return out;
        };
    TextCrdt crdt(9);
    crdt.apply_delta(ops);
    const std::string want = walk(std::nullopt);
    check(crdt.text() == want, "random text: order");
    // Collection to a fixpoint, one scan at a time.
    size_t removed = 0;
    for (bool again = true; again;) {
      again = false;
      for (size_t i = 0; i < ops.size(); ++i) {
        const bool used = std::any_of(ops.begin(), ops.end(), [&](const TextOp& op) {
          return op.origin && *op.origin == ops[i].id;
        });
        if (used || !ops[i].deleted || ops[i].deleted->peer != 1) continue;
        ops.erase(ops.begin() + static_cast<std::ptrdiff_t>(i));
        ++removed;
        again = true;
        break;
      }
    }
    check(crdt.gc_with([](OpId id) { return id.peer == 1; }) == removed, "random text: collected");
    check(crdt.text() == want, "random text: order after collection");
    check(crdt.delta_since({}).size() == ops.size(), "random text: ops left");
  }
}

} // namespace

int main(int argc, char** argv) {
  return run_depth_tests(argc, argv, {{"deep_text", deep_text}, {"random_text", random_text}});
}
