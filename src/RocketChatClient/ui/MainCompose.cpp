#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include "Theme.h"
#include <algorithm>
#include <cwctype>

namespace
{
constexpr UINT_PTR FORMULA_TIMER = 0x4350;

class CSendImageDlg final : public CDialogEx
{
public:
    explicit CSendImageDlg(CWnd* parent) : CDialogEx(IDD_SEND_IMAGE, parent) {}

    std::wstring target, filename;
    CString caption;

private:
    BOOL OnInitDialog() override
    {
        CDialogEx::OnInitDialog();
        Theme::Apply(*this);
        SetDlgItemText(IDC_IMAGE_TARGET, target.c_str());
        SetDlgItemText(IDC_IMAGE_FILENAME, filename.c_str());
        SendDlgItemMessage(IDC_IMAGE_CAPTION, EM_SETLIMITTEXT, 65535);
        SetDlgItemText(IDC_IMAGE_CAPTION, caption);
        GetDlgItem(IDC_IMAGE_CAPTION)->SetFocus();
        SendDlgItemMessage(IDC_IMAGE_CAPTION, EM_SETSEL, -1, -1);
        CenterWindow();
        return FALSE;
    }

    void OnOK() override
    {
        GetDlgItemText(IDC_IMAGE_CAPTION, caption);
        CDialogEx::OnOK();
    }

    afx_msg HBRUSH OnCtlColor(CDC* dc, CWnd* wnd, UINT type)
    {
        return Theme::ControlColor(dc, type, CDialogEx::OnCtlColor(dc, wnd, type));
    }

    afx_msg void OnButtonDraw(UINT, NMHDR* header, LRESULT* result)
    {
        *result = Theme::DrawButton(*reinterpret_cast<NMCUSTOMDRAW*>(header));
    }
    DECLARE_MESSAGE_MAP()
};

BEGIN_MESSAGE_MAP(CSendImageDlg, CDialogEx)
    ON_WM_CTLCOLOR()
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDOK, IDCANCEL, &CSendImageDlg::OnButtonDraw)
END_MESSAGE_MAP()
}

void CMainDlg::Emoji()
{
    CloseMembers();
    m_emojiPicker.Open(*this, *GetDlgItem(IDC_EMOJI), [this, epoch = m_epoch](const std::wstring& symbol) {
        if (epoch == m_epoch)
            Insert(symbol);
    });
}

void CMainDlg::Insert(const std::wstring& value)
{
    if (m_closing || m_denied || m_room.encrypted || m_search || m_room.roomId.empty())
        return;
    auto edit = GetDlgItem(IDC_COMPOSE);
    edit->SetFocus();
    edit->SendMessage(EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(value.c_str()));
    edit->SendMessage(EM_SCROLLCARET);
}

void CMainDlg::Mention(const std::string& username)
{
    if (m_search)
        CancelSearch();
    const auto text = Text(IDC_COMPOSE);
    DWORD pos = 0;
    SendDlgItemMessage(IDC_COMPOSE, EM_GETSEL, reinterpret_cast<WPARAM>(&pos));
    std::wstring token = pos && pos <= text.size() && !iswspace(text[pos - 1]) ? L" @" : L"@";
    if (!username.empty())
        token += Utf8ToWide(username) + L" ";
    Insert(token);
}

bool CMainDlg::MentionToken(int& start, int& end, std::wstring& filter) const
{
    if (m_search || m_denied || m_room.encrypted || m_room.roomId.empty() ||
        (m_room.type == Channel::TYPE_DIRECT && m_room.usernames.size() <= 2))
        return false;
    DWORD a = 0, b = 0;
    ::SendDlgItemMessage(m_hWnd, IDC_COMPOSE, EM_GETSEL, reinterpret_cast<WPARAM>(&a), reinterpret_cast<LPARAM>(&b));
    const auto text = Text(IDC_COMPOSE);
    if (!a || a != b || b > text.size())
        return false;
    end = static_cast<int>(b);
    start = end;
    while (start > 0 && end - start <= 80)
    {
        const wchar_t ch = text[--start];
        if (ch == L'@')
        {
            if (start && (iswalnum(text[start - 1]) || wcschr(L"._-@", text[start - 1])))
                return false;
            filter = text.substr(start + 1, end - start - 1);
            return true;
        }
        if (iswspace(ch) || wcschr(L",;:()[]/\\，。！？", ch))
            break;
    }
    return false;
}

