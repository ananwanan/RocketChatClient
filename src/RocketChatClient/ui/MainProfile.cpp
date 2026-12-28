#include "pch.h"
#include "MainDlg.h"
#include "Theme.h"
#include "TextConv.h"
#include <algorithm>
#include <gdiplus.h>
#include <string_view>

namespace
{
constexpr const char* presence[] = {"online", "away", "busy", "offline"};
constexpr const wchar_t* labels[] = {L"在线", L"离开", L"忙碌", L"隐身"};
constexpr UINT STATUS_FIRST = 2001;
constexpr UINT STATUS_LAST = STATUS_FIRST + _countof(presence) - 1;
constexpr int CARD_WIDTH = 348, CARD_HEIGHT = 376;

// 两种模式共享头像、资料头和底部操作。联系人名片只读，不能触发自己的资料保存请求。
class CProfileDlg final : public CDialogEx
{
public:
    CProfileDlg(CWnd* owner, User user, const std::string& server)
        : CDialogEx(IDD_PROFILE, owner),
          m_user(std::move(user)),
          m_server(Utf8ToWide(server))
    {
    }

    std::function<void(const std::wstring&)> loadAvatar;
    std::function<void(const std::string&, const std::string&, MediaQueue::PreviewPtr)> save;
    std::function<bool(HWND, const std::wstring&)> copyUsername;
    std::function<void(const std::wstring&)> startChat;  // 仅用于悬停名片，投递到主窗口后再切换会话。
    bool canWrite = true;
    std::wstring verifiedName;
    MediaQueue::Pixels current;
    MediaQueue::PreviewPtr picture;

    /// 将悬停名片贴近当前行，右侧空间不足时改用左侧，避开任务栏。
    void ShowBeside(const CRect& anchor)
    {
        MONITORINFO monitor{sizeof(MONITORINFO)};
        if (!::GetMonitorInfo(::MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST), &monitor))
            return;
        const auto& work = monitor.rcWork;
        constexpr int GAP = 6;
        const auto right = work.right - anchor.right;
        const auto x =
            right >= CARD_WIDTH + GAP || right >= anchor.left - work.left
                ? anchor.right + GAP
                : anchor.left - CARD_WIDTH - GAP;
        SetWindowPos(
            &wndTop, std::clamp(x, work.left, (std::max)(work.left, work.right - CARD_WIDTH)),
            std::clamp(anchor.top, work.top, (std::max)(work.top, work.bottom - CARD_HEIGHT)), 0, 0,
            SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE);
    }

    void Ready(const User& user)
    {
        m_user = user;
        Invalidate(FALSE);
        if (copyUsername)
        {
            GetDlgItem(IDC_PROFILE_PICK)->EnableWindow(!m_user.username.empty());
            SetDlgItemText(IDC_PROFILE_HINT, L"");
            return;
        }
        SetDlgItemText(IDC_PROFILE_SIGNATURE, Utf8ToWide(user.statusText).c_str());
        for (int i = 0; i < _countof(presence); ++i)
            if (user.status == presence[i])
                m_index = i;
        CheckRadioButton(STATUS_FIRST, STATUS_LAST, STATUS_FIRST + m_index);
        EnableEditing(true);
        SetDlgItemText(IDC_PROFILE_HINT, L"头像支持 PNG、JPEG，最大 4 MiB。\r\n选择忙碌状态将暂停通知。");
    }

    void EnableEditing(bool enable)
    {
        for (auto& button : m_status)
            button.EnableWindow(enable);
        for (int id : {IDC_PROFILE_PICK, IDC_PROFILE_SIGNATURE, IDOK})
            GetDlgItem(id)->EnableWindow(enable);
    }

    void SetPreview(const MediaQueue::PreviewPtr& image)
    {
        if (!GetSafeHwnd())
            return;
        if (image->error.empty())
        {
            picture = image;
            Invalidate(FALSE);
            SetDlgItemText(IDC_PROFILE_HINT, L"这是新头像的预览。点击“保存”后同步到服务器。");
        }
        else
            SetDlgItemText(IDC_PROFILE_HINT, Utf8ToWide(image->error).c_str());
        GetDlgItem(IDC_PROFILE_PICK)->EnableWindow(TRUE);
        GetDlgItem(IDOK)->EnableWindow(TRUE);
    }

