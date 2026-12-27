#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include "Theme.h"
#include <algorithm>

bool CMainDlg::CanCache() const
{
    return !m_room.roomId.empty() && m_room.subscribed && !m_room.encrypted && !m_denied;
}

void CMainDlg::ResetPreview()
{
    ++m_previewTicket;
    m_preview.clear();
}

void CMainDlg::Preview()
{
    if (!CanCache())
        return;
    m_store.Read(
        m_room.roomId, {}, 0, 50, Bind([ticket = ++m_previewTicket](CMainDlg& ui, const HistoryStore::Result& data) {
            if (ticket != ui.m_previewTicket || ui.m_initial || ui.m_search || !ui.CanCache() || !ui.m_pager.Empty() ||
                !data.success || data.messages.empty())
                return;
            // Snapshots never enter MessagePager or mark a conversation read.
            ui.m_preview.assign(data.messages.rbegin(), data.messages.rend());
            ui.m_view.SetMessages(ui.m_preview);
            ui.Status(L"正在显示本地缓存，内容可能有变化");
            ui.Controls();
        }));
}

void CMainDlg::Revoke()
{
    m_export.reset();
    m_store.Forget(m_room.roomId);
    ++m_query;
    ++m_epoch;
    m_denied = true;
    DismissFlash(m_room.roomId);
    for (auto& room : m_rooms)
        if (room.roomId == m_room.roomId)
            room.lastPreview.clear();
    m_searchBar = false;
    ShowRooms();
    m_attachmentList = m_searching = m_search = m_localSearch = m_more = false;
    m_initial = m_reading = m_needRead = m_polling = m_loading = false;
    m_results.clear();
    m_earlyDeleted.clear();
    m_pager.Reset();
    ResetPreview();
    m_view.SetMessages({});
    m_view.SetEmptyHint(L"此会话当前不可访问");
    m_nextPoll = GetTickCount64() + 30000;
    m_nextRefresh = GetTickCount64() + 3000;
    Controls();
}

