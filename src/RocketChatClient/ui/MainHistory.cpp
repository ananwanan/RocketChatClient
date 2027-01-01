#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include "Theme.h"
#include "ToolsMenu.h"
#include <algorithm>
#include <set>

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
            ui.m_view.Update(ui.m_preview, true);
            ui.Status(L"正在显示本地缓存，内容可能有变化");
            ui.Controls();
        }));
}

void CMainDlg::Revoke()
{
    CloseContext(false);
    CancelExport();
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
    m_searchSeen.clear();
    m_earlyDeleted.clear();
    m_pager.Reset();
    m_messageVersions.Reset();
    ResetPreview();
    m_view.SetMessages({});
    m_view.SetEmptyHint(L"此会话当前不可访问");
    m_nextPoll = GetTickCount64() + 30000;
    m_nextRefresh = GetTickCount64() + 3000;
    Controls();
}

namespace
{
int CALLBACK CollectFont(const LOGFONT* font, const TEXTMETRIC*, DWORD type, LPARAM data)
{
    try
    {
        if ((type & TRUETYPE_FONTTYPE) && font->lfCharSet != SYMBOL_CHARSET && font->lfFaceName[0] != L'@')
            reinterpret_cast<std::set<std::wstring>*>(data)->insert(font->lfFaceName);
        return 1;
    }
    catch (...)
    {
        return 0;
    }
}

// 嵌入仓库原文，即使便携版缺少附带目录，也可离线查看许可和第三方清单。
CString LicenseText(UINT id)
{
    const auto module = AfxGetResourceHandle();
    const auto resource = ::FindResource(module, MAKEINTRESOURCE(id), RT_RCDATA);
    const auto bytes = resource ? static_cast<const char*>(::LockResource(::LoadResource(module, resource))) : nullptr;
    if (!bytes)
        return L"未找到内置声明，请查看安装目录中的 LICENSE.txt 和 NOTICE.txt。";
    CString text(Utf8ToWide(std::string(bytes, ::SizeofResource(module, resource))).c_str());
    text.Replace(L"\r\n", L"\n");
    text.Replace(L"\n", L"\r\n");
    return text;
}

class CLicensesDlg final : public CDialogEx
{
public:
    explicit CLicensesDlg(CWnd* owner) : CDialogEx(IDD_LICENSES, owner) {}

private:
    BOOL OnInitDialog() override
    {
        CDialogEx::OnInitDialog();
        Theme::Apply(*this);
        CenterWindow();
        const auto text =
            LicenseText(IDR_CLIENT_LICENSE) + L"\r\n第三方组件与资源\r\n\r\n" + LicenseText(IDR_THIRD_PARTY_NOTICE);
        SetDlgItemText(IDC_LICENSE_TEXT, text);
        GetDlgItem(IDOK)->SetFocus();
        return FALSE;
    }

    afx_msg void OnOpenFolder()
    {
        std::wstring path(32768, L'\0');
        const auto length = ::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length && length < path.size())
        {
            path.resize(length);
            path.replace(path.rfind(L'\\') + 1, std::wstring::npos, L"licenses");
            if (::GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES &&
                reinterpret_cast<INT_PTR>(
                    ::ShellExecuteW(m_hWnd, L"explore", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32)
                return;
        }
        MessageBox(L"无法打开程序目录下的 licenses 文件夹，请检查安装文件是否完整。");
    }

    afx_msg HBRUSH OnCtlColor(CDC* dc, CWnd* child, UINT type)
    {
        return Theme::ControlColor(dc, type, CDialogEx::OnCtlColor(dc, child, type));
    }

    afx_msg void OnDraw(NMHDR* header, LRESULT* result)
    {
        *result = Theme::DrawButton(*reinterpret_cast<NMCUSTOMDRAW*>(header));
    }

    DECLARE_MESSAGE_MAP()
};

BEGIN_MESSAGE_MAP(CLicensesDlg, CDialogEx)
    ON_WM_CTLCOLOR()
    ON_BN_CLICKED(IDC_LICENSE_FOLDER, &CLicensesDlg::OnOpenFolder)
    ON_NOTIFY(NM_CUSTOMDRAW, IDOK, &CLicensesDlg::OnDraw)
    ON_NOTIFY(NM_CUSTOMDRAW, IDC_LICENSE_FOLDER, &CLicensesDlg::OnDraw)
END_MESSAGE_MAP()

class CSettingsDlg final : public CDialogEx
{
public:
    CConfig::ChatPreferences prefs;

