// Message 模型解析实现（接口约定见 Message.h）。

#include "core/model/Message.h"

#include "core/model/Timestamp.h"
#include <algorithm>
#include <cctype>
#include <string_view>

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

Message Message::FromJson(const nlohmann::json& messageJson)
{
    Message message;
    if (!messageJson.is_object())
    {
        return message;
    }

    message.messageId = GetStringField(messageJson, "_id");
    message.roomId = GetStringField(messageJson, "rid");
    message.text = GetStringField(messageJson, "msg");

    // 时间戳：数字/ISO 字符串均支持（见 Timestamp.h）；保留原始值（字符串形式）
    const auto tsIt = messageJson.find("ts");
    if (tsIt != messageJson.end())
    {
        message.timestampMs = ParseRocketTimestampToEpochMs(*tsIt);
        message.timestampSec = message.timestampMs / 1000;
        if (tsIt->is_string())
        {
            message.rawTimestamp = tsIt->get<std::string>();
        }
        else if (tsIt->is_number_integer())
        {
            message.rawTimestamp = std::to_string(tsIt->get<long long>());
        }
        else if (tsIt->is_number())
        {
            message.rawTimestamp = tsIt->dump();
        }
    }

    // 发送者（缺失/null/无 _id → 系统消息启发式）
    const auto userIt = messageJson.find("u");
    if (userIt != messageJson.end())
    {
        message.sender = User::FromJson(*userIt);
    }
    message.isSystem = message.sender.userId.empty();

    // 已编辑：editedAt 存在且非空（字符串或对象形态，版本差异宽容）
    const auto editedIt = messageJson.find("editedAt");
    if (editedIt != messageJson.end())
    {
        if (editedIt->is_string())
        {
            message.isEdited = !editedIt->get<std::string>().empty();
        }
        else if (editedIt->is_object())
        {
            message.isEdited = !editedIt->empty();
        }
    }

    // 回复数（仅统计数组长度；回复内容渲染属 F3）
    const auto repliesIt = messageJson.find("replies");
    if (repliesIt != messageJson.end() && repliesIt->is_array())
    {
        message.replyCount = static_cast<int>(repliesIt->size());
    }
    message.threadId = GetStringField(messageJson, "tmid");
    if (messageJson.contains("_updatedAt"))
        message.updatedMs = ParseRocketTimestampToEpochMs(messageJson["_updatedAt"]);
    if (message.updatedMs <= 0)
        message.updatedMs = message.timestampMs;
    if (messageJson.contains("tcount") && messageJson["tcount"].is_number_integer())
        message.replyCount = messageJson["tcount"].get<int>();
    const auto type = GetStringField(messageJson, "t");
    message.removed = type == "rm";
    message.encrypted = type == "e2e";
    if (message.encrypted)
        message.text = "（此客户端不支持端到端加密消息）";
    if (messageJson.contains("file"))
    {
        message.attachment = GetStringField(messageJson["file"], "name");
        message.mime = GetStringField(messageJson["file"], "type");
    }
    if (messageJson.contains("attachments") && messageJson["attachments"].is_array())
    {
        for (const auto& a : messageJson["attachments"])
        {
            // 原生引用是带 message_link 的文本附件，不应当作可下载文件。
            if (!GetStringField(a, "message_link").empty())
            {
                const auto author = GetStringField(a, "author_name");
                message.quotedText = author + (author.empty() ? "" : " · ") + GetStringField(a, "text");
                continue;
            }
            if (!message.filePath.empty())
                continue;
            auto path = GetStringField(a, "title_link");
            if (path.empty())
                path = GetStringField(a, "image_url");
            if (path.empty())
                path = GetStringField(a, "video_url");
            if (path.empty())
                path = GetStringField(a, "audio_url");
            if (message.attachment.empty())
                message.attachment = GetStringField(a, "title");
            if (message.attachment.empty())
                message.attachment = GetStringField(a, "text");
            if (path.empty())
                continue;
            message.filePath = std::move(path);
            if (message.mime.empty())
                message.mime = GetStringField(a, "image_type");
            if (message.mime.empty())
                message.mime = GetStringField(a, "video_type");
            if (message.attachment.empty())
                message.attachment = "附件";
        }
    }
    if (message.text.empty() && message.attachment.empty() && !type.empty() && !message.removed)
    {
        message.isSystem = true;
        message.text = message.sender.displayName + " · " + type;
    }
    return message;
}

