// CredentialStore 单元测试（里程碑 B2 验收："记住我"凭据入 Credential Manager）。
//
// 每个用例使用独立目标名（进程 ID + 系统滴答 + 递增序号）并在用例结束时删除，
// 绝不触碰真实应用的 "RocketChatClient" 凭据，也不留残留。
// Credential Manager 为 Windows 10+ 内置系统设施，泛型凭据的读写无需提权。

#include "test_assert.h"
#include "core/util/CredentialStore.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>

namespace
{

/// \brief 唯一测试目标名：进程 ID + 系统滴答 + 递增序号，确保跨用例与
///        真实应用凭据均不冲突。
std::string UniqueTarget()
{
    static int seq = 0;
    ++seq;
    return "RocketChatClientTests\\CredStore_" + std::to_string(::GetCurrentProcessId()) +
           "_" + std::to_string(static_cast<unsigned long long>(::GetTickCount64())) +
           "_" + std::to_string(seq);
}

/// \brief RAII 守卫：析构时删除测试目标（Delete 幂等），断言失败也不留残留。
struct TargetGuard
{
    std::string target;
    explicit TargetGuard(const std::string& targetName) : target(targetName) {}
    TargetGuard(const TargetGuard&) = delete;
    TargetGuard& operator=(const TargetGuard&) = delete;
    ~TargetGuard() { CredentialStore::Delete(target); }
};

} // namespace

