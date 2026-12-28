// An exception that leaves an effect also leaves the write that ran it. After
// that the context works as before: the effect that threw, the effects that were
// waiting behind it and all other effects run again for later writes.
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <lazily/async_context.hpp>
#include <lazily/context.hpp>
#include <lazily/thread_safe.hpp>

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

using namespace lazily;

namespace {

using Values = std::vector<int>;

void check(bool ok, const std::string& what) {
  if (ok) return;
  std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  std::exit(1);
}

// The message of the exception that leaves `run`, or "" when none does.
template <typename F> std::string error_of(F&& run) {
  try {
    run();
  } catch (const std::runtime_error& e) {
    return e.what();
  }
  return "";
}

// The source, or an error when it is negative.
template <typename Cx> Computed<int> checked(Cx& ctx, Source<int> s) {
  return ctx.template computed<int>([s](Compute& cv) {
    const int value = cv.get(s);
    if (value < 0) throw std::runtime_error("computed");
    return value;
  });
}

template <typename Cx> void one_effect(const std::string& name) {
  Cx ctx;
  auto s = ctx.source(0);
  int runs = 0;
  ctx.effect_void([&](Compute& cv) {
    ++runs;
    if (cv.get(s) == 1) throw std::runtime_error("effect");
  });
  check(error_of([&] { ctx.set(s, 1); }) == "effect", name + ": the write throws");
  ctx.set(s, 2);
  ctx.set(s, 3);
  check(runs == 4, name + ": one effect ran " + std::to_string(runs) + " times, not 4");
}

template <typename Cx> void several_effects(const std::string& name) {
  Cx ctx;
  auto s = ctx.source(0);
  auto other = ctx.source(0);
  auto doubled = ctx.template computed<int>([s](Compute& cv) { return cv.get(s) * 2; });
  Values before, after, unrelated;
  ctx.effect_void([&](Compute& cv) { before.push_back(cv.get(doubled)); });
  ctx.effect_void([&](Compute& cv) {
    if (cv.get(s) == 1) throw std::runtime_error("effect");
  });
  ctx.effect_void([&](Compute& cv) { after.push_back(cv.get(doubled)); });
  ctx.effect_void([&](Compute& cv) { unrelated.push_back(cv.get(other)); });

  check(error_of([&] { ctx.set(s, 1); }) == "effect", name + ": the write throws");
  ctx.set(other, 1);
  check(unrelated == Values{0, 1}, name + ": an effect on another source");
  // Which of them ran before the one that threw is not part of the contract.
  check(before == Values{0, 2} && after == Values{0, 2}, name + ": the waiting effects ran");
  ctx.set(s, 2);
  check(before == Values{0, 2, 4} && after == Values{0, 2, 4}, name + ": all effects run again");
}

// The effects that wait read a computed that is already out of date, so the next
// write has nothing new to tell them.
template <typename Cx> void waiting_effects_run_on_the_same_source(const std::string& name) {
  Cx ctx;
  auto s = ctx.source(0);
  auto doubled = ctx.template computed<int>([s](Compute& cv) { return cv.get(s) * 2; });
  Values first, second;
  bool armed = true;
  for (Values* seen : {&first, &second}) {
    ctx.effect_void([&, seen](Compute& cv) {
      const int value = cv.get(doubled);
      if (value == 2 && armed) {
        armed = false;
        throw std::runtime_error("effect");
      }
      seen->push_back(value);
    });
  }
  check(error_of([&] { ctx.set(s, 1); }) == "effect", name + ": the write throws");
  ctx.set(s, 2);
  check(first.back() == 4 && second.back() == 4, name + ": effects that share a computed");
}

template <typename Cx> void in_a_batch(const std::string& name) {
  Cx ctx;
  auto s = ctx.source(0);
  auto t = ctx.source(0);
  Values seen;
  ctx.effect_void([&](Compute& cv) {
    seen.push_back(cv.get(s) + cv.get(t));
    if (seen.back() == 2) throw std::runtime_error("effect");
  });
  const auto both = [&](int value) {
    return ctx.batch([&](auto&) {
      ctx.set(s, value);
      ctx.set(t, value);
      return std::make_unique<int>(value);
    });
  };
  check(error_of([&] { both(1); }) == "effect", name + ": the batch throws");
  check(!ctx.is_batching(), name + ": the batch has ended");
  check(*both(2) == 2, name + ": the result of a batch");
  check(seen == Values{0, 2, 4}, name + ": after a batch that threw");

  // The writes of a batch whose body throws still count, and its error wins.
  check(error_of([&] {
          ctx.batch([&](auto&) {
            ctx.set(s, 0);
            ctx.set(t, 2);
            throw std::runtime_error("body");
          });
        }) == "body",
        name + ": the error of the body");
  check(!ctx.is_batching(), name + ": the batch with the throwing body has ended");
  ctx.set(s, 3);
  check(seen == Values{0, 2, 4, 2, 5}, name + ": after a batch whose body threw");
}

template <typename Cx> void computed_that_throws(const std::string& name) {
  Cx ctx;
  auto s = ctx.source(0);
  auto t = ctx.source(0);
  auto value = checked(ctx, s);
  auto next = ctx.template computed<int>([value](Compute& cv) { return cv.get(value) + 1; });
  auto twice = ctx.template computed<int>([t](Compute& cv) { return cv.get(t) * 2; });
  Values seen, sum;
  ctx.effect_void([&](Compute& cv) { seen.push_back(cv.get(next)); });
  ctx.effect_void([&](Compute& cv) {
    sum.push_back(cv.get(s) < 0 ? cv.get(twice) : cv.get(value) + cv.get(twice));
  });
  const auto both = [&](int a, int b) {
    ctx.batch([&](auto&) {
      ctx.set(s, a);
      ctx.set(t, b);
    });
  };
  check(error_of([&] { both(-1, 1); }) == "computed", name + ": a computed throws");
  check(!ctx.is_set(value), name + ": a computed that threw has no current value");
  // Throws again, or runs what was waiting. Either way nothing goes silent.
  (void)error_of([&] { ctx.set(t, 2); });
  (void)error_of([&] { ctx.set(t, 3); });
  check(sum.back() == 6, name + ": the effect that does not read the error");
  check(error_of([&] { ctx.set(s, -2); }) == "computed", name + ": a computed throws again");
  ctx.set(s, 5);
  check(seen.back() == 6 && sum.back() == 11, name + ": effects on a computed that threw");
  ctx.set(s, 6);
  check(seen.back() == 7 && sum.back() == 12, name + ": and for the next write");
}

// The second dependency of the effect was not looked at, because the first threw.
template <typename Cx> void dependency_after_the_error(const std::string& name) {
  Cx ctx;
  auto s = ctx.source(0);
  auto t = ctx.source(0);
  auto value = checked(ctx, s);
  auto twice = ctx.template computed<int>([t](Compute& cv) { return cv.get(t) * 2; });
  auto more = ctx.template computed<int>([twice](Compute& cv) { return cv.get(twice) + 1; });
  int runs = 0;
  ctx.effect_void([&](Compute& cv) {
    ++runs;
    (void)cv.get(value);
    (void)cv.get(more);
  });
  const auto write = [&] {
    ctx.batch([&](auto&) {
      ctx.set(s, -1);
      ctx.set(t, 1);
    });
  };
  check(error_of(write) == "computed", name + ": the first dependency throws");
  runs = 0;
  check(error_of([&] { ctx.set(t, 2); }) == "computed" && runs == 1,
        name + ": the second dependency still reaches the effect");
}

template <typename Cx> void first_run(const std::string& name) {
  Cx ctx;
  auto s = ctx.source(-1);
  auto value = checked(ctx, s);
  Values seen;
  check(error_of([&] { ctx.effect_void([&](Compute& cv) { seen.push_back(cv.get(value)); }); }) ==
            "computed",
        name + ": the first run throws");
  ctx.set(s, 5);
  ctx.set(s, 6);
  check(seen == Values{5, 6}, name + ": after a first run that threw");
}

template <typename Cx> void cleanup_that_throws(const std::string& name) {
  Cx ctx;
  auto s = ctx.source(0);
  Values seen;
  int cleanups = 0;
  ctx.effect([&](Compute& cv) {
    const int value = cv.get(s);
    seen.push_back(value);
    return [&cleanups, value] {
      ++cleanups;
      if (value == 0) throw std::runtime_error("cleanup");
    };
  });
  check(error_of([&] { ctx.set(s, 1); }) == "cleanup", name + ": the cleanup throws");
  ctx.set(s, 2);
  ctx.set(s, 3);
  check(seen == Values{0, 2, 3}, name + ": after a cleanup that threw");
  check(cleanups == 2, name + ": every cleanup ran once");
}

// An effect that disposes itself and throws leaves nothing behind.
template <typename Cx> void disposed_while_it_throws(const std::string& name) {
  Cx ctx;
  auto s = ctx.source(0);
  Effect self;
  int runs = 0;
  self = ctx.effect_void([&](Compute& cv) {
    ++runs;
    if (cv.get(s) == 0) return;
    cv.dispose_effect(self);
    throw std::runtime_error("effect");
  });
  check(error_of([&] { ctx.set(s, 1); }) == "effect", name + ": the write throws");
  Values seen;
  ctx.effect_void([&](Compute& cv) { seen.push_back(cv.get(s)); });
  ctx.set(s, 2);
  check(runs == 2 && seen == Values{1, 2}, name + ": an effect that disposed itself");
}

// An eager computed is kept up to date by an effect.
void eager_computed(Context& ctx, const std::string& name) {
  auto s = ctx.source(-1);
  int computes = 0;
  auto value = ctx.computed<int>([&computes, s](Compute& cv) {
    ++computes;
    if (cv.get(s) < 0) throw std::runtime_error("computed");
    return cv.get(s);
  });
  check(error_of([&] { value.eager(ctx); }) == "computed", name + ": eager throws");
  check(value.is_eager(ctx), name + ": it is eager");
  ctx.set(s, 1);
  check(ctx.is_set(value), name + ": an eager computed is up to date after an error");
  check(error_of([&] { ctx.set(s, -1); }) == "computed", name + ": the write throws");
  ctx.set(s, 2);
  check(ctx.is_set(value) && ctx.get(value) == 2, name + ": and after the next error");
  value.lazy(ctx);
  computes = 0;
  ctx.set(s, 3);
  check(computes == 0, name + ": no effect is left when it is lazy again");
}

// Computeds over two sources that read what comes before them and throw for some
// values. After a write that does not throw, every
// effect has seen what a plain computation gives, unless that is an error.
template <typename Cx> void random_graphs(const std::string& name) {
  constexpr size_t kSources = 2;
  int errors = 0;
  for (unsigned seed = 0; seed < 200; ++seed) {
    std::mt19937 rng(seed);
    std::vector<std::vector<size_t>> reads(kSources + 3 + rng() % 5);
    for (size_t i = kSources; i < reads.size(); ++i)
      for (size_t n = 1 + rng() % 3; n > 0; --n)
        reads[i].push_back(rng() % i);
    const auto compute = [](const std::vector<size_t>& from, auto&& get) {
      int sum = 0;
      for (size_t r : from) {
        sum += get(r);
        if (sum % 7 == 4) throw std::runtime_error("computed");
      }
      return sum % 11;
    };

    Cx ctx;
    std::vector<Source<int>> sources;
    std::vector<Computed<int>> nodes(kSources);
    std::vector<int> inputs(kSources, 0);
    for (size_t i = 0; i < kSources; ++i)
      sources.push_back(ctx.source(0));
    const auto get = [&](Compute& cv, size_t r) {
      return r < kSources ? cv.get(sources[r]) : cv.get(nodes[r]);
    };
    for (size_t i = kSources; i < reads.size(); ++i)
      nodes.push_back(ctx.template computed<int>(
          [&, i](Compute& cv) { return compute(reads[i], [&](size_t r) { return get(cv, r); }); }));
    std::function<int(size_t)> plain = [&](size_t node) {
      return node < kSources ? inputs[node] : compute(reads[node], plain);
    };

    std::vector<int> seen(reads.size(), -1);
    for (size_t i = kSources; i < reads.size(); ++i)
      if (rng() % 2) ctx.effect_void([&, i](Compute& cv) { seen[i] = get(cv, i); });
    for (int step = 0; step < 20; ++step) {
      const size_t source = rng() % kSources;
      const int value = (inputs[source] + 1 + static_cast<int>(rng() % 8)) % 9;
      inputs[source] = value;
      if (!error_of([&] { ctx.set(sources[source], value); }).empty()) {
        ++errors;
        continue;
      }
      for (size_t i = kSources; i < reads.size(); ++i) {
        int want = 0;
        if (seen[i] < 0 || !error_of([&] { want = plain(i); }).empty()) continue;
        check(seen[i] == want, name + ", seed " + std::to_string(seed) + ", step " +
                                   std::to_string(step) + ": an effect missed a write");
      }
    }
  }
  check(errors > 100, name + ": the random graphs throw");
}

template <typename Cx> void run(const std::string& name) {
  one_effect<Cx>(name);
  several_effects<Cx>(name);
  waiting_effects_run_on_the_same_source<Cx>(name);
  in_a_batch<Cx>(name);
  computed_that_throws<Cx>(name);
  dependency_after_the_error<Cx>(name);
  first_run<Cx>(name);
  cleanup_that_throws<Cx>(name);
  disposed_while_it_throws<Cx>(name);
  random_graphs<Cx>(name);
  Cx ctx;
  if constexpr (std::is_same_v<Cx, Context>)
    eager_computed(ctx, name);
  else
    eager_computed(ctx.context(), name);
}

void async_context() {
  AsyncContext ctx;
  auto s = ctx.source(0);
  int runs = 0;
  ctx.context().effect_void([&, cell = s.cell](Compute& cv) {
    ++runs;
    if (cv.get(cell) == 1) throw std::runtime_error("effect");
  });
  check(error_of([&] { ctx.batch([&] { s.set(1); }); }) == "effect",
        "AsyncContext: the batch throws");
  s.set(2);
  ctx.batch([&] { s.set(3); });
  check(runs == 4, "AsyncContext: one effect");
}

} // namespace

int main() {
  run<Context>("Context");
  run<ThreadSafeContext>("ThreadSafeContext");
  run<RwThreadSafeContext>("RwThreadSafeContext");
  run<ScalableThreadSafeContext>("ScalableThreadSafeContext");
  async_context();
  std::puts("effect throws: ok");
}
