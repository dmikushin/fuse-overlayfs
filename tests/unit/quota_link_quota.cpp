// Build bridge only: unit_tests is built from tests/unit/*.cpp, and
// tests/unit/quota_test.cpp includes src/quota.cpp (see the reason there).
// Both belong to mainq. tests/unit/CMakeLists.txt not touched.
#define OVL_QUOTA_TESTS
#include "../../src/quota.cpp"
