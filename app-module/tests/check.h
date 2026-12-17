#pragma once
// A minimal test harness: TEST(name) { CHECK(...); } and main() { return runAll(); }.
#include <QString>
#include <QVariant>

#include <cstdio>
#include <functional>
#include <vector>

namespace check {
struct Case {
    const char* name;
    std::function<void()> fn;
};
inline std::vector<Case>& cases()
{
    static std::vector<Case> c;
    return c;
}
inline int& failures()
{
    static int f = 0;
    return f;
}
struct Reg {
    Reg(const char* n, std::function<void()> f) { cases().push_back({n, std::move(f)}); }
};
inline int runAll()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    int failedCases = 0;
    for (const Case& c : cases()) {
        const int before = failures();
        c.fn();
        const bool ok = failures() == before;
        if (!ok) ++failedCases;
        std::printf("%s %s\n", ok ? "ok  " : "FAIL", c.name);
    }
    std::printf("\n%zu tests, %zu passed, %d failed (%d failed checks)\n", cases().size(),
                cases().size() - static_cast<size_t>(failedCases), failedCases, failures());
    return failedCases == 0 ? 0 : 1;
}
}  // namespace check

#define CHECK_CAT2(a, b) a##b
#define CHECK_CAT(a, b) CHECK_CAT2(a, b)
#define TEST(name)                                                                       \
    static void CHECK_CAT(test_fn_, __LINE__)();                                         \
    static check::Reg CHECK_CAT(test_reg_, __LINE__)(name, CHECK_CAT(test_fn_, __LINE__)); \
    static void CHECK_CAT(test_fn_, __LINE__)()

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++check::failures();                                                     \
        }                                                                            \
    } while (0)

#define CHECK_EQ(a, b)                                                                          \
    do {                                                                                        \
        const QString _a = QVariant(a).toString(), _b = QVariant(b).toString();                 \
        if (_a != _b) {                                                                         \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n    got:  %s\n    want: %s\n", __FILE__,    \
                         __LINE__, #a, qPrintable(_a), qPrintable(_b));                         \
            ++check::failures();                                                                \
        }                                                                                       \
    } while (0)