    void Finish(bool ok, const std::wstring& message)
    {
        if (!GetSafeHwnd())
            return;
        if (ok)
        {
            EndDialog(IDOK);
            return;
        }
        SetDlgItemText(IDC_PROFILE_HINT, message.c_str());
        EnableEditing(true);
    }

private:
    User m_user;
    std::wstring m_server;
    CFont m_heading;
    CBrush m_cardBrush, m_fieldBrush;
    CButton m_status[_countof(presence)];
    int m_index = 0;

    BOOL OnInitDialog() override
    {
        CDialogEx::OnInitDialog();
        const bool contact = !!copyUsername;
        ModifyStyle(WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, WS_CLIPCHILDREN);
        ModifyStyleEx(WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE, startChat ? WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW : 0);
        SetWindowPos(
            nullptr, 0, 0, CARD_WIDTH, CARD_HEIGHT, SWP_NOMOVE | SWP_NOZORDER | SWP_FRAMECHANGED | SWP_NOACTIVATE);
        CRgn corners;
        if (corners.CreateRoundRectRgn(0, 0, CARD_WIDTH + 1, CARD_HEIGHT + 1, 18, 18) && SetWindowRgn(corners, FALSE))
            corners.Detach();
        if (!startChat)
            CenterWindow();
        // 模板保留可键盘操作的原生按钮和文本框，其他字段统一绘制。
        for (auto child = GetWindow(GW_CHILD); child; child = child->GetNextWindow())
        {
            const int id = child->GetDlgCtrlID();
            if (id != IDOK && id != IDCANCEL && id != IDC_PROFILE_PICK && id != IDC_PROFILE_HINT &&
                (contact || id != IDC_PROFILE_SIGNATURE))
                child->ShowWindow(SW_HIDE);
        }
        if (!contact)
        {
            for (int i = 0; i < _countof(m_status); ++i)
            {
                const int x = 92 + i * 60;
                const auto group = i == 0 ? WS_GROUP | WS_TABSTOP : 0;
                m_status[i].Create(
                    labels[i], WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | BS_PUSHLIKE | group,
                    CRect(x, 116, x + 56, 148), this, STATUS_FIRST + i);
            }
        }
        Theme::Apply(*this);
        LOGFONT font{};
        if (auto base = Theme::GetBodyFont())
            base->GetLogFont(&font);
        font.lfHeight = -20;
        font.lfWeight = FW_SEMIBOLD;
        m_heading.CreateFontIndirect(&font);
        m_cardBrush.CreateSolidBrush(Theme::Panel);
        m_fieldBrush.CreateSolidBrush(Theme::Surface);
        GetDlgItem(IDC_PROFILE_PICK)->MoveWindow(20, 318, 108, 36);
        GetDlgItem(IDCANCEL)->MoveWindow(136, 318, 90, 36);
        GetDlgItem(IDOK)->MoveWindow(234, 318, 94, 36);
        GetDlgItem(IDC_PROFILE_HINT)->MoveWindow(20, contact ? 279 : 240, 308, contact ? 30 : 58);
        if (contact)
        {
            SetWindowText(L"联系人资料");
            SetDlgItemText(IDC_PROFILE_PICK, L"复制用户名");
            SetDlgItemText(IDCANCEL, L"关闭");
            SetDlgItemText(IDOK, L"发消息");
            GetDlgItem(IDC_PROFILE_PICK)->EnableWindow(!m_user.username.empty());
            GetDlgItem(IDOK)->EnableWindow(canWrite);
            if (!startChat)
                GetDlgItem(canWrite ? IDOK : IDCANCEL)->SetFocus();
            return FALSE;
        }
        auto signature = GetDlgItem(IDC_PROFILE_SIGNATURE);
        signature->ModifyStyleEx(WS_EX_CLIENTEDGE, 0, SWP_FRAMECHANGED);
        signature->ModifyStyle(WS_BORDER, 0, SWP_FRAMECHANGED);
        signature->MoveWindow(102, 181, 216, 22);
        SendDlgItemMessage(IDC_PROFILE_SIGNATURE, EM_SETLIMITTEXT, 256);
        EnableEditing(false);
        SetDlgItemText(IDC_PROFILE_HINT, L"正在读取当前账号的个人信息…");
        return TRUE;
    }

