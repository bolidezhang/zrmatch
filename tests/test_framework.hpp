#pragma once

// 极简测试框架：TEST 注册，CHECK / CHECK_EQ 断言，main 统一跑完并汇总。

#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

namespace zrmtest {

struct TestCase {
    const char* name;
    void (*fn)();
};

std::vector<TestCase>& registry();

struct Registrar {
    Registrar(const char* name, void (*fn)());
};

extern int g_checks;
extern int g_failures;

void report_failure(const char* file, int line, const std::string& msg);

// 断言失败时把值打印出来；枚举按整数打印，其它类型打印 "?"。
template <class T>
std::string to_str(const T& v) {
    if constexpr (std::is_enum_v<T>) {
        return std::to_string(static_cast<long long>(v));
    } else if constexpr (std::is_same_v<T, bool>) {
        return v ? "true" : "false";
    } else if constexpr (std::is_integral_v<T>) {
        return std::to_string(v);
    } else {
        return "?";
    }
}

}  // namespace zrmtest

#define TEST(name)                                                        \
    static void zrm_test_##name();                                        \
    static const zrmtest::Registrar zrm_reg_##name(#name, &zrm_test_##name); \
    static void zrm_test_##name()

#define CHECK(cond)                                                       \
    do {                                                                  \
        ++zrmtest::g_checks;                                              \
        if (!(cond)) {                                                    \
            zrmtest::report_failure(__FILE__, __LINE__, #cond);           \
        }                                                                 \
    } while (0)

#define CHECK_EQ(a, b)                                                    \
    do {                                                                  \
        ++zrmtest::g_checks;                                              \
        const auto zrm_va = (a);                                          \
        const auto zrm_vb = (b);                                          \
        if (!(zrm_va == zrm_vb)) {                                        \
            zrmtest::report_failure(                                      \
                __FILE__, __LINE__,                                       \
                std::string(#a " == " #b "  (") + zrmtest::to_str(zrm_va) + \
                    " vs " + zrmtest::to_str(zrm_vb) + ")");              \
        }                                                                 \
    } while (0)
