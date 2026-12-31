#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

/// 按服务器、账号和房间保存普通文字草稿。磁盘正文使用当前 Windows 用户的 DPAPI 保护。
/// Start / Stop 由拥有者线程调用，不可在完成回调中调用；Save 可从任意线程调用。
/// 正常完成回调在工作线程运行，启动失败或未启动时的失败回调可能同步执行。
class DraftStore final
{
public:
    struct Result
    {
        bool success = false;
        std::map<std::string, std::string> drafts;  ///< Start 返回成功解码的房间 ID 与 UTF-8 正文。
    };

    using Done = std::function<void(Result)>;

    DraftStore();
    ~DraftStore();
    DraftStore(const DraftStore&) = delete;
    DraftStore& operator=(const DraftStore&) = delete;

    /// 异步打开并读取账号草稿。root 为空时使用本机 LocalAppData 下的独立草稿目录。
    /// 单条记录损坏时 success 为 false，drafts 仍保留其他有效草稿，原文件不会被清空。
    void Start(const std::string& server, const std::string& user, Done onReady, std::filesystem::path root = {});

    /// 按调用顺序异步更新房间草稿，空正文删除记录。支持在 Start 完成回调前入队。
    /// 单条正文最多 256 KiB；写入失败保留原记录，完成回调不包含正文。
    void Save(std::string room, std::string text, Done done = {});

    /// 停止接收新任务，完成已入队任务后等待工作线程退出；返回后不再有后台回调。
    void Stop();

private:
    struct Worker;
    std::mutex mMutex;
    std::shared_ptr<Worker> mWorker;
};