    void OnOK() override
    {
        if (!GetDlgItem(IDOK)->IsWindowEnabled())
            return;
        if (startChat)
            return startChat(verifiedName);
        if (copyUsername)
            return EndDialog(IDOK);
        CString text;
        GetDlgItemText(IDC_PROFILE_SIGNATURE, text);
        EnableEditing(false);
        SetDlgItemText(IDC_PROFILE_HINT, L"正在保存…");
        save(presence[m_index], WideToUtf8(text.GetString()), picture);
    }

    void OnCancel() override
    {
        if (!startChat)
            return CDialogEx::OnCancel();
        ShowWindow(SW_HIDE);
    }

    afx_msg int OnMouseActivate(CWnd* desktop, UINT hit, UINT message)
    {
        return startChat ? MA_NOACTIVATE : CDialogEx::OnMouseActivate(desktop, hit, message);
    }

    afx_msg void OnPick()
    {
        if (copyUsername)
        {
            const bool ok = copyUsername(m_hWnd, Utf8ToWide(m_user.username));
            SetDlgItemText(IDC_PROFILE_HINT, ok ? L"已复制用户名" : L"无法访问剪贴板，请重试。");
            return;
        }
        CFileDialog dialog(
            TRUE, nullptr, nullptr, OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR,
            L"头像图片 (*.png;*.jpg;*.jpeg)|*.png;*.jpg;*.jpeg||", this);
        if (dialog.DoModal() != IDOK)
            return;
        GetDlgItem(IDC_PROFILE_PICK)->EnableWindow(FALSE);
        GetDlgItem(IDOK)->EnableWindow(FALSE);
        SetDlgItemText(IDC_PROFILE_HINT, L"正在读取图片…");
        loadAvatar(dialog.GetPathName().GetString());
    }

    afx_msg void OnStatus(UINT id)
    {
        m_index = static_cast<int>(id - STATUS_FIRST);
        for (auto& button : m_status)
            button.Invalidate(FALSE);
    }

    afx_msg void OnLButtonDown(UINT flags, CPoint point)
    {
        if (startChat || point.y >= 100)
            return CDialogEx::OnLButtonDown(flags, point);
        ClientToScreen(&point);
        SendMessage(WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(point.x, point.y));
    }

    afx_msg BOOL OnEraseBkgnd(CDC*) { return TRUE; }