void CMainDlg::Tools()
{
    enum
    {
        Diagnostics = 1,
        Persist,
        Clear,
        Exit,
        Alerts,
        DirectOnly,
        ShowBody,
        Night,
        Wallpaper,
        ResetWall,
        RoomFiles,
        Export,
        Thumbnails,
        Hide,
        Group
    };

    CMenu menu;
    menu.CreatePopupMenu();
    const auto epoch = m_epoch;
    const UINT roomFlags = MF_STRING | ((!m_initial || m_room.encrypted || m_denied) ? MF_GRAYED : 0);
    menu.AppendMenu(
        MF_STRING | ((m_room.roomId.empty() || m_denied) ? MF_GRAYED : 0), Group,
        m_room.type == Channel::TYPE_DIRECT ? L"私聊设置" : L"群聊设置");
    menu.AppendMenu(roomFlags, RoomFiles, L"会话附件…");
    menu.AppendMenu(roomFlags, Export, m_export ? L"取消导出聊天记录" : L"导出聊天记录…");
    menu.AppendMenu(MF_SEPARATOR);
    auto check = [&](UINT cmd, LPCWSTR label, bool state) {
        menu.AppendMenu(MF_STRING | (state ? MF_CHECKED : 0), cmd, label);
    };
    check(Alerts, L"桌面通知", m_preferences.notifications);
    check(DirectOnly, L"仅通知私聊", m_preferences.directOnly);
    check(ShowBody, L"通知显示发送者和消息内容", m_preferences.previews);
    menu.AppendMenu(MF_SEPARATOR);
    check(Thumbnails, L"自动加载图片和视频缩略图", m_preferences.thumbnails);
    check(Night, L"夜间模式", m_preferences.dark);
    menu.AppendMenu(MF_STRING, Wallpaper, L"选择聊天背景图…");
    menu.AppendMenu(MF_STRING, ResetWall, L"恢复默认背景");
    menu.AppendMenu(MF_SEPARATOR);
    menu.AppendMenu(MF_STRING, Diagnostics, L"诊断与转储…");
    menu.AppendMenu(MF_SEPARATOR);
    UINT flags = MF_STRING | (m_cacheBusy ? MF_GRAYED : MF_ENABLED);
    menu.AppendMenu(
        flags | (!m_canPersist ? MF_GRAYED : 0) | (m_persistent ? MF_CHECKED : 0), Persist,
        L"在此电脑保留当前账号的消息缓存");
    menu.AppendMenu(flags, Clear, L"清空当前账号的消息缓存…");
    menu.AppendMenu(MF_SEPARATOR);
    menu.AppendMenu(MF_STRING, Hide, L"隐藏到托盘");
    menu.AppendMenu(MF_STRING, Exit, L"退出程序");
    CRect pos;
    GetDlgItem(IDC_DIAGNOSTICS)->GetWindowRect(&pos);
    const auto cmd = menu.TrackPopupMenu(
        TPM_RIGHTALIGN | TPM_BOTTOMALIGN | TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pos.right, pos.top, this);
    if (m_closing || !cmd)
        return;
    if (cmd == Group)
    {
        if (epoch == m_epoch)
            ShowDrawer(true);
        return;
    }
    if (cmd == Export)
    {
        if (epoch == m_epoch)
            ExportHistory();
        return;
    }
    if (cmd == RoomFiles)
    {
        if (epoch == m_epoch)
            Attachments(false);
        return;
    }
    if (cmd == Thumbnails)
    {
        m_preferences.thumbnails = !m_preferences.thumbnails;
        m_view.ShowThumbnails(m_preferences.thumbnails);
        SavePreferences();
        return;
    }
    if (cmd == Wallpaper)
    {
        CFileDialog file(
            TRUE, nullptr, nullptr, OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR,
            L"背景图片|*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.gif||", this);
        if (file.DoModal() == IDOK && !m_closing)
            SetBackground(file.GetPathName().GetString(), true);
        return;
    }
    if (cmd == ResetWall)
    {
        SetBackground({}, true);
        return;
    }
    if (cmd == Alerts || cmd == DirectOnly || cmd == ShowBody || cmd == Night)
    {
        if (cmd == Alerts)
            m_preferences.notifications = !m_preferences.notifications;
        if (cmd == DirectOnly)
            m_preferences.directOnly = !m_preferences.directOnly;
        if (cmd == ShowBody)
        {
            m_preferences.previews = !m_preferences.previews;
            ShowRooms();
        }
        if (cmd != Night)
            ReconcileFlashes();
        if (cmd == Night)
        {
            m_preferences.dark = !m_preferences.dark;
            ApplyTheme();
        }
        SavePreferences();
        return;
    }
    if (cmd == Hide)
    {
        HideToTray();
        return;
    }
    if (cmd == Exit)
    {
        ExitClient();
        return;
    }
    if (cmd == Diagnostics)
    {
        Choose(true);
        return;
    }
    if (m_cacheBusy)
        return;
    const bool enable = cmd == Persist && !m_persistent;
    const wchar_t* question =
        cmd == Clear
            ? L"清空当前服务器和账号的本地消息缓存？服务器的消息和当前聊天窗口不受影响。后续加载的消息会重新缓存。"
            : (enable
                   ? L"将当前会话已加载的消息和之后读取的消息保存在这台电脑上？\n\n正文由当前 Windows 用户的 DPAPI 保护。房间 ID、消息 ID 和时间以明文保存。仅建议在个人电脑上启用。"
                   : L"关闭跨次登录保存并删除当前账号的本地缓存文件？之后只在本次登录期间缓存消息。");
    if (MessageBox(question, L"本地消息缓存", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES || m_closing ||
        m_cacheBusy)
        return;

    m_cacheBusy = true;
    if (m_search && m_localSearch)
        CancelSearch();
    ResetPreview();
    if (!m_search && !m_initial)
        Render(true);
    Controls();
    Status(L"正在更新本地缓存…");
    auto done = Bind([cmd, enable](CMainDlg& ui, const HistoryStore::Result& result) {
        ui.m_cacheBusy = false;
        ui.m_persistent = result.persistent;
        ui.m_canPersist = result.canPersist;
        ui.Controls();
        if (!result.success)
        {
            ui.Status(L"缓存操作失败，请检查目录权限或其他客户端实例", true);
            return;
        }
        if (cmd == Clear)
            ui.Status(L"已清空消息缓存，服务器消息未受影响");
        else if (enable)
            ui.Status(L"本账号已开启跨次登录缓存");
        else
            ui.Status(L"已关闭跨次登录缓存并删除缓存文件");
    });
    if (cmd == Clear)
        m_store.Clear(done);
    else
    {
        m_store.SetPersistent(enable, done);
        if (enable && CanCache() && m_initial)
        {
            const auto& messages = m_pager.Messages();
            const auto count = (std::min)(messages.size(), static_cast<size_t>(1500));
            m_store.Save(m_room.roomId, std::vector<Message>(messages.end() - count, messages.end()));
        }
    }
}

void CMainDlg::ApplyTheme()
{
    Theme::SetDark(m_preferences.dark);
    Theme::Apply(*this);
    for (auto brush : {&m_captionBrush, &m_searchBrush, &m_editorBrush})
        brush->DeleteObject();
    m_captionBrush.CreateSolidBrush(Theme::Caption);
    m_searchBrush.CreateSolidBrush(Theme::Panel);
    m_editorBrush.CreateSolidBrush(Theme::Surface);
    m_compose.SetFont(&m_editFont);
    GetDlgItem(IDC_CURRENT_CHANNEL)->SetFont(&m_chatTitle);
    for (int id : {IDC_FILTER, IDC_SEARCH_TERM, IDC_PROFILE})
        GetDlgItem(id)->SetFont(&m_labelFont);
    for (int id : {IDC_CONNECTION, IDC_MODE, IDC_MAIN_STATUS})
        GetDlgItem(id)->SetFont(&m_smallFont);
    m_list.RefreshTheme();
    m_view.ShowThumbnails(m_preferences.thumbnails);
    m_view.RefreshTheme();
    RedrawWindow(nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

void CMainDlg::SetBackground(std::wstring path, bool remember)
{
    const auto ticket = ++m_backgroundTicket;
    if (path.empty())
    {
        m_view.Background({});
        m_preferences.background.clear();
        if (remember)
            SavePreferences();
        return;
    }
    if (path.size() < 3 || path[1] != L':' || path[2] != L'\\' ||
        ::GetDriveTypeW(path.substr(0, 3).c_str()) != DRIVE_FIXED)
        return Status(L"请选择本机磁盘上的图片", true);
    m_images.Background(path, Bind([ticket, path, remember](CMainDlg& ui, const MediaQueue::PreviewPtr& data) {
                            if (ticket != ui.m_backgroundTicket)
                                return;
                            if (data->pixels.empty())
                                return ui.Status(L"背景图无法读取，请选择 64 MiB 以内的本机图片", true);
                            ui.m_view.Background(data);
                            ui.m_preferences.background = WideToUtf8(path);
                            if (remember)
                                ui.SavePreferences();
                        }));
}

void CMainDlg::Attachments(bool next)
{
    if (!m_initial || m_room.encrypted || m_denied || (next && (m_searching || !m_more)))
        return;
    if (!next)
    {
        if (!m_search)
            m_returnPosition = m_view.Remember();
        m_search = m_attachmentList = true;
        m_more = m_localSearch = false;
        m_offset = 0;
        m_results.clear();
        m_view.SetMessages({});
        m_view.SetEmptyHint(L"正在读取附件列表…");
    }
    m_searching = true;
    Controls();
    m_api->Files(m_room, m_offset, Bind([number = ++m_query, next](CMainDlg& ui, const Api::FilePage& page) {
                     if (ui.Invalid(page.sessionInvalid) || number != ui.m_query)
                         return;
                     ui.m_searching = false;
                     if (!page.success)
                     {
                         ui.m_view.SetEmptyHint(L"暂时无法读取附件列表");
                         ui.Status(L"附件列表读取失败，请检查会话权限后重试", true);
                         ui.Controls();
                         return;
                     }
                     std::set<std::string> seen;
                     for (const auto& m : ui.m_results)
                         seen.insert(m.messageId);
                     for (const auto& m : page.files)
                         if (seen.insert(m.messageId).second)
                             ui.m_results.push_back(m);
                     ui.m_more = page.more && page.nextOffset > ui.m_offset;
                     ui.m_offset = page.nextOffset;
                     std::stable_sort(ui.m_results.begin(), ui.m_results.end(), [](const Message& a, const Message& b) {
                         return a.timestampMs < b.timestampMs;
                     });
                     ui.m_view.SetEmptyHint(L"没有可显示的附件");
                     ui.m_view.Update(ui.m_results, !next);
                     ui.Status(
                         L"已加载 " + std::to_wstring(ui.m_results.size()) + L" 个附件" +
                         (ui.m_more ? L"，点击“更多”继续加载" : L""));
                     ui.Controls();
                 }));
}
