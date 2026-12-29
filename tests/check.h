#pragma once
// Minimal test helper: CHECK keeps going; return check_summary() from main.
#include <cstdio>
inline int g_checks = 0, g_failures = 0;
#define CHECK(cond) do { ++g_checks; if (!(cond)) { ++g_failures; \
    std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_THROWS(expr) do { bool threw_ = false; try { (void)(expr); } \
    catch (const std::exception&) { threw_ = true; } CHECK(threw_ && #expr); } while (0)
inline int check_summary(const char* name) {
    std::printf("%s: %d checks, %d failures\n", name, g_checks, g_failures);
    return g_failures ? 1 : 0;
}
