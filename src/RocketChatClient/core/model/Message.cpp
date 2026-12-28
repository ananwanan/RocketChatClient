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

bool SameUsername(std::string_view a, std::string_view b)
{
    auto lower = [](char c) {
        return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
    };
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [&](char x, char y) { return lower(x) == lower(y); });
}

template <typename Visitor>
bool VisitMentions(std::string_view text, Visitor visit)
{
    if (text.find('@') == std::string_view::npos)
        return false;
    // 兼容只提供 msg 的旧记录和桌面通知。跳过引用、代码、邮件地址和更长的用户名。
    auto nameChar = [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '-' || c == '@';
    };
    size_t ticks = 0;
    bool lineStart = true;
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (lineStart && !ticks && text[i] == '>')
        {
            i = text.find('\n', i);
            if (i == std::string_view::npos)
                break;
        }
        if (text[i] != ' ' && text[i] != '\t')
            lineStart = text[i] == '\n';
        if (text[i] == '`')
        {
            const auto begin = i;
            while (i + 1 < text.size() && text[i + 1] == '`')
                ++i;
            const auto count = i - begin + 1;
            if (!ticks || ticks == count)
                ticks = ticks ? 0 : count;
            continue;
        }
        if (ticks || text[i] != '@')
            continue;
        if (i && (nameChar(text[i - 1]) || std::string_view("./\\=").find(text[i - 1]) != std::string_view::npos))
            continue;
        if (visit(i, nameChar))
            return true;
    }
    return false;
}

bool PlainMention(std::string_view text, std::string_view username)
{
    return VisitMentions(text, [&](size_t i, auto nameChar) {
        if (!SameUsername(text.substr(i + 1, username.size()), username))
            return false;
        const auto end = i + 1 + username.size();
        const bool dottedName = end + 1 < text.size() && text[end] == '.' && nameChar(text[end + 1]);
        return end == text.size() || (!nameChar(text[end]) && !dottedName);
    });
}

template <typename Visitor>
void EachUsername(const std::string& body, Visitor visit)
{
    VisitMentions(body, [&](size_t pos, auto nameChar) {
        size_t end = pos + 1;
        while (end < body.size() && body[end] != '@' &&
               (nameChar(body[end]) || (body[end] == '.' && end + 1 < body.size() && nameChar(body[end + 1]))))
            ++end;
        if (end == pos + 1 || end - pos > 129 || (end < body.size() && body[end] == '@'))
            return false;
        auto user = body.substr(pos + 1, end - pos - 1);
        for (auto& c : user)
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
        if (user != "all" && user != "here")
            visit(pos + 1, user);
        return false;
    });
}

std::string QuoteId(const std::string& url)
{
    auto pos = url.find("?msg=");
    if (pos == std::string::npos)
        return {};
    pos += 5;
    auto id = url.substr(pos, url.find_first_of("&#", pos) - pos);
    if (id.size() > 128 ||
        !std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; }))
        return {};
    return id;
}

std::string QuotePrefix(const std::string& text)
{
    const size_t prefix = text.rfind("[ ](", 0) == 0 ? 4 : text.rfind("[](", 0) == 0 ? 3 : 0;
    if (!prefix)
        return {};
    const auto close = text.find(')', prefix);
    if (close != std::string::npos && close < 2048)
    {
        auto url = text.substr(prefix, close - prefix);
        if (!QuoteId(url).empty() && (url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0))
            return url;
    }
    return {};
}

}  // namespace

std::string Message::DisplayBody() const
{
    const auto link = quoteLink.empty() && !quoteId.empty() ? QuotePrefix(text) : quoteLink;
    if (link.empty())
        return text;
    for (const auto& prefix : {"[ ](" + link + ")", "[](" + link + ")", link})
    {
        if (text.compare(0, prefix.size(), prefix) != 0)
            continue;
        const auto pos = text.find_first_not_of(" \r\n\t", prefix.size());
        return pos == std::string::npos ? std::string{} : text.substr(pos);
    }
    return text;
}

