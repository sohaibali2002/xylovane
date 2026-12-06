// Minimal self-registering test harness: no external dependency, deterministic
// ordering, one exit code.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <type_traits>
#include <unistd.h>
#include <vector>

namespace xylovane_test {

struct Case {
  const char* name;
  void (*fn)();
};

inline std::vector<Case>& cases() {
  static std::vector<Case> registry;
  return registry;
}

inline int& checks() {
  static int value = 0;
  return value;
}

inline int& failures() {
  static int value = 0;
  return value;
}

inline bool add_case(const char* name, void (*fn)()) {
  cases().push_back(Case{name, fn});
  return true;
}

inline void report_failure(const char* file, int line, const std::string& message) {
  ++failures();
  std::printf("    FAIL %s:%d  %s\n", file, line, message.c_str());
}

inline std::string display(const std::string& value) { return "\"" + value + "\""; }
inline std::string display(const char* value) {
  return value == nullptr ? "\"<null>\"" : "\"" + std::string(value) + "\"";
}
template <class T>
std::string display(const T& value) {
  if constexpr (std::is_arithmetic_v<T>) {
    return std::to_string(value);
  } else {
    return "<value>";
  }
}

template <class A, class B>
void check_eq(const A& a, const B& b, const char* lhs, const char* rhs, const char* file, int line) {
  ++checks();
  if (!(a == b)) {
    report_failure(file, line,
                   std::string(lhs) + " == " + rhs + " (got " + display(a) + " vs " + display(b) +
                       ")");
  }
}

inline void check_near(double a, double b, double tolerance, const char* lhs, const char* rhs,
                       const char* file, int line) {
  ++checks();
  const double diff = a > b ? a - b : b - a;
  if (!(diff <= tolerance)) {
    report_failure(file, line, std::string(lhs) + " ≈ " + rhs + " (|" + std::to_string(a) + " - " +
                                   std::to_string(b) + "| = " + std::to_string(diff) + ")");
  }
}

inline std::string temp_path(const char* tag) {
  static int counter = 0;
  const char* dir = std::getenv("TMPDIR");
  const std::string base = (dir != nullptr && *dir != '\0') ? dir : "/tmp";
  return base + "/xylovane-test-" + tag + "-" + std::to_string(static_cast<long>(::getpid())) + "-" +
         std::to_string(counter++) + ".xylovane";
}

}  // namespace xylovane_test

#define XYLOVANE_TEST(name)                                        \
  static void name();                                         \
  static const bool xylovane_registered_##name =                   \
      xylovane_test::add_case(#name, &name);                       \
  static void name()

#define XYLOVANE_CHECK(condition)                                                     \
  do {                                                                           \
    ++xylovane_test::checks();                                                        \
    if (!(condition)) {                                                          \
      xylovane_test::report_failure(__FILE__, __LINE__, std::string("CHECK ") + #condition); \
    }                                                                            \
  } while (0)

#define XYLOVANE_CHECK_EQ(a, b)                                                    \
  do {                                                                        \
    xylovane_test::check_eq((a), (b), #a, #b, __FILE__, __LINE__);                 \
  } while (0)

#define XYLOVANE_CHECK_NEAR(a, b, tolerance)                                       \
  do {                                                                        \
    xylovane_test::check_near((a), (b), (tolerance), #a, #b, __FILE__, __LINE__);  \
  } while (0)

#define XYLOVANE_REQUIRE(condition)                                                        \
  do {                                                                                \
    ++xylovane_test::checks();                                                             \
    if (!(condition)) {                                                               \
      xylovane_test::report_failure(__FILE__, __LINE__, std::string("REQUIRE ") + #condition); \
      return;                                                                         \
    }                                                                                 \
  } while (0)