void CMainDlg::CloseMembers()
{
    ++m_memberTicket;
    m_memberDue = m_memberMore = 0;
    m_memberFetching = false;
    if (m_members.GetSafeHwnd())
        m_members.ShowWindow(SW_HIDE);
}

void CMainDlg::OnComposeChanged()
{
    if (!m_ready || m_closing)
        return;
    CaptureDraft();
    // 连续输入只排版最后一份草稿，保留原生编辑框的选区、撤销和输入法状态。
    m_compose.SetTimer(FORMULA_TIMER, 120, nullptr);
    CloseMembers();
    int start, end;
    if (MentionToken(start, end, m_memberFilter))
        m_memberDue = GetTickCount64() + 160;
}

void CMainDlg::QueueDraft(const std::string& room, std::string text)
{
    if (room.empty())
        return;
    m_savedDrafts[room] = {std::move(text), ++m_draftSequence};
    m_touchedDrafts.insert(room);
    m_dirtyDrafts.insert(room);
    m_draftDue = GetTickCount64() + 500;
}

void CMainDlg::CaptureDraft()
{
    if (m_room.roomId.empty() || !m_compose.GetSafeHwnd())
        return;
    auto& draft = m_drafts[m_room.roomId];
    auto value = Text(IDC_COMPOSE);
    if (draft.text == value)
        return;
    draft.text = std::move(value);
    // 编辑、引用与线程模式有服务端目标，不能在下次登录时降级成普通消息。
    if (draft.mode.empty() && !m_room.encrypted)
        QueueDraft(m_room.roomId, WideToUtf8(draft.text));
}

void CMainDlg::FlushDrafts()
{
    m_draftDue = 0;
    auto dirty = std::move(m_dirtyDrafts);
    m_dirtyDrafts.clear();
    for (const auto& room : dirty)
    {
        const auto& draft = m_savedDrafts.at(room);
        m_draftStore.Save(
            room, draft.text, Bind([room, version = draft.version](CMainDlg& ui, const DraftStore::Result& result) {
                const auto it = ui.m_savedDrafts.find(room);
                if (it == ui.m_savedDrafts.end() || it->second.version != version)
                    return;
                if (!result.success)
                {
                    ui.m_dirtyDrafts.insert(room);
                    ui.m_draftDue = GetTickCount64() + 5000;
                    if (!ui.m_draftSaveError)
                        ui.Status(L"草稿保存失败，将自动重试；退出前请复制需要保留的内容", true);
                    ui.m_draftSaveError = true;
                }
                else
                    ui.m_draftSaveError = false;
            }));
    }
}

void CMainDlg::FinishDraft(const Pending& pending)
{
    const auto it = m_savedDrafts.find(pending.room);
    if (pending.draftVersion && it != m_savedDrafts.end() && it->second.version == pending.draftVersion)
    {
        QueueDraft(pending.room, {});
        FlushDrafts();
    }
}

void CMainDlg::RestoreDrafts(const DraftStore::Result& result)
{
    for (const auto& [room, text] : result.drafts)
    {
        // 即使本次编辑结果为空，也不能让迟到的读取恢复已清空的旧草稿。
        if (m_touchedDrafts.contains(room))
            continue;
        auto& draft = m_drafts[room];
        if (!draft.mode.empty() || !draft.text.empty() || (room == m_room.roomId && m_room.encrypted))
            continue;
        m_savedDrafts[room] = {text, ++m_draftSequence};
        draft.text = Utf8ToWide(text);
        if (room == m_room.roomId)
            Set(IDC_COMPOSE, draft.text);
    }
    if (!result.success)
        Status(L"部分本地草稿无法读取，已保留可恢复内容", true);
}