    void DrawBanner(HDC dc)
    {
        Gdiplus::Graphics g(dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        const auto start = Theme::Dark ? Gdiplus::Color(26, 170, 191, 221) : Gdiplus::Color(26, 46, 119, 215);
        Gdiplus::LinearGradientBrush gradient(
            Gdiplus::Point(0, 0), Gdiplus::Point(0, 104), start,
            Gdiplus::Color(0, start.GetR(), start.GetG(), start.GetB()));
        g.FillRectangle(&gradient, 0, 0, CARD_WIDTH, 104);
        Gdiplus::GraphicsPath wave;
        wave.AddBezier(0, 2, 160, 118, 242, -5, CARD_WIDTH, 40);
        wave.AddBezier(CARD_WIDTH, 40, 244, -25, 177, 114, 0, 2);
        Gdiplus::SolidBrush sheen(Gdiplus::Color(Theme::Dark ? 7 : 74, 255, 255, 255));
        g.FillPath(&sheen, &wave);
    }

    afx_msg void OnPaint()
    {
        CPaintDC dc(this);
        CRect box;
        GetClientRect(&box);
        const auto hdc = dc.GetSafeHdc();
        dc.FillSolidRect(box, Theme::Dark ? RGB(70, 70, 70) : Theme::Border);
        box.DeflateRect(1, 1);
        Theme::Round(hdc, box, 9, Theme::Panel);
        DrawBanner(hdc);
        const int saved = dc.SaveDC();
        dc.SetBkMode(TRANSPARENT);
        auto line = [&](std::wstring_view text, int x, int top, COLORREF color, int height = 26) {
            CRect area(x, top, CARD_WIDTH - 20, top + height);
            dc.SetTextColor(color);
            dc.DrawText(
                text.data(), static_cast<int>(text.size()), area,
                DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        };

        const auto& pixels = picture ? picture->pixels : current;
        const auto name = Utf8ToWide(m_user.displayName.empty() ? m_user.username : m_user.displayName);
        const CRect avatar(20, 26, 84, 90);
        dc.SelectObject(&m_heading);
        if (!pixels.empty())
            Theme::Avatar(hdc, avatar, pixels);
        else
        {
            Theme::Round(hdc, avatar, 32, Theme::AvatarColor(m_user.userId.empty() ? m_user.username : m_user.userId));
            const auto initial = name.empty() ? L"?" : name.substr(0, IS_HIGH_SURROGATE(name.front()) ? 2 : 1);
            CRect area(avatar);
            dc.SetTextColor(RGB(255, 255, 255));
            dc.DrawText(initial.c_str(), area, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }
        line(name, 100, 31, Theme::Ink, 29);
        dc.SelectObject(Theme::GetBodyFont());
        line(m_user.username.empty() ? L"" : Utf8ToWide("@" + m_user.username), 100, 59, Theme::Secondary);

        if (copyUsername)
        {
            const auto& status = m_user.status;
            const auto color =
                status == "online" ? RGB(52, 187, 112)
                : status == "away" ? RGB(237, 166, 53)
                : status == "busy"
                    ? RGB(237, 88, 80)
                    : Theme::Secondary;
            const auto label =
                status == "online" ? L"在线"
                : status == "away" ? L"离开"
                : status == "busy" ? L"忙碌"
                : status == "offline"
                    ? L"离线"
                    : L"未知";
            line(L"状态", 20, 108, Theme::Secondary);
            Theme::Round(hdc, CRect(100, 116, 110, 126), 5, color);
            line(label, 118, 108, Theme::Ink);
            line(L"用户 ID", 20, 146, Theme::Secondary);
            line(m_user.userId.empty() ? L"未提供" : Utf8ToWide(m_user.userId), 100, 146, Theme::Ink);
            line(L"服务器", 20, 184, Theme::Secondary);
            line(m_server, 100, 184, Theme::Ink);
            line(L"签名", 20, 222, Theme::Secondary);
            CRect signature(100, 226, CARD_WIDTH - 20, 277);
            dc.SetTextColor(m_user.statusText.empty() ? Theme::Secondary : Theme::Ink);
            dc.DrawText(
                m_user.statusText.empty() ? L"暂无签名" : Utf8ToWide(m_user.statusText).c_str(), signature,
                DT_NOPREFIX | DT_WORDBREAK | DT_EDITCONTROL | DT_END_ELLIPSIS);
        }
        else
        {
            line(L"在线状态", 20, 119, Theme::Secondary);
            line(L"个人签名", 20, 178, Theme::Secondary);
            Theme::Round(hdc, CRect(92, 171, CARD_WIDTH - 20, 211), 8, Theme::Surface);
        }
        dc.RestoreDC(saved);
    }

    afx_msg void OnButtonDraw(UINT id, NMHDR* header, LRESULT* result)
    {
        const auto& draw = *reinterpret_cast<NMCUSTOMDRAW*>(header);
        *result = CDRF_DODEFAULT;
        if (draw.dwDrawStage != CDDS_PREPAINT)
            return;
        const bool enabled = !!::IsWindowEnabled(header->hwndFrom);
        const bool active = enabled && (id == IDOK || id == STATUS_FIRST + m_index);
        const bool hot = enabled && (draw.uItemState & (CDIS_HOT | CDIS_SELECTED));
        const bool focus = (draw.uItemState & CDIS_FOCUS) && !(SendMessage(WM_QUERYUISTATE) & UISF_HIDEFOCUS);
        const auto edge = focus ? Theme::Accent : Theme::Dark ? RGB(86, 86, 86) : Theme::Border;
        const auto back = active ? Theme::Primary : hot ? Theme::Selected : Theme::Panel;
        const auto ink = !enabled ? Theme::Secondary : active ? RGB(255, 255, 255) : Theme::Ink;
        CRect area(draw.rc);
        auto* dc = CDC::FromHandle(draw.hdc);
        const int saved = dc->SaveDC();
        dc->FillSolidRect(area, Theme::Panel);
        if (!active || focus)
        {
            Theme::Round(draw.hdc, area, 9, edge);
            area.DeflateRect(1, 1);
        }
        Theme::Round(draw.hdc, area, 8, back);
        CString caption;
        GetDlgItemText(id, caption);
        dc->SelectObject(Theme::GetBodyFont());
        dc->SetTextColor(ink);
        dc->SetBkMode(TRANSPARENT);
        dc->DrawText(caption, area, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        dc->RestoreDC(saved);
        *result = CDRF_SKIPDEFAULT;
    }

    afx_msg HBRUSH OnCtlColor(CDC* dc, CWnd* wnd, UINT type)
    {
        const auto brush = CDialogEx::OnCtlColor(dc, wnd, type);
        if (!wnd || !m_cardBrush.GetSafeHandle())
            return brush;
        const bool field = wnd->GetDlgCtrlID() == IDC_PROFILE_SIGNATURE;
        dc->SetTextColor(field ? Theme::Ink : Theme::Secondary);
        dc->SetBkColor(field ? Theme::Surface : Theme::Panel);
        return static_cast<HBRUSH>((field ? m_fieldBrush : m_cardBrush).GetSafeHandle());
    }
    DECLARE_MESSAGE_MAP()
};

BEGIN_MESSAGE_MAP(CProfileDlg, CDialogEx)
    ON_BN_CLICKED(IDC_PROFILE_PICK, &CProfileDlg::OnPick)
    ON_CONTROL_RANGE(BN_CLICKED, STATUS_FIRST, STATUS_LAST, &CProfileDlg::OnStatus)
    ON_WM_CTLCOLOR()
    ON_WM_PAINT()
    ON_WM_ERASEBKGND()
    ON_WM_MOUSEACTIVATE()
    ON_WM_LBUTTONDOWN()
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDOK, IDCANCEL, &CProfileDlg::OnButtonDraw)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDC_PROFILE_PICK, IDC_PROFILE_PICK, &CProfileDlg::OnButtonDraw)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, STATUS_FIRST, STATUS_LAST, &CProfileDlg::OnButtonDraw)
END_MESSAGE_MAP()
}

