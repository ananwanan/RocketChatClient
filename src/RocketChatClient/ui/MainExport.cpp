#include "pch.h"
#include "MainDlg.h"

void CMainDlg::CancelExport()
{
    if (m_export && m_export->Cancel())
    {
        m_export.reset();
        if (!m_closing)
        {
            m_drawer.Refresh();
            Status(L"已取消导出");
        }
    }
}

void CMainDlg::ExportHistory(bool allRooms)
{
    if (m_export)
        return CancelExport();
    if (m_cacheBusy || m_closing || (!allRooms && m_room.roomId.empty()))
        return;
    const auto roomId = allRooms ? std::string{} : m_room.roomId;
    const CString title = allRooms ? L"导出全部聊天记录" : L"导出当前会话聊天记录";
    const CString scope =
        allRooms ? L"导出当前账号所有会话的本机聊天记录？\n\n" : L"仅导出当前会话的本机聊天记录？\n\n";
    if (MessageBox(
            scope + L"仅包含 SQLite 已缓存的消息和附件信息，不会补下载服务器历史或附件。"
                    L"文件为明文，请妥善保管。",
            title, MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDYES ||
        m_closing)
        return;
    CFileDialog dialog(
        FALSE, L"sqlite3", L"RocketChat", OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST,
        L"SQLite 数据库 (*.sqlite3)|*.sqlite3|UTF-8 文本 (*.txt)|*.txt|JSON Lines (*.jsonl)|*.jsonl||", this);
    if (dialog.DoModal() != IDOK || m_closing || m_cacheBusy)
        return;
    CString ext = dialog.GetFileExt();
    ext.MakeLower();
    if (ext != L"sqlite3" && ext != L"sqlite" && ext != L"db" && ext != L"txt" && ext != L"jsonl")
        return Status(L"请将记录保存为 .sqlite3、.txt 或 .jsonl 文件", true);

    auto job = std::make_shared<HistoryStore::ExportJob>();
    job->target = dialog.GetPathName().GetString();
    job->roomId = roomId;
    for (const auto& room : m_rooms)
        job->roomNames.emplace(room.roomId, room.DisplayName());
    m_export = job;
    Status(
        allRooms ? L"正在导出全部会话的本机记录，可从工具菜单取消…" : L"正在导出当前会话的本机记录，可从工具菜单取消…");
    m_store.ExportAll(job, Bind([job](CMainDlg& ui, const HistoryStore::Result& result) {
                          if (ui.m_export != job)
                              return;
                          ui.m_export.reset();
                          ui.m_drawer.Refresh();
                          if (!result.success)
                              return ui.Status(L"导出失败，原文件未替换。请检查缓存、保存目录和磁盘空间", true);
                          if (!job->written)
                              return ui.Status(L"当前账号暂无可导出的本机聊天记录，未写入文件");
                          ui.Status(L"已导出 " + std::to_wstring(job->written) + L" 条记录到 " + job->target.wstring());
                      }));
}