    std::string fontFamily = CConfig::Instance().GetSettings().fontFamily;
    bool convert = false;

    CSettingsDlg(CWnd* owner, const CConfig::ChatPreferences& initial, bool busy)
        : CDialogEx(IDD_SYSTEM_SETTINGS, owner),
          prefs(initial),
          m_busy(busy)
    {
    }

private:
    static constexpr int COMBOS[] = {
        IDC_FONT_FAMILY, IDC_ATTACHMENT_PROTECTION, IDC_DAY_TIME, IDC_DAY_MINUTE, IDC_NIGHT_TIME, IDC_NIGHT_MINUTE};
    const bool m_busy;
    const std::wstring m_defaultRoot = MediaQueue::DefaultCacheRoot().wstring();

    BOOL OnInitDialog() override
    {
        CDialogEx::OnInitDialog();
        Theme::Apply(*this);
        CenterWindow();
        SendDlgItemMessage(IDC_RETENTION, EM_SETLIMITTEXT, 4);
        CheckDlgButton(IDC_AUTO_THEME, prefs.autoTheme);
        CheckDlgButton(IDC_RECENT_DIRECT, prefs.recentDirect);
        CheckDlgButton(IDC_RECENT_GROUPED, prefs.recentGrouped);
        CheckDlgButton(IDC_MESSAGE_FOLDING, prefs.messageFolding);
        const auto root = prefs.attachmentDirectory.empty() ? m_defaultRoot : Utf8ToWide(prefs.attachmentDirectory);
        SetDlgItemText(IDC_ATTACHMENT_DIR, root.c_str());
        SetDlgItemInt(IDC_RETENTION, prefs.attachmentDays, FALSE);
        auto* protection = static_cast<CComboBox*>(GetDlgItem(IDC_ATTACHMENT_PROTECTION));
        protection->AddString(L"不加密（按会话分文件夹，保留原文件名）");
        protection->AddString(L"仅加密文件内容（保留会话名和文件名）");
        protection->AddString(L"加密文件和路径（隐藏会话名和文件名）");
        protection->SetCurSel(static_cast<int>(prefs.attachmentProtection));
        CClientDC dc(this);
        LOGFONT filter{};
        filter.lfCharSet = DEFAULT_CHARSET;
        std::set<std::wstring> families;
        ::EnumFontFamiliesEx(dc, &filter, CollectFont, reinterpret_cast<LPARAM>(&families), 0);
        auto* fonts = static_cast<CComboBox*>(GetDlgItem(IDC_FONT_FAMILY));
        fonts->AddString(L"默认字体");
        fonts->SetCurSel(0);
        const auto selected = Utf8ToWide(fontFamily);
        for (const auto& family : families)
        {
            const int row = fonts->AddString(family.c_str());
            if (!_wcsicmp(family.c_str(), selected.c_str()))
                fonts->SetCurSel(row);
        }
        CRect edit;
        GetDlgItem(IDC_RETENTION)->GetWindowRect(edit);
        const int height = edit.Height();
        for (int id : COMBOS)
        {
            auto* combo = static_cast<CComboBox*>(GetDlgItem(id));
            combo->SetItemHeight(-1, height - 6);
            combo->SetItemHeight(0, height - 6);
            if (id == IDC_FONT_FAMILY || id == IDC_ATTACHMENT_PROTECTION)
                continue;
            const bool hour = id == IDC_DAY_TIME || id == IDC_NIGHT_TIME;
            const int minutes = id == IDC_DAY_TIME || id == IDC_DAY_MINUTE ? prefs.dayStart : prefs.nightStart;
            for (int n = 0; n < (hour ? 24 : 60); ++n)
            {
                CString label;
                label.Format(hour ? L"%02d 时" : L"%02d 分", n);
                combo->AddString(label);
            }
            combo->SetCurSel(hour ? minutes / 60 : minutes % 60);
            combo->EnableWindow(prefs.autoTheme);
        }
        if (m_busy)
            for (int id :
                 {IDC_ATTACHMENT_DIR, IDC_PICK_DIR, IDC_RETENTION, IDC_ATTACHMENT_PROTECTION, IDC_CONVERT_CACHE})
                GetDlgItem(id)->EnableWindow(FALSE);
        UpdateHint();
        return TRUE;
    }

