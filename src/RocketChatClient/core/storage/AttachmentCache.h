#pragma once
#include "core/util/CConfig.h"
#include <atomic>
#include <filesystem>

/// 附件磁盘缓存。由媒体工作线程调用，两个队列共享同一账号目录。
class AttachmentCache
{
public:
    using Path = std::filesystem::path;
    using Protection = CConfig::AttachmentProtection;

    /// key 是账号和已校验上传路径的摘要，原始 URL 与凭据不落盘。
    struct Entry
    {
        std::string key, roomId, roomName, fileName;
    };

    struct Conversion
    {
        size_t converted = 0, skipped = 0;
        bool complete = false;
    };

    /// 将当前账号目录中的其他保存方式转换为当前方式，可中断并重新执行。
    Conversion Convert(const std::atomic<bool>& stop) const;
    /// 读取与当前保存方式匹配的原始字节，未命中或校验失败返回空串。
    std::string Read(const Entry& entry) const;
    /// 写入新的附件，不替换用户放入会话文件夹的同名文件。
    void Write(const Entry& entry, const std::string& bytes) const;
    /// 仅清理本客户端管理的过期文件，包含旧版加密缓存。
    void Cleanup(const std::atomic<bool>& stop) const;

    Path directory;
    int days = 0;
    Protection protection = Protection::Plain;
};