std::string Message::FormatSize(uint64_t bytes)
{
    constexpr const char* units[] = {" B", " KB", " MB", " GB", " TB", " PB", " EB"};
    double size = static_cast<double>(bytes);
    size_t unit = 0;
    while (size >= 1024)
    {
        size /= 1024;
        ++unit;
    }
    const auto hundredths = static_cast<unsigned>(size * 100 + 0.5);
    auto result = std::to_string(hundredths / 100);
    if (hundredths % 100)
    {
        result += hundredths % 100 < 10 ? ".0" : ".";
        result += std::to_string(hundredths % 100);
        if (result.back() == '0')
            result.pop_back();
    }
    return result + units[unit];
}

std::vector<std::string> Message::MentionNames() const
{
    std::vector<std::string> users;
    EachUsername(text, [&](size_t, const auto& user) {
        if (users.size() < 32)
            users.push_back(user);
    });
    return users;
}

std::string Message::DisplayMentions(
    const std::string& body,
    const std::map<std::string, std::string>& names,
    const std::function<std::string(const std::string&)>& format)
{
    std::string result;
    size_t start = 0;
    EachUsername(body, [&](size_t pos, const auto& name) {
        const auto it = names.find(name);
        const bool known = it != names.end() && !it->second.empty();
        if (!known && !format)
            return;
        result.append(body, start, pos - 1 - start);
        auto token = known ? "@" + it->second : body.substr(pos - 1, name.size() + 1);
        result += format ? format(token) : token;
        start = pos + name.size();
    });
    result.append(body, start);
    return result;
}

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
    if (const auto it = messageJson.find("mentions"); it != messageJson.end() && it->is_array())
    {
        for (const auto& entry : *it)
        {
            auto id = GetStringField(entry, "_id");
            auto name = GetStringField(entry, "username");
            auto display = GetStringField(entry, "name");
            if (!display.empty() && !name.empty())
                message.mentionNames.emplace(name, display);
            if (!id.empty() || !name.empty())
                message.mentions.emplace_back(std::move(id), std::move(name));
        }
    }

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
        const auto& file = messageJson["file"];
        if (file.contains("size") && file["size"].is_number_integer() && file["size"] >= 0)
            message.fileSize = FormatSize(file["size"].get<uint64_t>());
        message.attachment = GetStringField(file, "name");
        message.mime = GetStringField(messageJson["file"], "type");
        message.caption = GetStringField(messageJson["file"], "description");
    }
    // 4.8 的实时事件有时只携带引用前缀，稍后的历史页才有附件。
    message.quoteLink = QuotePrefix(message.text);
    message.quoteId = QuoteId(message.quoteLink);
    std::string quoteImage, quoteMime, quoteTitle;
    if (messageJson.contains("attachments") && messageJson["attachments"].is_array())
    {
        for (const auto& a : messageJson["attachments"])
        {
            // 原生引用是带 message_link 的文本附件，不应当作可下载文件。
            if (!GetStringField(a, "message_link").empty())
            {
                auto link = GetStringField(a, "message_link");
                if (message.quoteLink.empty())
                    message.quoteLink = link;
                if (message.quoteId.empty())
                    message.quoteId = QuoteId(link);
                auto image = [&](const auto& item) {
                    if (quoteImage.empty())
                    {
                        quoteImage = GetStringField(item, "image_url");
                        quoteMime = GetStringField(item, "image_type");
                        quoteTitle = GetStringField(item, "title");
                    }
                };
                image(a);
                if (a.contains("attachments") && a["attachments"].is_array())
                    for (const auto& nested : a["attachments"])
                        image(nested);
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
            if (path.empty() && message.attachment.empty())
            {
                message.attachment = GetStringField(a, "text");
                continue;
            }
            // 4.8 文件说明与 msg 独立。部分客户端把说明写入附件 text。
            auto description = GetStringField(a, "description");
            if (!description.empty())
                message.caption = std::move(description);
            if (message.caption == message.text || message.caption == message.attachment)
                message.caption.clear();
            const auto extra = GetStringField(a, "text");
            if (!extra.empty() && extra != message.text && extra != message.attachment && extra != message.caption)
            {
                if (!message.caption.empty())
                    message.caption += '\n';
                message.caption += extra;
            }
            if (path.empty())
                continue;
            if (message.fileSize.empty())
                for (auto field : {"size", "image_size", "video_size", "audio_size"})
                    if (a.contains(field) && a[field].is_number_integer() && a[field] >= 0)
                    {
                        message.fileSize = FormatSize(a[field].get<uint64_t>());
                        break;
                    }
            message.filePath = std::move(path);
            if (message.mime.empty())
                message.mime = GetStringField(a, "image_type");
            if (message.mime.empty())
                message.mime = GetStringField(a, "video_type");
            if (message.attachment.empty())
                message.attachment = "附件";
        }
    }
    if (message.filePath.empty() && !quoteImage.empty() && !message.encrypted && !message.removed)
    {
        message.filePath = std::move(quoteImage);
        message.mime = quoteMime.empty() ? "image/*" : quoteMime;
        message.attachment = quoteTitle.empty() ? "引用图片" : quoteTitle;
    }
    if (message.encrypted || message.removed || message.caption == message.text ||
        message.caption == message.attachment)
        message.caption.clear();
    if (message.text.empty() && message.attachment.empty() && !type.empty() && !message.removed)
    {
        message.isSystem = true;
        message.text = message.sender.displayName + " · " + type;
    }
    return message;
}