    void UpdateHint()
    {
        const bool plain = SendDlgItemMessage(IDC_ATTACHMENT_PROTECTION, CB_GETCURSEL) == 0;
        const auto hint =
            m_busy                                   ? L"正在转换已有附件缓存，请等待转换结束后再修改缓存设置。"
            : !IsDlgButtonChecked(IDC_CONVERT_CACHE) ? L"仅影响新缓存，已有文件仍按原方式保存。更改目录不会搬移文件。"
            : plain                                  ? L"转换后文件可直接读取。已修改或转换失败的文件将保留原样。"
                                                     : L"转换成功后移除旧副本。已修改或转换失败的文件将保留原样。";
        SetDlgItemText(IDC_CONVERT_HINT, hint);
    }

    BOOL OnCommand(WPARAM wp, LPARAM lp) override
    {
        if (LOWORD(wp) == IDC_SHOW_LICENSES)
        {
            CLicensesDlg(this).DoModal();
            return TRUE;
        }
        if (LOWORD(wp) == IDC_AUTO_THEME)
        {
            for (int id : {IDC_DAY_TIME, IDC_DAY_MINUTE, IDC_NIGHT_TIME, IDC_NIGHT_MINUTE})
                GetDlgItem(id)->EnableWindow(IsDlgButtonChecked(IDC_AUTO_THEME));
            return TRUE;
        }
        if (LOWORD(wp) == IDC_CONVERT_CACHE || (LOWORD(wp) == IDC_ATTACHMENT_PROTECTION && HIWORD(wp) == CBN_SELCHANGE))
        {
            UpdateHint();
            return TRUE;
        }
        if (LOWORD(wp) == IDC_PICK_DIR)
        {
            CString current;
            GetDlgItemText(IDC_ATTACHMENT_DIR, current);
            CFolderPickerDialog folder(
                current.IsEmpty() ? m_defaultRoot.c_str() : current.GetString(), OFN_PATHMUSTEXIST, this);
            if (folder.DoModal() == IDOK)
                SetDlgItemText(IDC_ATTACHMENT_DIR, folder.GetPathName());
            return TRUE;
        }
        return CDialogEx::OnCommand(wp, lp);
    }

    void OnOK() override
    {
        auto selection = [this](int id) {
            return static_cast<int>(SendDlgItemMessage(id, CB_GETCURSEL));
        };
        for (int id : {IDC_DAY_TIME, IDC_DAY_MINUTE, IDC_NIGHT_TIME, IDC_NIGHT_MINUTE, IDC_FONT_FAMILY})
            if (selection(id) == CB_ERR)
                return;
        prefs.dayStart = selection(IDC_DAY_TIME) * 60 + selection(IDC_DAY_MINUTE);
        prefs.nightStart = selection(IDC_NIGHT_TIME) * 60 + selection(IDC_NIGHT_MINUTE);
        convert = !m_busy && IsDlgButtonChecked(IDC_CONVERT_CACHE) == BST_CHECKED;
        CString family;
        if (selection(IDC_FONT_FAMILY) > 0)
            static_cast<CComboBox*>(GetDlgItem(IDC_FONT_FAMILY))->GetLBText(selection(IDC_FONT_FAMILY), family);
        fontFamily = WideToUtf8(family.GetString());
        prefs.autoTheme = IsDlgButtonChecked(IDC_AUTO_THEME) == BST_CHECKED;
        if (prefs.autoTheme && prefs.dayStart == prefs.nightStart)
        {
            MessageBox(L"请选择不同的白天和夜间开始时间。");
            return;
        }
        BOOL ok = FALSE;
        const auto days = GetDlgItemInt(IDC_RETENTION, &ok, FALSE);
        if (!ok || days > 3650)
        {
            MessageBox(L"缓存保留天数应在 0 到 3650 之间。");
            return;
        }
        CString directory;
        GetDlgItemText(IDC_ATTACHMENT_DIR, directory);
        directory.Trim();
        if (directory.CompareNoCase(m_defaultRoot.c_str()) == 0)
            directory.Empty();
        if (!directory.IsEmpty() &&
            (directory.GetLength() < 3 || directory[1] != L':' || directory[2] != L'\\' ||
             GetDriveTypeW(directory.Left(3)) != DRIVE_FIXED))
        {
            MessageBox(L"请选择本机固定磁盘上的目录。");
            return;
        }
        prefs.attachmentDirectory = WideToUtf8(directory.GetString());
        prefs.attachmentDays = days;
        const auto choice = SendDlgItemMessage(IDC_ATTACHMENT_PROTECTION, CB_GETCURSEL);
        if (choice == CB_ERR)
            return;
        prefs.attachmentProtection = static_cast<CConfig::AttachmentProtection>(choice);
        prefs.recentDirect = IsDlgButtonChecked(IDC_RECENT_DIRECT) == BST_CHECKED;
        prefs.recentGrouped = IsDlgButtonChecked(IDC_RECENT_GROUPED) == BST_CHECKED;
        prefs.messageFolding = IsDlgButtonChecked(IDC_MESSAGE_FOLDING) == BST_CHECKED;
        CDialogEx::OnOK();
    }

