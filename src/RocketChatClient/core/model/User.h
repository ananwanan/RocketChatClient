#pragma once

#include <nlohmann/json.hpp>

#include <string>

/// \brief Rocket.Chat 用户模型（core 层，C1）。
///
/// 从服务器用户对象（_id/username/name/avatarUrl/status 等）宽容解析：
/// 未知字段忽略、缺失或类型不符的字段回落为空串（docs/01-开发步骤.md 风险表：
/// 对 6.x/7.x 字段差异宽容）。B1 的 UserInfo 即本模型的别名。
struct User
{
    std::string userId;       ///< 用户 ID（服务器字段 _id）
    std::string username;     ///< 登录名（服务器字段 username）
    std::string displayName;  ///< 显示名（服务器字段 name；缺失时回退 username）
    std::string avatarUrl;    ///< 头像 URL（服务器字段 avatarUrl；可能为空，F1 落盘缓存）
    std::string status;       ///< 在线状态（服务器字段 status：online/away/busy/offline；可能为空）

    std::string statusText;  ///< 个人签名，与 users.setStatus 的 message 对应

    bool isAdmin = false;  ///< 工作区管理员，来自用户的全局 roles。

    /// \brief 宽容解析服务器用户对象；非对象时返回空用户（各字段为空串）。
    static User FromJson(const nlohmann::json& userJson);
};
