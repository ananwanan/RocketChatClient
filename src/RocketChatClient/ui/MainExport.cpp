#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include "core/model/Timestamp.h"
#include <algorithm>
#include <unordered_set>

// 工作线程逐页写入同目录临时文件。只有当前窗口仍有权限且完整读到末尾时才替换目标。
struct CMainDlg::ExportJob
{
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::wstring temporary, target;
    std::string room;
    bool json = false;
    long long latest = 0;
    int offset = 0;
    size_t written = 0;
    std::unordered_set<std::string> seen;

    ~ExportJob()
    {
        if (handle != INVALID_HANDLE_VALUE)
            ::CloseHandle(handle);
        if (!temporary.empty())
            ::DeleteFileW(temporary.c_str());
    }

    bool Write(const std::string& bytes)
    {
        DWORD n{};
        return bytes.size() <= MAXDWORD &&
               ::WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &n, nullptr) && n == bytes.size();
    }

    bool Append(const History& page)
    {
        if (handle == INVALID_HANDLE_VALUE)
        {
            const auto name =
                target + L".rocket-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                std::to_wstring(::GetTickCount64()) + L".part";
            handle = ::CreateFileW(name.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
                return false;
            temporary = name;
            if (!json && !Write("\xef\xbb\xbf"))
                return false;
        }
        if (page.messages.empty())
            return ::FlushFileBuffers(handle) != FALSE;

        const auto before = seen.size();
        const auto previous = latest;
        for (const auto& m : page.messages)
        {
            if (m.roomId != room || m.messageId.empty() || m.timestampMs <= 0 || (previous && m.timestampMs > previous))
                return false;
            if (!seen.insert(m.messageId).second)
                continue;
            if (!latest || m.timestampMs < latest)
            {
                latest = m.timestampMs;
                offset = 0;
            }
            if (m.timestampMs == latest)
                ++offset;
            if (m.removed || m.encrypted)
                continue;
            const auto date = RocketIsoUtc(m.timestampMs);
            const auto& sender = m.sender.displayName.empty() ? m.sender.username : m.sender.displayName;
            std::string line;
            if (json)
            {
                const nlohmann::json record = {
                    {"id", m.messageId},          {"roomId", room},         {"time", date},
                    {"userId", m.sender.userId},  {"sender", sender},       {"text", m.text},
                    {"quote", m.quotedText},      {"threadId", m.threadId}, {"edited", m.isEdited},
                    {"attachment", m.attachment}, {"mime", m.mime},         {"caption", m.caption}};
                line = record.dump() + "\r\n";
            }
            else
            {
                line = "[" + date + "] " + sender + (m.isEdited ? "（已编辑）" : "") + "\r\n";
                if (!m.quotedText.empty())
                    line += "> " + m.quotedText + "\r\n";
                if (!m.text.empty() || !m.caption.empty())
                    line += m.Content() + "\r\n";
                if (!m.attachment.empty())
                    line += "[附件] " + m.attachment + "\r\n";
                line += "\r\n";
            }
            if (!Write(line))
                return false;
            ++written;
        }
        // 服务器可能强制限制每页条数。直到空页才结束，重复页必须报错。
        return seen.size() != before;
    }

    bool Finish()
    {
        if (!::CloseHandle(handle))
            return false;
        handle = INVALID_HANDLE_VALUE;
        if (!::MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return false;
        temporary.clear();
        return true;
    }
};

void CMainDlg::ExportHistory()
{
    if (m_export)
    {
        m_export.reset();
        return Status(L"已取消导出");
    }
    if (!m_initial || m_denied || m_room.encrypted || m_room.roomId.empty())
        return;
    const auto epoch = m_epoch;
    if (MessageBox(
            L"导出当前会话在服务器上可读取的全部历史？\n\n"
            L"文件为明文，按时间从新到旧排列，只包含附件名。切换会话会取消导出。",
            L"导出聊天记录", MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDYES ||
        m_closing || epoch != m_epoch)
        return;
    CFileDialog dialog(
        FALSE, L"txt", L"RocketChat", OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST,
        L"UTF-8 文本 (*.txt)|*.txt|JSON Lines (*.jsonl)|*.jsonl||", this);
    if (dialog.DoModal() != IDOK || m_closing || epoch != m_epoch || m_denied || m_room.encrypted)
        return;
    auto job = std::make_shared<ExportJob>();
    job->target = dialog.GetPathName().GetString();
    job->room = m_room.roomId;
    job->json = dialog.GetFileExt().CompareNoCase(L"jsonl") == 0;
    if (!job->json && dialog.GetFileExt().CompareNoCase(L"txt") != 0)
        return Status(L"请将记录保存为 .txt 或 .jsonl 文件", true);
    m_export = std::move(job);
    Status(L"正在读取服务器历史，可从工具菜单取消…");
    ExportPage();
}

void CMainDlg::ExportPage()
{
    auto weak = std::weak_ptr<ExportJob>(m_export);
    auto mailbox = std::weak_ptr<Mailbox>(m_box);
    m_api->History(m_room, m_export->latest, 0, m_export->offset, 100, [weak, mailbox](const History& page) {
        auto job = weak.lock();
        auto box = mailbox.lock();
        if (!job || !box)
            return;
        bool ok = false;
        try
        {
            ok = page.success && job->Append(page);
        }
        catch (...)
        {
        }
        box->Post([weak, ok, invalid = page.sessionInvalid, end = page.messages.empty()](CMainDlg& ui) {
            auto job = weak.lock();
            if (!job || ui.m_export != job || ui.Invalid(invalid))
                return;
            if (!ok || ui.m_denied || ui.m_room.encrypted || ui.m_room.roomId != job->room)
            {
                ui.m_export.reset();
                return ui.Status(L"导出中止，原文件未替换。请检查会话权限、分页响应和磁盘空间", true);
            }
            const auto count = std::to_wstring(job->written);
            if (end)
            {
                ui.m_export.reset();
                if (!job->Finish())
                    return ui.Status(L"导出文件保存失败，原文件未替换", true);
                return ui.Status(L"已导出 " + count + L" 条记录到 " + job->target);
            }
            ui.Status(L"正在导出，已写入 " + count + L" 条，可从工具菜单取消");
            ui.ExportPage();
        });
    });
}
