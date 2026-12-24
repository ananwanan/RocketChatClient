// Rocket.Chat 时间戳解析实现（接口约定见 Timestamp.h）。
//
// 实现要点：
// - ISO 8601 → epoch：民用日期 → 天数的换算采用 Howard Hinnant 算法
//   （DaysFromCivil，正确处理闰年，无 DST 概念——UTC 计算）；
// - 数字 ts 的"秒/毫秒"判别用阈值启发式（< 1e11 视为秒；1e11 秒 ≈ 公元 5138 年，
//   Rocket.Chat 的 ts 恒为秒，故该启发式安全）；
// - 全程不抛异常（strtoll 前做位数防护），解析失败统一返回 0。

#include "core/model/Timestamp.h"

#include <cmath>
#include <ctime>
#include <cstdio>
#include <cstdlib>

namespace
{

/// \brief 民用日期（year-month-day）距 Unix 纪元的天数（Howard Hinnant 算法）。
long long DaysFromCivil(int year, int month, int day)
{
    year -= (month <= 2) ? 1 : 0;
    const long long era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(year - era * 400);    // [0, 399]
    const unsigned doy = (153u * (month + (month > 2 ? -3 : 9)) + 2u) / 5u +
                         static_cast<unsigned>(day) - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;   // [0, 146096]
    return era * 146097LL + static_cast<long long>(doe) - 719468LL;
}

/// \brief 从 pos 起提取 len 位十进制数字；越界或非数字返回 false。
bool ExtractDigits(const std::string& text, size_t pos, size_t len, int& out)
{
    if (pos + len > text.size())
    {
        return false;
    }
    int value = 0;
    for (size_t i = 0; i < len; ++i)
    {
        const char c = text[pos + i];
        if (c < '0' || c > '9')
        {
            return false;
        }
        value = value * 10 + (c - '0');
    }
    out = value;
    return true;
}

/// \brief 解析 ISO 8601 时间戳字符串为 epoch 毫秒。
///        支持 "YYYY-MM-DDTHH:MM:SS[.fff][Z|z|±HH[:MM]]"；格式不符返回 0。
long long ParseIso8601ToEpochMs(const std::string& text)
{
    if (text.size() < 19)
    {
        return 0;
    }
    // 固定骨架校验：位置 4/7 为 '-'，10 为 'T'，13/16 为 ':'
    if (text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        text[13] != ':' || text[16] != ':')
    {
        return 0;
    }

    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (!ExtractDigits(text, 0, 4, year) || !ExtractDigits(text, 5, 2, month) ||
        !ExtractDigits(text, 8, 2, day) || !ExtractDigits(text, 11, 2, hour) ||
        !ExtractDigits(text, 14, 2, minute) || !ExtractDigits(text, 17, 2, second))
    {
        return 0;
    }
    // 范围校验（拒绝会自然溢出的值，保持语义明确）
    if (month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || minute > 59 || second > 60)
    {
        return 0;
    }

    // 小数秒：至多取 3 位（超出部分截断，与 JS Date 行为一致），不足补零
    long long millis = 0;
    size_t pos = 19;
    if (pos < text.size() && text[pos] == '.')
    {
        ++pos;
        int frac = 0;
        int fracDigits = 0;
        while (pos < text.size() && fracDigits < 3 &&
               text[pos] >= '0' && text[pos] <= '9')
        {
            frac = frac * 10 + (text[pos] - '0');
            ++pos;
            ++fracDigits;
        }
        while (fracDigits < 3)
        {
            frac *= 10;
            ++fracDigits;
        }
        millis = frac;
        // 跳过剩余小数位（如有）
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
        {
            ++pos;
        }
    }

    // 时区：Z/z（UTC，服务器默认）/ ±HH[:MM] 偏移 / 缺失（视为 UTC）
    long long offsetSeconds = 0;
    if (pos < text.size())
    {
        const char tz = text[pos];
        if (tz == 'Z' || tz == 'z')
        {
            ++pos;
        }
        else if (tz == '+' || tz == '-')
        {
            ++pos;
            int offsetHour = 0;
            int offsetMinute = 0;
            if (ExtractDigits(text, pos, 2, offsetHour))
            {
                pos += 2;
                if (pos < text.size() && text[pos] == ':')
                {
                    ++pos;
                }
                if (ExtractDigits(text, pos, 2, offsetMinute))
                {
                    pos += 2;    // 分钟缺失时 pos 保持原位（尾部校验会拒绝）
                }
            }
            offsetSeconds = static_cast<long long>(offsetHour) * 3600 +
                            static_cast<long long>(offsetMinute) * 60;
            if (tz == '-')
            {
                offsetSeconds = -offsetSeconds;
            }
        }
        else
        {
            return 0;    // 无法识别的时区后缀
        }
    }
    if (pos != text.size())
    {
        return 0;    // 尾部存在多余字符
    }

    const long long days = DaysFromCivil(year, month, day);
    const long long epochSeconds = ((days * 24 + hour) * 60 + minute) * 60 + second;
    return epochSeconds * 1000 + millis - offsetSeconds * 1000;
}

/// \brief 数字 ts → epoch 毫秒：< 1e11 视为 epoch 秒（×1000，四舍五入消除浮点
///        截断误差），否则视为已是毫秒。
long long ParseNumericToEpochMs(double value)
{
    if (!(value > 0.0))
    {
        return 0;    // 非正值与 NaN 一律视为无效
    }
    if (value < 1e11)
    {
        return static_cast<long long>(::llround(value * 1000.0));
    }
    return static_cast<long long>(value);
}

} // namespace

long long ParseRocketTimestampToEpochMs(const nlohmann::json& tsJson)
{
    // Meteor DDP EJSON dates carry milliseconds even when REST returns an ISO string.
    if (tsJson.is_object() && tsJson.contains("$date") && tsJson["$date"].is_number_integer())
        return tsJson["$date"].get<long long>();
    if (tsJson.is_number())
    {
        return ParseNumericToEpochMs(tsJson.get<double>());
    }
    if (tsJson.is_string())
    {
        const std::string text = tsJson.get<std::string>();
        // 纯数字字符串 → 按数字处理（部分版本/字段以字符串承载数字）
        bool allDigits = !text.empty();
        for (const char c : text)
        {
            if (c < '0' || c > '9')
            {
                allDigits = false;
                break;
            }
        }
        if (allDigits)
        {
            if (text.size() > 18)
            {
                return 0;    // 超出任何合理时间戳的位数 → 无效（防 strtoll 溢出）
            }
            return ParseNumericToEpochMs(
                static_cast<double>(::strtoll(text.c_str(), nullptr, 10)));
        }
        return ParseIso8601ToEpochMs(text);
    }
    return 0;
}

std::string RocketIsoUtc(long long ms)
{
    if (ms <= 0) return {};
    const time_t seconds = static_cast<time_t>(ms / 1000);
    tm utc{};
    if (gmtime_s(&utc, &seconds)) return {};
    char out[40]{};
    std::snprintf(out, sizeof(out), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
        utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour,
        utc.tm_min, utc.tm_sec, static_cast<int>(ms % 1000));
    return out;
}
