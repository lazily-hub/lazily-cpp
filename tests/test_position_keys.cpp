// Position keys: an element goes exactly where it was inserted.

#include "depth_support.hpp"

#include <lazily/crdt.hpp>
#include <lazily/lossless_tree_crdt.hpp>

#include <cstdint>
#include <numeric>
#include <random>
#include <vector>

using namespace lazily;

namespace {

void repeated_prepends() {
  SeqCrdt<int, int> seq(1);
  int64_t now = 0;
  for (int i = 599; i >= 0; --i)
    seq.insert_front(i, i, ++now);
  std::vector<int> want(600);
  std::iota(want.begin(), want.end(), 0);
  check(seq.order() == want, "600 prepends stay in order");
}

void random_inserts() {
  std::mt19937 random(1);
  SeqCrdt<int, int> seq(1);
  std::vector<int> want;
  for (int i = 0; i < 600; ++i) {
    const size_t at = random() % (want.size() + 1);
    seq.insert_between(i, i, at > 0 ? &want[at - 1] : nullptr,
                       at < want.size() ? &want[at] : nullptr, i + 1);
    want.insert(want.begin() + static_cast<std::ptrdiff_t>(at), i);
  }
  check(seq.order() == want, "600 random inserts stay in order");
}

// Also between keys that end in 255, 0 or 1, which other peers may send.
template <typename Digit> void random_keys() {
  using Key = std::vector<Digit>;
  const int digits[] = {0, 1, 2, 127, 128, 254, 255};
  std::mt19937 random(2);
  const auto key = [&] {
    Key out;
    for (size_t n = random() % 4; n > 0; --n)
      out.push_back(static_cast<Digit>(digits[random() % 7]));
    out.push_back(static_cast<Digit>(digits[1 + random() % 6]));
    return out;
  };
  for (int i = 0; i < 20000; ++i) {
    const Key lo = key(), hi = key();
    if (!(lo < hi)) continue;
    const Key between = fractional_key_between(&lo, &hi);
    check(lo < between && between < hi, "a key between two keys");
    check(fractional_key_between<Digit>(nullptr, &hi) < hi, "a key below a key");
    check(lo < fractional_key_between<Digit>(&lo, nullptr), "a key above a key");
  }
}

} // namespace

int main(int argc, char** argv) {
  return run_depth_tests(argc, argv,
                         {{"repeated_prepends", repeated_prepends},
                          {"random_inserts", random_inserts},
                          {"random_keys_byte", random_keys<uint8_t>},
                          {"random_keys_tree", random_keys<int>}});
}