    afx_msg void OnDrawItem(int id, LPDRAWITEMSTRUCT item)
    {
        if (item->CtlType != ODT_COMBOBOX)
            return CDialogEx::OnDrawItem(id, item);
        auto* dc = CDC::FromHandle(item->hDC);
        const auto saved = dc->SaveDC();
        const bool selected = (item->itemState & ODS_SELECTED) != 0;
        const bool disabled = (item->itemState & ODS_DISABLED) != 0;
        const auto paper = selected ? COLOR_HIGHLIGHT : COLOR_WINDOW;
        const auto ink = disabled ? COLOR_GRAYTEXT : selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT;
        CRect box(item->rcItem);
        dc->FillSolidRect(box, GetSysColor(paper));
        if (item->itemID != UINT(-1))
        {
            CString label;
            auto* combo = static_cast<CComboBox*>(GetDlgItem(id));
            combo->GetLBText(item->itemID, label);
            dc->SelectObject(combo->GetFont());
            dc->SetTextColor(GetSysColor(ink));
            dc->SetBkMode(TRANSPARENT);
            box.DeflateRect(Theme::ChatPx(5), 0);
            dc->DrawText(label, box, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        }
        if (item->itemState & ODS_FOCUS)
            dc->DrawFocusRect(&item->rcItem);
        dc->RestoreDC(saved);
    }

    afx_msg HBRUSH OnCtlColor(CDC* dc, CWnd* child, UINT type)
    {
        // 下拉框的选中区和系统箭头共用原生底色，避免夜间模式下出现第二圈边框。
        if (type == CTLCOLOR_LISTBOX ||
            (child && std::find(std::begin(COMBOS), std::end(COMBOS), child->GetDlgCtrlID()) != std::end(COMBOS)))
            return ::GetSysColorBrush(COLOR_WINDOW);
        return Theme::ControlColor(dc, type, CDialogEx::OnCtlColor(dc, child, type));
    }

    afx_msg void OnDraw(UINT id, NMHDR* header, LRESULT* result)
    {
        const auto& draw = *reinterpret_cast<NMCUSTOMDRAW*>(header);
        *result =
            id == IDC_AUTO_THEME || id == IDC_CONVERT_CACHE || id == IDC_RECENT_DIRECT || id == IDC_RECENT_GROUPED ||
                    id == IDC_MESSAGE_FOLDING
                ? Theme::DrawCheck(draw)
                : Theme::DrawButton(draw);
    }
    DECLARE_MESSAGE_MAP()
};
BEGIN_MESSAGE_MAP(CSettingsDlg, CDialogEx)
    ON_WM_CTLCOLOR()
    ON_WM_DRAWITEM()
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDOK, IDCANCEL, &CSettingsDlg::OnDraw)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDC_PICK_DIR, IDC_PICK_DIR, &CSettingsDlg::OnDraw)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDC_SHOW_LICENSES, IDC_SHOW_LICENSES, &CSettingsDlg::OnDraw)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDC_CONVERT_CACHE, IDC_CONVERT_CACHE, &CSettingsDlg::OnDraw)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDC_AUTO_THEME, IDC_AUTO_THEME, &CSettingsDlg::OnDraw)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDC_RECENT_DIRECT, IDC_RECENT_GROUPED, &CSettingsDlg::OnDraw)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDC_MESSAGE_FOLDING, IDC_MESSAGE_FOLDING, &CSettingsDlg::OnDraw)
END_MESSAGE_MAP()
}  // namespace

