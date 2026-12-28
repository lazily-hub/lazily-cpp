// A scope that ends disposes every member, also when a cleanup throws. The
// caller gets the first error. An AsyncContext that is disposed does the same
// for its effects.
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <lazily/async_context.hpp>
#include <lazily/context.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace lazily;

namespace {

using Strings = std::vector<std::string>;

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

// A source, a computed and one effect for each entry of `errors`. The cleanup
// of an effect throws its entry, unless the entry is empty.
struct Members {
  Context& ctx;
  Source<int> s;
  std::vector<Computed<int>> computeds;
  std::vector<Effect> effects;
  std::vector<int> cleaned;
  int runs = 0;

  Members(Context& cx, TeardownScope& scope, const Strings& errors) : ctx(cx), s(cx.source(0)) {
    scope.source(0);
    computeds.push_back(scope.computed<int>([src = s](Compute& cv) { return cv.get(src); }));
    ctx.get(computeds.back());
    for (size_t i = 0; i < errors.size(); ++i) {
      effects.push_back(scope.effect([this, i, error = errors[i]](Compute& cv) {
        cv.get(s);
        ++runs;
        return CleanupFn([this, i, error] {
          cleaned.push_back(static_cast<int>(i));
          if (!error.empty()) throw std::runtime_error(error);
        });
      }));
    }
  }

  void check_gone(const std::string& name) {
    const int count = static_cast<int>(effects.size());
    std::vector<int> reversed;
    for (int i = count - 1; i >= 0; --i)
      reversed.push_back(i);
    check(cleaned == reversed, name + ": every cleanup ran once, the last effect first");
    for (const auto& effect : effects)
      check(!ctx.is_effect_active(effect), name + ": every effect is disposed");
    check(ctx.dependent_count(s) == 0, name + ": nothing reads the source");
    bool disposed = false;
    try {
      ctx.get(computeds.back());
    } catch (const DisposedError&) {
      disposed = true;
    }
    check(disposed, name + ": the computed is disposed");
    ctx.set(s, 1);
    check(runs == count, name + ": no effect runs again");
  }
};

void one_cleanup_throws() {
  Context ctx;
  auto scope = ctx.scope();
  Members members(ctx, scope, {"", "cleanup", ""});
  check(error_of([&] { scope.end(); }) == "cleanup", "one: end() throws");
  check(scope.empty(), "one: the scope owns nothing");
  check(error_of([&] { scope.end(); }).empty(), "one: a second end() does nothing");
  members.check_gone("one");
}

void several_cleanups_throw() {
  Context ctx;
  auto scope = ctx.scope();
  // The last effect is disposed first.
  Members members(ctx, scope, {"third", "second", "first"});
  check(error_of([&] { scope.end(); }) == "first", "several: end() throws the first error");
  members.check_gone("several");
}

void wait_for(const AsyncContext::EffectHandlePtr& effect) {
  while (effect->value.running.load())
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

void async_context() {
  std::vector<int> cleaned;
  {
    AsyncContext ctx;
    std::vector<AsyncContext::EffectHandlePtr> effects;
    for (int i = 0; i < 4; ++i) {
      effects.push_back(ctx.effect([&cleaned, i] {
        return AsyncContext::EffectCleanup([&cleaned, i] {
          cleaned.push_back(i);
          throw std::runtime_error("cleanup " + std::to_string(i));
        });
      }));
      wait_for(effects.back());
    }
    check(error_of([&] { effects[3]->value.dispose(); }) == "cleanup 3", "async: one effect");
    check(error_of([&] { ctx.dispose(); }) == "cleanup 0", "async: the first error");
    for (const auto& effect : effects)
      check(effect->value.disposed.load(), "async: every effect is disposed");
    // A second dispose() does nothing, and neither does the destructor.
    check(error_of([&] { ctx.dispose(); }).empty(), "async: a second dispose()");
  }
  check(cleaned == std::vector<int>{3, 0, 1, 2}, "async: every cleanup ran once");
}

} // namespace

int main() {
  one_cleanup_throws();
  several_cleanups_throw();
  async_context();
  std::printf("scope_throws: ok\n");
  return 0;
}