void CMainDlg::ShowContactCard(User peer, const CRect* anchor)
{
    if (!m_ready || m_closing || m_room.roomId.empty() || m_denied)
        return;
    const bool fromGroup = !peer.userId.empty() || !peer.username.empty();
    if (anchor && (!m_drawer.IsOpen() || m_hoverCard || !fromGroup))
        return;
    if (!anchor)
        CloseMembers();
    const auto id = m_room.roomId;
    if (!fromGroup)
    {
        peer.displayName = m_room.DisplayName();
        peer.userId = m_room.peerId;
        peer.username = m_room.peerUsername;
        if (peer.username.empty())
            for (const auto& name : m_room.usernames)
                if (name != m_self.username)
                    peer.username = name;
        const auto presenceIt = m_presence.find(id);
        peer.status = presenceIt == m_presence.end() ? m_room.presence : presenceIt->second;
    }
    auto page = std::make_shared<CProfileDlg>(this, peer, m_api->GetServerUrl());
    page->copyUsername = &CMainDlg::CopyText;
    page->canWrite = !m_room.encrypted && !fromGroup;
    if (auto cached = m_view.FindAvatar(peer.userId))
        page->current = *cached;
    // 名片、成员列表和房间必须仍是发起查询时的那一个，防止迟到的应答更新下一张名片。
    auto active =
        [weak = std::weak_ptr<CProfileDlg>(page), epoch = m_epoch](CMainDlg& ui) -> std::shared_ptr<CProfileDlg> {
        auto dlg = weak.lock();
        if (!dlg || !dlg->GetSafeHwnd())
            return {};
        if (dlg->startChat && (ui.m_epoch != epoch || ui.m_hoverCard != dlg || !dlg->IsWindowVisible() ||
                               !ui.m_drawer.IsOpen() || ui.m_denied || ui.m_closing))
            return {};
        return dlg;
    };
    if (anchor)
    {
        // Bind 将点击投递到主窗口，避免在按钮通知栈内销毁控件。
        page->startChat = Bind([active](CMainDlg& ui, const std::wstring& name) {
            auto dlg = active(ui);
            if (!dlg || ui.m_room.encrypted || name.empty() || dlg->verifiedName != name)
                return;
            ui.ShowDrawer(false);
            ui.StartDirect(name);
        });
        if (!page->Create(IDD_PROFILE, this))
            return;
        m_hoverCard = page;
        page->ShowBeside(*anchor);
    }
    if (!peer.userId.empty() || !peer.username.empty())
    {
        m_api->Profile(
            peer.userId, peer.username, Bind([active, peer, fromGroup](CMainDlg& ui, const Action& result) {
                auto dlg = active(ui);
                if (result.sessionInvalid && dlg && !dlg->startChat)
                    dlg->EndDialog(IDCANCEL);
                if (ui.Invalid(result.sessionInvalid) || !dlg)
                    return;
                auto user = result.user;
                if (!result.success || user.userId.empty() ||
                    (!peer.userId.empty()
                         ? user.userId != peer.userId
                         : _wcsicmp(Utf8ToWide(user.username).c_str(), Utf8ToWide(peer.username).c_str()) != 0))
                {
                    dlg->SetDlgItemText(IDC_PROFILE_HINT, L"暂时只能显示会话中的资料");
                    return;
                }
                // 群聊中的旧用户名可能已经变更，只用 users.info 按 ID 确认的当前用户名发起私聊。
                if (fromGroup && !peer.userId.empty() && user.userId != ui.m_self.userId && !user.username.empty() &&
                    !ui.m_denied && !ui.m_room.encrypted)
                {
                    dlg->verifiedName = Utf8ToWide(user.username);
                    dlg->GetDlgItem(IDOK)->EnableWindow(TRUE);
                }
                // users.info 的可见字段取决于对方资料的访问权限。
                if (user.username.empty())
                    user.username = peer.username;
                if (user.displayName.empty())
                    user.displayName = peer.displayName;
                if (user.status.empty())
                    user.status = peer.status;
                dlg->Ready(user);
                if (!dlg->current.empty() || user.username.empty())
                    return;
                ui.m_images.Avatar(
                    ui.m_api->GetSession(), user.userId, user.username,
                    ui.Bind([active](CMainDlg& owner, const MediaQueue::Pixels& pixels) {
                        if (auto card = active(owner))
                        {
                            card->current = pixels;
                            card->Invalidate(FALSE);
                        }
                    }));
            }));
    }
    if (anchor)
        return;
    // 窗口打开期间可能发生权限回收或会话切换，只把焦点交给原会话。
    if (page->DoModal() != IDOK || m_closing || !m_ready || m_denied || m_room.encrypted || m_room.roomId != id)
        return;
    if (m_drawer.IsOpen())
        ShowDrawer(false);
    if (fromGroup && !page->verifiedName.empty())
        return StartDirect(page->verifiedName);
    if (m_search || m_searchBar)
        return OnButton(IDC_RETURN_CHAT);
    if (m_compose.IsWindowEnabled())
        m_compose.SetFocus();
}