void CMainDlg::SystemSettings()
{
    CSettingsDlg dialog(this, m_preferences, m_converting);
    if (dialog.DoModal() != IDOK || m_closing)
        return;
    m_preferences.autoTheme = dialog.prefs.autoTheme;
    m_preferences.dayStart = dialog.prefs.dayStart;
    m_preferences.nightStart = dialog.prefs.nightStart;
    m_preferences.recentDirect = dialog.prefs.recentDirect;
    m_preferences.recentGrouped = dialog.prefs.recentGrouped;
    m_preferences.messageFolding = dialog.prefs.messageFolding;
    if (!m_preferences.messageFolding)
    {
        m_returnPosition.folded.clear();
        m_contextReturnPosition.folded.clear();
    }
    m_view.SetMessageFolding(m_preferences.messageFolding);
    m_preferences.attachmentDirectory = std::move(dialog.prefs.attachmentDirectory);
    m_preferences.attachmentDays = dialog.prefs.attachmentDays;
    m_preferences.attachmentProtection = dialog.prefs.attachmentProtection;
    auto& config = CConfig::Instance();
    auto settings = config.GetSettings();
    if (settings.fontFamily != dialog.fontFamily)
    {
        settings.fontFamily = dialog.fontFamily;
        config.SetSettings(settings);
        m_emojiPicker.Close();
        Theme::SetFontFamily(Utf8ToWide(dialog.fontFamily));
        ApplyTheme(true);
    }
    CheckSchedule();
    ShowRooms({}, true);
    const bool saved = SavePreferences();
    if (!m_converting)
        ConfigureAttachments(dialog.convert && saved);
    if (!saved && dialog.convert)
        Status(L"设置保存失败，已有附件缓存未转换，请重新保存", true);
}

void CMainDlg::ClearScreen()
{
    if (m_closing || m_room.roomId.empty() || !m_initial || m_search)
        return;
    m_view.ClearScreen();
    m_returnPosition = {};
    m_unseen = 0;
    Status(L"已清屏，本地缓存与服务器记录保留；重新进入会话可恢复查看");
}

void CMainDlg::CheckSchedule()
{
    if (!m_preferences.autoTheme)
        return;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    const bool dark = m_preferences.NightAt(now.wHour * 60 + now.wMinute);
    if (m_preferences.dark != dark)
    {
        m_preferences.dark = dark;
        m_emojiPicker.Close();
        ApplyTheme();
    }
}