int RunCredentialStoreTests()
{
    const int before = testutil::FailureCount();

    // 1) 不存在的目标：Read → NotFound（且不修改输出参数）；Exists → false；
    //    Delete 幂等（本就不存在也视为成功）
    {
        TargetGuard guard(UniqueTarget());
        std::string user = "unchanged";
        std::string pass = "unchanged";
        std::string errorMessage;
        TEST_ASSERT(CredentialStore::Read(guard.target, &user, &pass, &errorMessage) ==
                    CredentialReadResult::NotFound);
        TEST_ASSERT(!errorMessage.empty());
        TEST_ASSERT(user == "unchanged");
        TEST_ASSERT(pass == "unchanged");
        TEST_ASSERT(!CredentialStore::Exists(guard.target));
        TEST_ASSERT(CredentialStore::Delete(guard.target));
    }

    // 2) 写入 → Exists/Read 往返（ASCII 用户名与密码）
    {
        TargetGuard guard(UniqueTarget());
        std::string errorMessage;
        TEST_ASSERT(CredentialStore::Write(guard.target, "tester", "secret123", &errorMessage));
        TEST_ASSERT(errorMessage.empty());
        TEST_ASSERT(CredentialStore::Exists(guard.target));

        std::string user;
        std::string pass;
        TEST_ASSERT(CredentialStore::Read(guard.target, &user, &pass) ==
                    CredentialReadResult::Success);
        TEST_ASSERT_EQ(user, std::string("tester"));
        TEST_ASSERT_EQ(pass, std::string("secret123"));
    }

    // 3) 中文与特殊字符往返（引号/反斜杠/换行/emoji；blob 按二进制处理应无损）
    {
        TargetGuard guard(UniqueTarget());
        const std::string user = "测试员·user";
        const std::string pass = "密码\"引号\"\\反斜杠\n换行🔒";
        std::string errorMessage;
        TEST_ASSERT(CredentialStore::Write(guard.target, user, pass, &errorMessage));

        std::string readUser;
        std::string readPass;
        TEST_ASSERT(CredentialStore::Read(guard.target, &readUser, &readPass) ==
                    CredentialReadResult::Success);
        TEST_ASSERT_EQ(readUser, user);
        TEST_ASSERT_EQ(readPass, pass);
    }

    // 4) 覆盖写入：同名目标再次写入 → 读回新值
    {
        TargetGuard guard(UniqueTarget());
        std::string errorMessage;
        TEST_ASSERT(CredentialStore::Write(guard.target, "old", "oldpass", &errorMessage));
        TEST_ASSERT(CredentialStore::Write(guard.target, "new", "newpass", &errorMessage));

        std::string user;
        std::string pass;
        TEST_ASSERT(CredentialStore::Read(guard.target, &user, &pass) ==
                    CredentialReadResult::Success);
        TEST_ASSERT_EQ(user, std::string("new"));
        TEST_ASSERT_EQ(pass, std::string("newpass"));
    }

    // 5) 删除 → 不存在；再次删除仍成功（幂等）
    {
        TargetGuard guard(UniqueTarget());
        std::string errorMessage;
        TEST_ASSERT(CredentialStore::Write(guard.target, "tester", "secret", &errorMessage));
        TEST_ASSERT(CredentialStore::Delete(guard.target, &errorMessage));
        TEST_ASSERT(!CredentialStore::Exists(guard.target));
        TEST_ASSERT(CredentialStore::Delete(guard.target));
    }

    // 6) 长密码（2048 字符，距 blob 上限仍有充分余量）往返
    {
        TargetGuard guard(UniqueTarget());
        const std::string longPass(2048, 'x');
        std::string errorMessage;
        TEST_ASSERT(CredentialStore::Write(guard.target, "tester", longPass, &errorMessage));

        std::string pass;
        TEST_ASSERT(CredentialStore::Read(guard.target, nullptr, &pass) ==
                    CredentialReadResult::Success);
        TEST_ASSERT(pass.size() == longPass.size());
        TEST_ASSERT(pass == longPass);
    }

    // 6b) blob 大小上限边界：MAX_BLOB_BYTES 可写；超出 1 字节入口拒绝（明确提示，
    //     而非透传 CredMan 的 ERROR_BAD_DATA/1783）
    {
        TargetGuard guard(UniqueTarget());
        std::string errorMessage;
        const std::string atLimit(CredentialStore::MAX_BLOB_BYTES, 'y');
        TEST_ASSERT(CredentialStore::Write(guard.target, "tester", atLimit, &errorMessage));
        std::string pass;
        TEST_ASSERT(CredentialStore::Read(guard.target, nullptr, &pass) ==
                    CredentialReadResult::Success);
        TEST_ASSERT(pass == atLimit);

        const std::string overLimit(CredentialStore::MAX_BLOB_BYTES + 1, 'z');
        TEST_ASSERT(!CredentialStore::Write(guard.target, "tester", overLimit, &errorMessage));
        TEST_ASSERT(errorMessage.find("密码过长") != std::string::npos);
    }

    // 7) 空用户名（密码非空）与空密码（用户名非空）往返
    {
        TargetGuard guard(UniqueTarget());
        std::string errorMessage;
        TEST_ASSERT(CredentialStore::Write(guard.target, "", "pass-only", &errorMessage));
        std::string user = "unset";
        std::string pass;
        TEST_ASSERT(CredentialStore::Read(guard.target, &user, &pass) ==
                    CredentialReadResult::Success);
        TEST_ASSERT(user.empty());
        TEST_ASSERT_EQ(pass, std::string("pass-only"));

        TEST_ASSERT(CredentialStore::Write(guard.target, "user-only", "", &errorMessage));
        TEST_ASSERT(CredentialStore::Read(guard.target, &user, &pass) ==
                    CredentialReadResult::Success);
        TEST_ASSERT_EQ(user, std::string("user-only"));
        TEST_ASSERT(pass.empty());
    }

    // 8) 空目标名：Write/Delete → false + 原因；Read → Error
    {
        std::string errorMessage;
        TEST_ASSERT(!CredentialStore::Write("", "user", "pass", &errorMessage));
        TEST_ASSERT(!errorMessage.empty());
        TEST_ASSERT(!CredentialStore::Delete("", &errorMessage));
        TEST_ASSERT(!errorMessage.empty());
        TEST_ASSERT(CredentialStore::Read("", nullptr, nullptr, &errorMessage) ==
                    CredentialReadResult::Error);
        TEST_ASSERT(!CredentialStore::Exists(""));
    }

    // 9) DescribeError：已知错误码含系统文案与错误码数值；0 为"未知错误"
    {
        const std::string notFound = CredentialStore::DescribeError(ERROR_NOT_FOUND);
        TEST_ASSERT(!notFound.empty());
        TEST_ASSERT(notFound.find(std::to_string(ERROR_NOT_FOUND)) != std::string::npos);
        TEST_ASSERT_EQ(CredentialStore::DescribeError(0), std::string("未知错误"));
    }

    return testutil::FailureCount() - before;
}