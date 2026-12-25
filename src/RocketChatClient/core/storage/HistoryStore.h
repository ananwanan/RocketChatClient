#pragma once
#include "core/model/Message.h"
#include <functional>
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
    void Forget(std::string room);
    void KeepRooms(std::vector<std::string> allowed);
    void Clear(Done done);

private:
    struct Worker;
    std::unique_ptr<Worker> m_worker;
};
