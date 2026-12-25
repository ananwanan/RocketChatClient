#pragma once

// 轻量单元测试断言宏（零依赖，见 docs/01-开发步骤.md 1.2 第 8 条）。
// 用法：
//   int RunXxxTests() {
//       const int before = testutil::FailureCount();
//       TestSomething();
//       return testutil::FailureCount() - before;
//   }
// main 中汇总 testutil::AssertionCount() / FailureCount()，失败时返回非零退出码。

#include <cstdio>
#include <sstream>
#include <string>

namespace testutil
{

/// \brief 累计断言总数
inline int& AssertionCount()
{
    static int count = 0;
    return count;
}

/// \brief 累计失败断言数
inline int& FailureCount()
{
    static int count = 0;
    return count;
}

/// \brief 记录一次断言结果；失败时打印文件、行号与表达式
inline void Report(bool ok, const char* file, int line, const std::string& expr)
{
    ++AssertionCount();
    if (!ok)
    {
        ++FailureCount();
        std::printf("  [FAIL] %s(%d): %s\n", file, line, expr.c_str());
    }
}

}  // namespace testutil

/// \brief 基本断言：cond 为真则通过
#define TEST_ASSERT(cond) testutil::Report(static_cast<bool>(cond), __FILE__, __LINE__, #cond)

/// \brief 相等断言：失败时打印双方实际值（要求可流入 std::ostream）
#define TEST_ASSERT_EQ(a, b)                                                      \
    do                                                                            \
    {                                                                             \
        auto&& _va = (a);                                                         \
        auto&& _vb = (b);                                                         \
        std::ostringstream _oss;                                                  \
        _oss << #a << " == " << #b << "（实际：" << _va << " vs " << _vb << "）"; \
        testutil::Report(_va == _vb, __FILE__, __LINE__, _oss.str());             \
    } while (false)
