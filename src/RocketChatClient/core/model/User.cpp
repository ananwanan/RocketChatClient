// User 模型解析实现（接口约定见 User.h）。

#include "core/model/User.h"
#include <algorithm>

namespace
{

/// \brief 宽容取字符串字段；缺失或非字符串时返回空串。
std::string GetStringField(const nlohmann::json& obj, const char* key)
{
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_string())
    {
        return it->get<std::string>();
    }
    return std::string();
}

}  // namespace

User User::FromJson(const nlohmann::json& userJson)
{
    User user;
    if (!userJson.is_object())
    {
        return user;
    }
    user.userId = GetStringField(userJson, "_id");
    user.username = GetStringField(userJson, "username");
    user.displayName = GetStringField(userJson, "name");
    if (user.displayName.empty())
    {
        user.displayName = user.username;  // name 缺失时回退登录名
    }
    user.avatarUrl = GetStringField(userJson, "avatarUrl");
    user.status = GetStringField(userJson, "status");
    user.statusText = GetStringField(userJson, "statusText");
    if (auto roles = userJson.find("roles"); roles != userJson.end() && roles->is_array())
        user.isAdmin = std::find(roles->begin(), roles->end(), "admin") != roles->end();
    return user;
}