void CMainDlg::PositionMembers()
{
    CRect compose;
    GetDlgItem(IDC_COMPOSE)->GetWindowRect(compose);
    ScreenToClient(compose);
    const int height = (std::min)(8, m_members.GetCount()) * m_members.GetItemHeight(0) + 6;
    m_members.SetWindowPos(
        &wndTop, compose.left, (std::max)(4, static_cast<int>(compose.top) - height - 4),
        (std::min)(360, compose.Width()), height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void CMainDlg::FetchMembers(int offset)
{
    m_memberDue = 0;
    int start, end;
    if (!MentionToken(start, end, m_memberFilter) || m_memberFetching)
        return;
    m_memberFetching = true;
    m_api->Members(
        m_room, WideToUtf8(m_memberFilter), offset,
        Bind([ticket = ++m_memberTicket, offset](CMainDlg& ui, const Api::MemberPage& page) {
            if (ui.Invalid(page.sessionInvalid) || ticket != ui.m_memberTicket)
                return;
            ui.m_memberFetching = false;
            int start, end;
            std::wstring token;
            if (!ui.MentionToken(start, end, token) || token != ui.m_memberFilter)
                return ui.CloseMembers();
            auto& names = ui.m_memberNames;
            auto& list = ui.m_members;
            if (!offset)
            {
                names.clear();
                list.ResetContent();
            }
            else if (ui.m_memberMore)
                list.DeleteString(list.GetCount() - 1);
            const int before = list.GetCount();
            auto add = [&](const User& u) {
                if (u.username.empty() || u.userId == ui.m_self.userId || u.username == ui.m_self.username ||
                    u.username.find_first_of(" \t\r\n@") != std::string::npos ||
                    std::find(names.begin(), names.end(), u.username) != names.end())
                    return;
                auto label = L"@" + Utf8ToWide(u.username);
                if (!u.displayName.empty() && u.displayName != u.username)
                    label += L"   ·   " + Utf8ToWide(u.displayName);
                if (list.AddString(label.c_str()) >= 0)
                    names.push_back(u.username);
            };
            if (page.success)
                for (const auto& user : page.users)
                    add(user);
            else if (!offset)
            {
                // 部分部署不允许读取完整成员列表，保留历史发言人候选。
                CString needle(token.c_str());
                needle.MakeLower();
                for (const auto& message : ui.m_pager.Messages())
                {
                    CString label(Utf8ToWide(message.sender.username + " " + message.sender.displayName).c_str());
                    label.MakeLower();
                    if (needle.IsEmpty() || label.Find(needle) >= 0)
                        add(message.sender);
                }
                ui.Status(L"暂时无法读取成员列表，仅列出已加载的发言人");
            }
            ui.m_memberMore = page.more && (!offset || list.GetCount() > before) ? page.nextOffset : 0;
            if (ui.m_memberMore)
                list.AddString(L"更多成员…");
            if (list.GetCount() == 0)
                return ui.CloseMembers();
            list.SetCurSel((std::min)(before, list.GetCount() - 1));
            ui.PositionMembers();
        }));
}

void CMainDlg::AcceptMention()
{
    const int index = m_members.GetCurSel();
    if (index == LB_ERR || m_memberFetching)
        return;
    GetDlgItem(IDC_COMPOSE)->SetFocus();
    if (index == static_cast<int>(m_memberNames.size()) && m_memberMore)
        return FetchMembers(m_memberMore);
    int start, end;
    std::wstring token;
    if (index >= static_cast<int>(m_memberNames.size()) || !MentionToken(start, end, token) || token != m_memberFilter)
        return CloseMembers();
    const auto name = m_memberNames[index];
    CloseMembers();
    SendDlgItemMessage(IDC_COMPOSE, EM_SETSEL, start, end);
    Insert(L"@" + Utf8ToWide(name) + L" ");
}

void CMainDlg::ConfirmImage(Pending p)
{
    const auto epoch = m_epoch;
    // 编辑、引用、线程回复有独立的发送语义，不把这些草稿带到普通图片消息。
    const auto original = m_drafts[p.room].mode.empty() ? Text(IDC_COMPOSE) : std::wstring();
    CSendImageDlg dialog(this);
    dialog.target = L"发送到 " + p.label;
    dialog.filename = p.clipboard ? L"剪贴板图片" : p.file;
    dialog.caption = original.c_str();
    if (dialog.DoModal() != IDOK || m_closing || m_epoch != epoch || m_denied || m_search || m_room.encrypted)
        return;
    if (!CString(dialog.caption).Trim().IsEmpty())
    {
        dialog.caption.Replace(L"\r\n", L"\n");
        p.text = WideToUtf8(dialog.caption.GetString());
    }
    if (!p.text.empty() && !original.empty() && original == Text(IDC_COMPOSE))
    {
        CaptureDraft();
        p.draftVersion = m_savedDrafts[p.room].version;
        FlushDrafts();
        m_drafts[p.room].text.clear();
        Set(IDC_COMPOSE, L"");
    }
    Submit(std::move(p));
}

bool CMainDlg::PasteAttachment()
{
    if (m_room.roomId.empty() || m_closing || m_denied || m_room.encrypted || m_search)
        return false;
    const auto epoch = m_epoch;
    const UINT png = ::RegisterClipboardFormatW(L"PNG");
    std::vector<std::wstring> files;
    auto image = std::make_shared<MediaQueue::PreviewData>();
    constexpr size_t limit = 64ull * 1024 * 1024;
    {
        if (!::OpenClipboard(m_hWnd))
            return false;

        struct Guard
        {
            ~Guard() { ::CloseClipboard(); }
        } guard;

        if (auto drop = static_cast<HDROP>(::GetClipboardData(CF_HDROP)))
        {
            const UINT count = DragQueryFileW(drop, 0xffffffff, nullptr, 0);
            for (UINT i = 0; i < count; ++i)
            {
                const auto n = DragQueryFileW(drop, i, nullptr, 0);
                std::wstring path(n + 1, 0);
                if (!DragQueryFileW(drop, i, path.data(), n + 1))
                    continue;
                path.resize(n);
                files.emplace_back(std::move(path));
            }
            // CF_HDROP 由剪贴板持有，不能 DragFinish。
        }
        else if (png && ::IsClipboardFormatAvailable(png))
        {
            auto block = ::GetClipboardData(png);
            auto n = ::GlobalSize(block);
            if (n && n <= limit)
            {
                image->bytes.resize(n);
                if (auto data = ::GlobalLock(block))
                {
                    memcpy(image->bytes.data(), data, n);
                    ::GlobalUnlock(block);
                }
                else
                    image->bytes.clear();
            }
        }
        else if (
            !::IsClipboardFormatAvailable(CF_BITMAP) && !::IsClipboardFormatAvailable(CF_DIB) &&
            !::IsClipboardFormatAvailable(CF_DIBV5))
            return false;
        if (files.empty() && image->bytes.empty())
        {
            // 由系统把 DIB / DIBV5 转成位图，避免手工解析不可信的调色板和行跨度。
            auto bitmap = static_cast<HBITMAP>(::GetClipboardData(CF_BITMAP));
            BITMAP bm{};
            if (bitmap && ::GetObject(bitmap, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0 &&
                bm.bmWidth <= 16384 && bm.bmHeight <= 16384 && 4ull * bm.bmWidth * bm.bmHeight <= limit)
            {
                BITMAPINFO info{};
                info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                info.bmiHeader.biPlanes = 1;
                info.bmiHeader.biBitCount = 32;
                info.bmiHeader.biWidth = image->width = bm.bmWidth;
                image->height = bm.bmHeight;
                info.bmiHeader.biHeight = -bm.bmHeight;
                image->pixels.resize(4ull * bm.bmWidth * bm.bmHeight);
                CClientDC dc(this);
                if (::GetDIBits(dc.GetSafeHdc(), bitmap, 0, bm.bmHeight, image->pixels.data(), &info, DIB_RGB_COLORS) !=
                    bm.bmHeight)
                    image->pixels.clear();
            }
        }
    }
    if (m_epoch != epoch || m_closing)
        return true;
    if (!files.empty())
    {
        for (auto& file : files)
        {
            if (m_closing || epoch != m_epoch)
                break;
            Upload(file, false);
        }
        return true;
    }
    if (image->pixels.empty() && image->bytes.empty())
    {
        Status(L"无法读取剪贴板图片，可能超过 64 MiB", true);
        return true;
    }
    Pending p;
    p.clipboard = image;
    p.file = L"clipboard.png";
    p.room = m_room.roomId;
    p.label = CChannelListCtrl::FormatName(m_room);
    ConfirmImage(std::move(p));
    return true;
}

LRESULT CMainDlg::ComposeEdit::WindowProc(UINT message, WPARAM wp, LPARAM lp)
{
    // 多行编辑框收到 WM_SETTEXT 时不会发送 EN_CHANGE。切换会话、编辑和发送清空时立即同步。
    if (message == WM_SETTEXT || (message == WM_TIMER && wp == FORMULA_TIMER))
    {
        // 恢复长草稿时，原生编辑框会在 WM_SETTEXT 内同步重画浅色滚动条。
        const bool batch = message == WM_SETTEXT && Theme::Dark && IsWindowVisible();
        if (batch)
            SetRedraw(FALSE);
        const auto result = message == WM_SETTEXT ? CEdit::WindowProc(message, wp, lp) : 0;
        if (batch)
        {
            SetRedraw(TRUE);
            RedrawWindow(nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME);
        }
        KillTimer(FORMULA_TIMER);
        auto owner = static_cast<CMainDlg*>(GetParent());
        if (message == WM_SETTEXT && owner && owner->m_ready && !owner->m_closing)
            owner->CaptureDraft();
        if (owner && owner->m_ready && !owner->m_closing && owner->m_formulaPreview.SetDraft(owner->Text(IDC_COMPOSE)))
            owner->Layout();
        return result;
    }
    if ((message == WM_PASTE || message == WM_CONTEXTMENU) && IsWindowEnabled())
    {
        auto owner = static_cast<CMainDlg*>(GetParent());
        if (message == WM_PASTE && owner && owner->m_ready && owner->PasteAttachment())
            return 0;
        if (message == WM_CONTEXTMENU && owner && owner->m_ready &&
            (::IsClipboardFormatAvailable(CF_HDROP) || ::IsClipboardFormatAvailable(CF_BITMAP) ||
             ::IsClipboardFormatAvailable(::RegisterClipboardFormatW(L"PNG"))))
        {
            CPoint pt(lp);
            if (pt == CPoint(-1, -1))
            {
                pt = GetCaretPos();
                ClientToScreen(&pt);
            }
            CMenu menu;
            menu.CreatePopupMenu();
            int begin{}, end{};
            GetSel(begin, end);
            const UINT selected = MF_STRING | (begin == end ? MF_GRAYED : 0);
            menu.AppendMenu(MF_STRING | (CanUndo() ? 0 : MF_GRAYED), WM_UNDO, L"撤销");
            menu.AppendMenu(selected, WM_CUT, L"剪切");
            menu.AppendMenu(selected, WM_COPY, L"复制");
            menu.AppendMenu(MF_STRING, WM_PASTE, L"粘贴图片或文件…\tCtrl+V");
            menu.AppendMenu(MF_STRING, EM_SETSEL, L"全选");
            const auto epoch = owner->m_epoch;
            const auto action = menu.TrackPopupMenu(TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, this);
            if (epoch != owner->m_epoch || owner->m_closing || !GetSafeHwnd())
                return 0;
            if (action == EM_SETSEL)
                SetSel(0, -1);
            else if (action)
                SendMessage(action);
            return 0;
        }
    }
    return CEdit::WindowProc(message, wp, lp);
}