void CMainDlg::ConfigureAttachments(bool convert)
{
    m_nextCleanup = GetTickCount64() + 3600000;
    const auto dir = Utf8ToWide(m_preferences.attachmentDirectory);
    if (m_converting)
        return;
    m_files.ConfigureCache(m_account, dir, m_preferences.attachmentDays, m_preferences.attachmentProtection);
    m_thumbnails.ConfigureCache(
        m_account, dir, m_preferences.attachmentDays, m_preferences.attachmentProtection, false);
    if (!convert)
        return;
    m_converting = true;
    Status(L"正在转换已有附件缓存…");
    // 两个 FIFO 队列都切换完毕后再扫描，避免旧的在途下载稍后又写入旧格式。
    m_thumbnails.CacheFolder(
        m_account, Bind([](CMainDlg& ui, const MediaQueue::Path& path) {
            if (path.empty())
            {
                ui.m_converting = false;
                return ui.Status(L"附件缓存转换未开始，请检查目录后重试", true);
            }
            ui.m_files.ConvertCache(
                ui.m_account, ui.Bind([](CMainDlg& owner, const AttachmentCache::Conversion& result) {
                    owner.m_converting = false;
                    if (!result.complete)
                        return owner.Status(L"附件缓存转换未完成，可在系统设置中重新勾选转换", true);
                    auto summary = L"已转换 " + std::to_wstring(result.converted) + L" 个附件缓存";
                    if (result.skipped)
                        summary += L"，跳过 " + std::to_wstring(result.skipped) + L" 项，请检查旧副本";
                    owner.Status(summary, result.skipped != 0);
                }));
        }));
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
        AllFiles,
        Export,
        Thumbnails,
        Hide,
        Settings,
        ClearView
    };

    if (m_menuOpen)
        return;
    const bool exporting = !!m_export;
    // 完整名称留给辅助技术；部分按钮只显示短标题，沿用同一条命令和可用条件。
    const ToolsMenu::Item items[] = {
        {Settings, L"系统设置", L'\ue713'},
        {AllFiles, L"打开所有会话的附件缓存文件夹", L'\ued25', L"全部附件", !m_account.empty()},
        {Export, exporting ? L"取消导出聊天记录" : L"导出全部会话聊天记录…", exporting ? L'\ue711' : L'\ue74e',
         exporting ? L"取消导出" : L"导出全部记录", exporting || !m_cacheBusy},
        {ClearView, L"清屏（当前会话）", L'\ue74d', nullptr, !m_room.roomId.empty() && m_initial && !m_search},
        {Alerts, L"桌面通知", L'\uea8f', nullptr, true, true, m_preferences.notifications},
        {DirectOnly, L"仅通知私聊", L'\ue77b', nullptr, true, false, m_preferences.directOnly},
        {ShowBody, L"通知显示发送者和消息内容", L'\ue8bd', L"通知中预览消息", true, false, m_preferences.previews},
        {Thumbnails, L"自动加载图片和视频缩略图", L'\ue8a9', L"自动加载缩略图", true, true, m_preferences.thumbnails},
        {Night, L"夜间模式", L'\ue708', nullptr, true, false, m_preferences.dark},
        {Wallpaper, L"选择聊天背景图…", L'\ue771'},
        {ResetWall, L"恢复默认背景", L'\ue777'},
        {Persist, L"在此电脑保留当前账号的消息缓存", L'\ue7b8', L"保留本机消息缓存", !m_cacheBusy && m_canPersist, true,
         m_persistent},
        {Clear, L"清空当前账号的消息缓存…", L'\ue74d', nullptr, !m_cacheBusy},
        {Diagnostics, L"诊断与转储…", L'\ue9d9', nullptr, true, true},
        {Hide, L"隐藏到托盘", L'\ue896'},
        {Exit, L"退出程序", L'\ue7e8'}};
    CRect pos;
    GetDlgItem(IDC_DIAGNOSTICS)->GetWindowRect(&pos);
    m_menuOpen = true;
    const auto cmd = ToolsMenu::Show(m_hWnd, pos, items);
    m_menuOpen = false;
    if (m_closing || !m_ready || !cmd)
        return;
    if (cmd == Settings)
        return SystemSettings();
    if (cmd == ClearView)
        return ClearScreen();
    if (cmd == Export)
    {
        // 菜单展开时导出可能已经完成，原来的“取消”不能变成发起新导出。
        if (exporting == !!m_export)
            ExportHistory(true);
        return;
    }
    if (cmd == AllFiles)
    {
        m_files.CacheFolder(m_account, Bind([](CMainDlg& ui, const MediaQueue::Path& folder) {
                                if (folder.empty() ||
                                    reinterpret_cast<INT_PTR>(::ShellExecuteW(
                                        ui.m_hWnd, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
                                    return ui.Status(L"无法打开附件缓存文件夹，请检查系统设置中的目录和权限", true);
                                ui.Status(L"已打开全部会话的本机附件缓存文件夹");
                            }));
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
            m_preferences.autoTheme = false;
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

    CancelExport();
    m_cacheBusy = true;
    if (m_context)
        CloseContext();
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

void CMainDlg::ApplyTheme(bool fontChanged)
{
    Theme::SetDark(m_preferences.dark);
    Theme::Apply(*this);
    if (fontChanged || !m_editFont.GetSafeHandle())
    {
        CreateShellFonts();
        m_formulaPreview.ResetFont();
    }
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
    m_view.RefreshTheme(fontChanged);
    if (fontChanged)
        Layout();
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
    if (m_context)
        CloseContext();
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
        m_searchSeen.clear();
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
