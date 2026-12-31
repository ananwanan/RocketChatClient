#pragma once
#include "core/model/Message.h"
#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

// Owned by one authenticated main dialog. Methods enqueue work in order. Completions
// run on the database thread, so UI callers must post back through the mailbox.
class HistoryStore final
{
public:
    struct Result
    {
        bool success = false;
        bool persistent = false;
        bool canPersist = false;
        bool more = false;
        std::vector<Message> messages;  // newest first
    };

    /// 每次导出各持有一个任务。提交文件前可取消，取消后原文件保持不变。
    struct ExportJob
    {
        std::filesystem::path target;
        std::string roomId;  ///< 空值导出全部会话，否则只导出指定房间。
        std::map<std::string, std::string> roomNames;
        std::atomic<bool> stopped{false};
        size_t written = 0;  ///< 仅在完成回调中读取

        /// 与工作线程的最终提交互斥，返回 false 表示已进入提交阶段。
        bool Cancel() { return !stopped.exchange(true); }
    };

    using Done = std::function<void(Result)>;

    HistoryStore();
    ~HistoryStore();
    HistoryStore(const HistoryStore&) = delete;
    HistoryStore& operator=(const HistoryStore&) = delete;

    void Start(const std::string& server, const std::string& user, Done onReady);
    void Stop();
    void SetPersistent(bool enable, Done done);
    void Save(std::string room, std::vector<Message> items, std::vector<std::string> deleted = {});
    // The complete newest page can also invalidate cached rows absent from the
    // authoritative time window. Boundary ties are deliberately left untouched.
    void SaveLatest(
        std::string room,
        std::vector<Message> items,
        std::vector<std::string> deleted,
        long long afterMs,
        long long throughMs);
    // A new read replaces a queued, not-yet-running read for the previous UI view.
    void Read(std::string room, std::string term, int offset, int count, Done done);
    /// 在数据库线程按时间倒序导出当前账号的所有有效缓存，支持 SQLite、TXT 和 JSONL。
    void ExportAll(std::shared_ptr<ExportJob> job, Done done);
    void Forget(std::string room);
    void KeepRooms(std::vector<std::string> allowed);
    void Clear(Done done);

private:
    struct Worker;
    std::unique_ptr<Worker> m_worker;
};