Message Message::FromNotification(const nlohmann::json& payload, const std::string& preview)
{
    // 4.8 桌面通知将 sender 和 message.msg 分开放置，部分通知只有预览。
    Message message;
    if (payload.contains("message"))
        message = FromJson(payload["message"]);
    if (auto room = GetStringField(payload, "rid"); !room.empty())
        message.roomId = std::move(room);
    if (auto id = GetStringField(payload, "_id"); !id.empty())
        message.messageId = std::move(id);
    if (payload.contains("sender"))
    {
        auto sender = User::FromJson(payload["sender"]);
        // 通知中的发送者 ID 优先。只有 ID 一致时才允许沿用内层用户名，避免串用头像。
        if (!sender.userId.empty())
        {
            if (sender.userId != message.sender.userId || !sender.username.empty())
                message.sender = std::move(sender);
        }
        else if (message.sender.userId.empty() && !sender.username.empty())
            message.sender = std::move(sender);
    }
    message.isSystem = message.sender.userId.empty();
    if (message.text.empty())
        message.text = preview;
    return message;
}

bool Message::Mentions(const std::string& userId, const std::string& username) const
{
    if (removed || encrypted || isSystem || (!userId.empty() && sender.userId == userId))
        return false;
    // 用户名可能变更或被重新分配。双方都有 ID 时只认 ID。
    for (const auto& [id, name] : mentions)
    {
        const bool useId = !id.empty() && !userId.empty();
        if (useId ? id == userId : !username.empty() && SameUsername(name, username))
            return true;
    }
    return mentions.empty() && !username.empty() && PlainMention(text, username);
}

std::string Message::Content() const
{
    if (text.empty())
        return caption;
    return caption.empty() ? text : text + "\n" + caption;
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
    const auto body = DisplayBody();
    std::string lower(body);
    for (auto& c : lower)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    for (size_t i = 0; links.size() < 20 && (i = lower.find("http", i)) != std::string::npos;)
    {
        const size_t begin = i;
        i += 4;
        if (i < body.size() && lower[i] == 's')
            ++i;
        if (lower.compare(i, 3, "://"))
            continue;
        i += 3;
        const auto authority = i;
        int depth = 0;
        while (i < body.size())
        {
            const auto c = static_cast<unsigned char>(body[i]);
            if (c <= 32 || c == 127 || std::string_view("<>\"'\\\x60").find(c) != std::string_view::npos ||
                body.compare(i, 3, "。") == 0 || body.compare(i, 3, "，") == 0 || body.compare(i, 3, "）") == 0 ||
                body.compare(i, 3, "！") == 0 || body.compare(i, 3, "、") == 0 || body.compare(i, 3, "；") == 0)
                break;
            if (c == '(')
                ++depth;
            if (c == ')' && --depth < 0)
                break;
            ++i;
        }
        size_t end = i;
        while (end > authority && std::string_view(".,;!?").find(body[end - 1]) != std::string_view::npos)
            --end;
        auto host = body.substr(authority, end - authority);
        host = host.substr(0, host.find_first_of("/?#"));
        if (host.empty() || host.find('@') != std::string::npos || end - begin > 2048)
            continue;
        auto url = body.substr(begin, end - begin);
        if (std::find(links.begin(), links.end(), url) == links.end())
            links.emplace_back(std::move(url));
    }
    return links;
}