Message::Media Message::MediaType() const
{
    auto name = attachment;
    if (name.find('.') == std::string::npos)
        name = filePath.substr(0, filePath.find_first_of("?#"));
    auto dot = name.rfind('.');
    auto ext = dot == std::string::npos ? std::string() : name.substr(dot);
    for (auto& c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (mime.rfind("image/", 0) == 0)
        return Media::Image;
    if (mime.rfind("video/", 0) == 0)
        return Media::Video;
    for (auto e : {".jpg", ".jpeg", ".png", ".gif", ".webp", ".bmp", ".tiff", ".heic"})
        if (ext == e)
            return Media::Image;
    for (auto e : {".mp4", ".mov", ".m4v", ".webm", ".mkv", ".avi", ".wmv"})
        if (ext == e)
            return Media::Video;
    return Media::File;
}

std::string Message::UploadPath(const std::string& server) const
{
    if (filePath.empty())
        return {};
    std::string path = filePath.substr(0, filePath.find_first_of("?#"));
    if (path.compare(0, server.size() + 1, server + "/") == 0)
        path.erase(0, server.size());
    else if (!server.empty())
    {
        const auto scheme = server.find("://");
        const auto base = scheme == std::string::npos ? scheme : server.find('/', scheme + 3);
        if (base != std::string::npos && path.rfind(server.substr(base) + "/", 0) == 0)
            path.erase(0, server.size() - base);
    }
    if (path.rfind("/file-upload/", 0) != 0 || path.size() <= 13 || path.size() > 4096)
        return {};
    // 拒绝路径穿越和编码的分隔符，包括二次编码的危险路径。
    std::string decoded;
    for (size_t i = 0; i < path.size(); ++i)
    {
        unsigned char c = path[i];
        if (c == '%')
        {
            auto digit = [](unsigned char d) -> int {
                if (d >= '0' && d <= '9')
                    return d - '0';
                if (d >= 'a' && d <= 'f')
                    return d - 'a' + 10;
                if (d >= 'A' && d <= 'F')
                    return d - 'A' + 10;
                return -1;
            };
            if (i + 2 >= path.size())
                return {};
            int a = digit(path[i + 1]), b = digit(path[i + 2]);
            if (a < 0 || b < 0)
                return {};
            c = static_cast<unsigned char>(a * 16 + b);
            if (c == '/' || c == '%')
                return {};
            i += 2;
        }
        if (c < 32 || c == 127 || c == '\\')
            return {};
        decoded += static_cast<char>(c);
    }
    decoded += '/';
    if (decoded.find("/../") != std::string::npos || decoded.find("/./") != std::string::npos ||
        decoded.find("//") != std::string::npos)
        return {};
    return path;
}

std::vector<std::string> Message::WebLinks() const
{
    std::vector<std::string> links;
    std::string lower(text);
    for (auto& c : lower)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    for (size_t i = 0; links.size() < 20 && (i = lower.find("http", i)) != std::string::npos;)
    {
        const size_t begin = i;
        i += 4;
        if (i < text.size() && lower[i] == 's')
            ++i;
        if (lower.compare(i, 3, "://"))
            continue;
        i += 3;
        const auto authority = i;
        int depth = 0;
        while (i < text.size())
        {
            const auto c = static_cast<unsigned char>(text[i]);
            if (c <= 32 || c == 127 || std::string_view("<>\"'\\\x60").find(c) != std::string_view::npos ||
                text.compare(i, 3, "。") == 0 || text.compare(i, 3, "，") == 0 || text.compare(i, 3, "）") == 0 ||
                text.compare(i, 3, "！") == 0 || text.compare(i, 3, "、") == 0 || text.compare(i, 3, "；") == 0)
                break;
            if (c == '(')
                ++depth;
            if (c == ')' && --depth < 0)
                break;
            ++i;
        }
        size_t end = i;
        while (end > authority && std::string_view(".,;!?").find(text[end - 1]) != std::string_view::npos)
            --end;
        auto host = text.substr(authority, end - authority);
        host = host.substr(0, host.find_first_of("/?#"));
        if (host.empty() || host.find('@') != std::string::npos || end - begin > 2048)
            continue;
        auto url = text.substr(begin, end - begin);
        if (std::find(links.begin(), links.end(), url) == links.end())
            links.emplace_back(std::move(url));
    }
    return links;
}
