#include <cstdio>

#include "test_framework.hpp"

int main() {
  std::printf("xylovane verification · %zu cases\n", xylovane_test::cases().size());
  int failed_cases = 0;
  for (const xylovane_test::Case& test : xylovane_test::cases()) {
    const int before = xylovane_test::failures();
    test.fn();
    const bool passed = xylovane_test::failures() == before;
    if (!passed) ++failed_cases;
    std::printf("%s  %s\n", passed ? "PASS" : "FAIL", test.name);
  }
  std::printf("\n%d checks · %d failed cases · %d failed checks\n", xylovane_test::checks(), failed_cases,
              xylovane_test::failures());
  return xylovane_test::failures() == 0 ? 0 : 1;
}
