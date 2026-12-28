// Shared by the *_depth tests.
//
// Every walk whose depth follows a frame or a document uses an explicit stack,
// so depth is limited by memory. run_depth_tests() lowers the stack limit and
// starts the program again, so a walk that calls itself once per level crashes
// at a depth that is cheap to build.
#ifndef LAZILY_TEST_DEPTH_SUPPORT_HPP
#define LAZILY_TEST_DEPTH_SUPPORT_HPP

#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <utility>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/resource.h>
#include <unistd.h>
#define LAZILY_TEST_LIMITS_STACK 1
#endif

constexpr int kDepth = 50000;

inline void check(bool ok, const std::string& what) {
  if (ok) return;
  std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  std::exit(1);
}

// The message of the std::runtime_error that f throws, or nothing.
template <typename F> std::string refusal(F&& f) {
  try {
    f();
  } catch (const std::runtime_error& e) {
    return e.what();
  }
  return "";
}

inline int run_depth_tests(int argc, char** argv,
                           std::initializer_list<std::pair<const char*, void (*)()>> tests) {
#ifdef LAZILY_TEST_LIMITS_STACK
  if (argc == 1) {
    // The limit takes effect in a new process image.
    rlimit limit{};
    check(getrlimit(RLIMIT_STACK, &limit) == 0, "getrlimit");
    limit.rlim_cur = 512 * 1024;
    check(setrlimit(RLIMIT_STACK, &limit) == 0, "setrlimit");
    char again[] = "limited";
    char* args[] = {argv[0], again, nullptr};
    execv(argv[0], args);
    check(false, "execv");
  }
#else
  (void)argc;
  (void)argv;
#endif
  for (const auto& [name, test] : tests) {
    test();
    std::printf("PASS %s\n", name);
    std::fflush(stdout);
  }
  return 0;
}

#endif // LAZILY_TEST_DEPTH_SUPPORT_HPP
