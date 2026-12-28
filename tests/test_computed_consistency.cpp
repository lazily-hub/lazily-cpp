// A computed must equal a plain recomputation after every write, whatever its
// dependencies did to each other while they were refreshed. Refreshing one
// dependency can also refresh another one, which is then found clean although
// its value has changed. An effect runs once for a write that changes something
// it reads, and not at all for any other write.
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <lazily/async_context.hpp>
#include <lazily/context.hpp>
#include <lazily/thread_safe.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace lazily;

namespace {

void check(bool ok, const std::string& what) {
  if (ok) return;
  std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  std::exit(1);
}

// A DAG of computeds over sources. Node i reads the nodes in reads[i], all of
// them before i, in that order. The first `sources` nodes are the sources.
struct Graph {
  size_t sources = 1;
  std::vector<std::vector<size_t>> reads;
  std::vector<int> modulus;

  std::vector<int> values(const std::vector<int>& inputs) const {
    std::vector<int> out = inputs;
    for (size_t i = sources; i < reads.size(); ++i) {
      int sum = 0;
      for (size_t r : reads[i])
        sum += out[r];
      out.push_back(sum % modulus[i]);
    }
    return out;
  }
};

Graph random_graph(std::mt19937& rng) {
  Graph g;
  g.sources = 1 + rng() % 3;
  const size_t n = g.sources + 3 + rng() % 6;
  for (size_t i = 0; i < n; ++i) {
    std::vector<size_t> reads;
    if (i >= g.sources) {
      for (size_t r = 0; r < i; ++r)
        reads.push_back(r);
      std::shuffle(reads.begin(), reads.end(), rng);
      reads.resize(1 + rng() % std::min<size_t>(i, 3));
    }
    g.reads.push_back(std::move(reads));
    g.modulus.push_back(static_cast<int>(2 + rng() % 3));
  }
  return g;
}

// A Graph on one kind of context. Cx is Context or a thread-safe context.
template <typename Cx> struct Kernel {
  Cx ctx;
  std::vector<Source<int>> sources;
  std::vector<Computed<int>> nodes; // the entries of sources are unused
  // Told about every value that a compute function reads.
  std::function<void(size_t, int)> observed;

  explicit Kernel(const Graph& g) {
    for (size_t i = 0; i < g.reads.size(); ++i) {
      if (i < g.sources) {
        sources.push_back(ctx.source(0));
        nodes.emplace_back();
        continue;
      }
      nodes.push_back(ctx.template computed<int>(
          [this, reads = g.reads[i], modulus = g.modulus[i]](Compute& cv) {
            int sum = 0;
            for (size_t r : reads)
              sum += track(cv, r);
            return sum % modulus;
          }));
    }
  }
  int track(Compute& cv, size_t node) {
    const int value = node < sources.size() ? cv.get(sources[node]) : cv.get(nodes[node]);
    if (observed) observed(node, value);
    return value;
  }
  int read(size_t node) {
    return node < sources.size() ? ctx.get(sources[node]) : ctx.get(nodes[node]);
  }
  void watch(std::vector<size_t> watched, std::function<void(std::vector<int>)> seen) {
    ctx.effect_void([this, watched, seen](Compute& cv) {
      std::vector<int> values;
      for (size_t node : watched)
        values.push_back(track(cv, node));
      seen(std::move(values));
    });
  }
};

// s; parity = s % 2; sum = (parity + s) % 2; both reads sum, then parity.
template <typename Cx> void dependency_refreshed_by_another_one(const std::string& name) {
  const Graph g{1, {{}, {0}, {1, 0}, {2, 1}}, {0, 2, 2, 1000}};
  {
    Kernel<Cx> k(g);
    check(k.read(3) == 0, name + ": both at first");
    k.ctx.set(k.sources[0], 3);
    check(k.read(3) == 1, name + ": both after a write");
  }
  Kernel<Cx> k(g);
  using Seen = std::vector<std::vector<int>>;
  Seen both, parts;
  k.watch({3}, [&](std::vector<int> values) { both.push_back(std::move(values)); });
  k.watch({2, 1}, [&](std::vector<int> values) { parts.push_back(std::move(values)); });
  k.ctx.set(k.sources[0], 3);
  check(both == Seen{{0}, {1}}, name + ": effect on both");
  check(parts == Seen{{0, 0}, {0, 1}}, name + ": effect on sum and parity");
}

// Reading a computed that is out of date refreshes it. That is not a change for
// the effect that reads it.
template <typename Cx> void effect_runs_once(const std::string& name) {
  Cx ctx;
  auto s = ctx.source(1);
  auto twice = ctx.template computed<int>([s](Compute& cv) { return cv.get(s) * 2; });
  auto four = ctx.template computed<int>([twice](Compute& cv) { return cv.get(twice) * 2; });
  std::vector<int> seen;
  ctx.effect_void([&](Compute& cv) { seen.push_back(cv.get(s) + cv.get(four)); });
  ctx.set(s, 2);
  check(seen == std::vector<int>{5, 10}, name + ": effect on a source and a computed");

  std::vector<int> shared;
  ctx.effect_void([&](Compute& cv) { shared.push_back(cv.get(s) + *cv.get_rc(four)); });
  ctx.batch([&](auto&) {
    ctx.set(s, 3);
    ctx.set(s, 4);
  });
  check(seen == std::vector<int>{5, 10, 20}, name + ": effect in a batch");
  check(shared == std::vector<int>{10, 20}, name + ": effect with get_rc");

  // An effect that writes what it has read still runs again.
  auto n = ctx.source(0);
  auto next = ctx.template computed<int>([n](Compute& cv) { return cv.get(n) + 1; });
  std::vector<int> steps;
  ctx.effect_void([&](Compute& cv) {
    const int value = cv.get(next);
    steps.push_back(value);
    if (value % 3 != 0) cv.set(n, value);
  });
  check(steps == std::vector<int>{1, 2, 3}, name + ": effect that writes, at first");
  ctx.set(n, 3);
  check(steps == std::vector<int>{1, 2, 3, 4, 5, 6}, name + ": effect that writes");

  // A computed that throws keeps its readers subscribed.
  auto checked = ctx.template computed<int>([s](Compute& cv) {
    const int value = cv.get(s);
    if (value < 0) throw std::runtime_error("negative");
    return value;
  });
  ctx.set(s, -1);
  std::vector<int> caught;
  ctx.effect_void([&](Compute& cv) {
    try {
      caught.push_back(cv.get(checked));
    } catch (const std::runtime_error&) {
      caught.push_back(-1);
    }
  });
  // The first value a computed gets is not a change.
  ctx.set(s, 5);
  ctx.set(s, 6);
  check(caught == std::vector<int>{-1, 6}, name + ": effect on a computed that threw");
}

template <typename Cx> void random_graphs(const std::string& name, bool effect) {
  for (unsigned seed = 0; seed < 2000; ++seed) {
    std::mt19937 rng(seed);
    const std::string at =
        name + (effect ? " with an effect" : "") + ", seed " + std::to_string(seed);
    const Graph g = random_graph(rng);
    Kernel<Cx> k(g);
    std::vector<int> inputs(g.sources, 0);
    // A compute function never runs on a mix of old and new values.
    k.observed = [&](size_t node, int value) {
      check(value == g.values(inputs)[node], at + ": a computed ran on a stale value");
    };
    std::vector<size_t> watched;
    std::vector<int> seen;
    int runs = 0;
    if (effect) {
      for (size_t i = 1 + rng() % 3; i > 0; --i)
        watched.push_back(rng() % g.reads.size());
      k.watch(watched, [&](std::vector<int> values) {
        seen = std::move(values);
        ++runs;
      });
    }
    for (int step = 0; step < 8; ++step) {
      const size_t source = rng() % g.sources;
      inputs[source] = static_cast<int>(rng() % 6);
      const auto before = seen;
      runs = 0;
      k.ctx.set(k.sources[source], inputs[source]);
      const auto values = g.values(inputs);
      for (size_t i = 0; i < watched.size(); ++i)
        check(seen[i] == values[watched[i]], at + ": the effect saw a stale value");
      check(runs == (seen == before ? 0 : 1),
            at + ": the effect ran " + std::to_string(runs) + " times for one write");
      for (size_t reads = rng() % 3; reads > 0; --reads) {
        const size_t node = rng() % g.reads.size();
        check(k.read(node) == values[node], at + ": stale value");
      }
    }
  }
}

// Reading through the context registers no edge for the reader, but the node
// that is read must still depend on what it reads itself.
template <typename Cx> void untracked_first_read(const std::string& name) {
  const Graph g{1, {{}, {0}, {1}}, {0, 100, 100}};
  for (bool inside_another : {false, true}) {
    Kernel<Cx> k(g);
    if (inside_another) {
      auto outer = k.ctx.template computed<int>(
          [&k](Compute& cv) { return cv.untracked().get(k.nodes[2]); });
      check(k.ctx.get(outer) == 0, name + ": outer");
    }
    for (int want = 0; want < 4; ++want) {
      k.ctx.set(k.sources[0], want);
      check(k.read(2) == want, name + ": value after an untracked first read");
    }
  }
}

template <typename Cx> void run(const std::string& name) {
  dependency_refreshed_by_another_one<Cx>(name);
  effect_runs_once<Cx>(name);
  random_graphs<Cx>(name, false);
  random_graphs<Cx>(name, true);
  untracked_first_read<Cx>(name);
}

// An async computed keeps no edges: every get_async() computes again.
void async_context() {
  AsyncContext ctx;
  auto s = ctx.source(0);
  auto parity = ctx.computed<int>([&] { return s.get() % 2; });
  auto sum = ctx.computed<int>([&] { return (parity.get_async().get() + s.get()) % 2; });
  auto both =
      ctx.computed<int>([&] { return sum.get_async().get() * 10 + parity.get_async().get(); });
  check(both.get_async().get() == 0, "AsyncContext: both at first");
  s.set(3);
  check(both.get_async().get() == 1, "AsyncContext: both after a write");
}

} // namespace

int main() {
  run<Context>("Context");
  run<ThreadSafeContext>("ThreadSafeContext");
  run<RwThreadSafeContext>("RwThreadSafeContext");
  run<ScalableThreadSafeContext>("ScalableThreadSafeContext");
  async_context();
  std::puts("computed consistency: ok");
}
