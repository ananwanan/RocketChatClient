#pragma once

#include <nlohmann/json.hpp>

#include <string>

/// \brief 解析 Rocket.Chat 时间戳字段为 epoch 毫秒（core/model，C1）。
///
/// Rocket.Chat 的 ts 字段存在两种形态（6.x/7.x 版本差异，解析层宽容兼容）：
/// - 数字：epoch 秒（可含小数，如 1704067200.123）；
/// - 字符串：ISO 8601 "YYYY-MM-DDTHH:MM:SS[.mmm]Z"（服务器恒发 UTC 'Z'），
///   或纯数字字符串（与数字形态等价）。
///
/// \param tsJson 服务器 ts 字段值（number / string；其他类型 → 0）。
/// \return epoch 毫秒；无法解析或非正值返回 0（调用方以 0 表示"时间未知"）。
long long ParseRocketTimestampToEpochMs(const nlohmann::json& tsJson);

std::string RocketIsoUtc(long long ms);