void CMainDlg::EditProfile()
{
    if (m_profileBusy || m_closing)
        return;
    auto page = std::make_shared<CProfileDlg>(this, m_self, m_api->GetServerUrl());
    if (auto cached = m_view.FindAvatar(m_self.userId))
        page->current = *cached;
    std::weak_ptr<CProfileDlg> weak(page);
    page->loadAvatar = [this, weak](const std::wstring& path) {
        m_files.LoadAvatar(path, Bind([weak](CMainDlg&, const MediaQueue::PreviewPtr& data) {
                               if (auto dlg = weak.lock())
                                   dlg->SetPreview(data);
                           }));
    };
    page->save = [this, weak](const std::string& status, const std::string& signature, MediaQueue::PreviewPtr image) {
        m_profileBusy = true;
        Controls();
        const bool changed = m_self.status != status || m_self.statusText != signature;
        auto finish = [weak](CMainDlg& ui, bool ok, const std::wstring& message) {
            ui.m_profileBusy = false;
            ui.Controls();
            ui.Status(message, !ok);
            if (auto dlg = weak.lock())
                dlg->Finish(ok, message);
        };
        // 两个 REST 写操作不具备事务性。部分成功时保留已保存的状态，允许单独重试头像。
        auto next = [changed, status, signature, image, finish, weak](CMainDlg& ui, const Action& result) {
            if (result.sessionInvalid)
            {
                if (auto dlg = weak.lock(); dlg && dlg->GetSafeHwnd())
                    dlg->EndDialog(IDCANCEL);
            }
            if (ui.Invalid(result.sessionInvalid))
                return;
            if (!result.success)
                return finish(ui, false, L"状态或签名保存失败  " + Utf8ToWide(result.error));
            if (ui.m_self.status != status)
                ui.m_statusAlias = TrayMenu::Command::None;
            ui.m_self.status = status;
            ui.ReconcileFlashes();
            ui.m_self.statusText = signature;
            ui.GetDlgItem(IDC_PROFILE)->Invalidate(FALSE);
            if (!image)
                return finish(ui, true, L"个人信息已保存");
            ui.m_files.SetAvatar(
                ui.m_api->GetSession(), image, ui.Bind([finish, changed, image](CMainDlg& owner, const Action& a) {
                    if (!a.success)
                    {
                        std::wstring note = changed ? L"状态和签名已保存，头像上传失败  " : L"头像上传失败  ";
                        return finish(owner, false, note + Utf8ToWide(a.error));
                    }
                    owner.m_view.Avatar(owner.m_self.userId, image->pixels);
                    owner.GetDlgItem(IDC_PROFILE)->Invalidate(FALSE);
                    finish(owner, true, L"个人信息已保存");
                }));
        };
        if (changed)
            m_api->SetStatus(status, signature, Bind(next));
        else
        {
            Action unchanged;
            unchanged.success = true;
            next(*this, unchanged);
        }
    };

    m_api->GetMe(Bind([weak](CMainDlg& ui, const MeOutcome& out) {
        auto dlg = weak.lock();
        if (out.sessionInvalid && dlg && dlg->GetSafeHwnd())
            dlg->EndDialog(IDCANCEL);
        if (ui.Invalid(out.sessionInvalid) || !dlg || !dlg->GetSafeHwnd())
            return;
        if (out.status != MeStatus::Success || out.user.userId != ui.m_self.userId)
        {
            dlg->SetDlgItemText(IDC_PROFILE_HINT, L"无法加载个人信息，请稍后重新打开。");
            return;
        }
        if (ui.m_self.status != out.user.status)
            ui.m_statusAlias = TrayMenu::Command::None;
        ui.m_self = out.user;
        ui.ReconcileFlashes();
        dlg->Ready(ui.m_self);
        ui.m_images.Avatar(
            ui.m_api->GetSession(), ui.m_self.userId, ui.m_self.username,
            ui.Bind([weak](CMainDlg&, const MediaQueue::Pixels& pixels) {
                if (auto dialog = weak.lock(); dialog && dialog->GetSafeHwnd())
                {
                    dialog->current = pixels;
                    dialog->Invalidate(FALSE);
                }
            }));
    }));
    page->DoModal();
}
