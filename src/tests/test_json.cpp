// nlohmann/json 3.12.0 单元测试。
// 验证点：Rocket.Chat 典型响应解析（登录成功/失败、频道列表分页）、
// 非法 JSON 抛异常、序列化往返、对未知字段的宽容性。

#include "test_assert.h"

#include <nlohmann/json.hpp>

#include <string>

using nlohmann::json;

namespace
{

/// \brief 登录成功响应（POST /api/v1/login 的典型结构）
void TestParseLoginSuccess()
{
    const char* body = R"({
        "jsonrpc": "2.0",
        "id": 1,
        "result": {
            "status": "success",
            "data": {
                "userId": "abc123",
                "authToken": "tok456",
                "deactivated": false,
                "me": { "_id": "abc123", "username": "tester", "name": "测试用户" }
            },
            "success": true
        }
    })";

    const json j = json::parse(body);
    TEST_ASSERT(j["result"]["status"] == "success");
    TEST_ASSERT(j["result"]["data"]["userId"] == "abc123");
    TEST_ASSERT(j["result"]["data"]["authToken"] == "tok456");
    TEST_ASSERT(j["result"]["data"]["me"]["username"] == "tester");
    TEST_ASSERT(j["result"]["data"]["deactivated"] == false);
}

/// \brief 登录失败响应（REST 风格：status=error）
void TestParseLoginFailure()
{
    const char* body = R"({
        "status": "error",
        "message": "Invalid user name or password.",
        "error": "unauthorized"
    })";

    const json j = json::parse(body);
    TEST_ASSERT(j["status"] == "error");
    TEST_ASSERT(j.contains("message"));
    TEST_ASSERT(j["error"] == "unauthorized");
    TEST_ASSERT(!j.contains("data"));
}

/// \brief 非法 JSON 必须抛出 parse_error（core 层异常边界的基础）
void TestInvalidJsonThrows()
{
    bool threw = false;
    try
    {
        (void)json::parse("{invalid json");
    }
    catch (const json::parse_error&)
    {
        threw = true;
    }
    TEST_ASSERT(threw);
}

/// \brief 序列化往返（含中文字段值）
void TestSerializeRoundTrip()
{
    json j;
    j["roomId"] = "GENERAL";
    j["msg"] = "你好，Rocket.Chat";
    j["attachments"] = json::array();

    const std::string text = j.dump();
    const json back = json::parse(text);

    TEST_ASSERT_EQ(back["roomId"], std::string("GENERAL"));
    TEST_ASSERT_EQ(back["msg"], std::string("你好，Rocket.Chat"));
    TEST_ASSERT(back["attachments"].is_array());
    TEST_ASSERT(back["attachments"].empty());
}

/// \brief channels.list 风格分页响应解析
void TestParseChannelsListPage()
{
    const char* body = R"({
        "total": 2,
        "offset": 0,
        "count": 2,
        "items": [
            { "_id": "ch1", "fname": "general", "treadCount": 3, "alert": true, "unread": 2 },
            { "_id": "ch2", "fname": "random", "alert": false }
        ]
    })";

    const json j = json::parse(body);
    TEST_ASSERT_EQ(static_cast<int>(j["items"].size()), 2);
    TEST_ASSERT(j["items"][0]["fname"] == "general");
    TEST_ASSERT(j["items"][0]["alert"] == true);
    // 缺失字段不崩溃、取值宽容（注意：const json 上用 operator[] 访问
    // 不存在的键会触发 nlohmann 断言，必须用 contains/value 检查）
    TEST_ASSERT(!j["items"][1].contains("unread"));
    TEST_ASSERT(j["items"][1].value("unread", json()).is_null());
}

/// \brief 服务端新增未知字段不影响既有解析
void TestUnknownFieldTolerance()
{
    const json j = json::parse(R"({
        "status": "success",
        "data": { "userId": "x" },
        "futureField": { "a": [1, 2, 3] }
    })");

    TEST_ASSERT(j["data"]["userId"] == "x");
    TEST_ASSERT_EQ(static_cast<int>(j["futureField"]["a"].size()), 3);
    TEST_ASSERT(j["futureField"]["a"][2] == 3);
}

}  // namespace

int RunJsonTests()
{
    const int before = testutil::FailureCount();

    TestParseLoginSuccess();
    TestParseLoginFailure();
    TestInvalidJsonThrows();
    TestSerializeRoundTrip();
    TestParseChannelsListPage();
    TestUnknownFieldTolerance();

    return testutil::FailureCount() - before;
}
