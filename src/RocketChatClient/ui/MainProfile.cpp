#include "pch.h"
#include "MainDlg.h"
#include "Theme.h"
#include "TextConv.h"
#include <algorithm>

namespace
{
constexpr const char* presence[] = {"online", "away", "busy", "offline"};

class CProfileDlg final : public CDialogEx
{
public:
    explicit CProfileDlg(CWnd* owner) : CDialogEx(IDD_PROFILE, owner) {}

    std::function<void(const std::wstring&)> loadAvatar;
    std::function<void(const std::string&, const std::string&, MediaQueue::PreviewPtr)> save;
    MediaQueue::Pixels current;
    MediaQueue::PreviewPtr picture;

    void Ready(const User& user)
    {
        const auto name = Utf8ToWide(user.displayName + "   @" + user.username);
        SetDlgItemText(IDC_PROFILE_NAME, name.c_str());
        SetDlgItemText(IDC_PROFILE_SIGNATURE, Utf8ToWide(user.statusText).c_str());
        int selected = 0;
        for (int i = 0; i < _countof(presence); ++i)
            if (user.status == presence[i])
                selected = i;
        SendDlgItemMessage(IDC_PROFILE_STATUS, CB_SETCURSEL, selected);
        EnableEditing(true);
        SetDlgItemText(IDC_PROFILE_HINT, L"头像支持 PNG、JPEG，最大 4 MiB。签名会显示在你的在线状态旁。");
    }

    void EnableEditing(bool enable)
    {
        for (int id : {IDC_PROFILE_PICK, IDC_PROFILE_STATUS, IDC_PROFILE_SIGNATURE, IDOK})
            GetDlgItem(id)->EnableWindow(enable);
    }

    void SetPreview(const MediaQueue::PreviewPtr& image)
    {
        if (!GetSafeHwnd())
            return;
        if (image->error.empty())
        {
            picture = image;
            GetDlgItem(IDC_PROFILE_AVATAR)->Invalidate();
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
    BOOL OnInitDialog() override
    {
        CDialogEx::OnInitDialog();
        Theme::Apply(*this);
        for (const auto label : {L"在线", L"离开", L"忙碌（暂停通知）", L"隐身"})
            SendDlgItemMessage(IDC_PROFILE_STATUS, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        SendDlgItemMessage(IDC_PROFILE_SIGNATURE, EM_SETLIMITTEXT, 256);
        EnableEditing(false);
        SetDlgItemText(IDC_PROFILE_HINT, L"正在读取当前账号的个人信息…");
        return TRUE;
    }

    void OnOK() override
    {
        if (!GetDlgItem(IDOK)->IsWindowEnabled())
            return;
        const auto index = SendDlgItemMessage(IDC_PROFILE_STATUS, CB_GETCURSEL);
        if (index < 0 || index >= _countof(presence))
            return;
        CString text;
        GetDlgItemText(IDC_PROFILE_SIGNATURE, text);
        EnableEditing(false);
        SetDlgItemText(IDC_PROFILE_HINT, L"正在保存…");
        save(presence[index], WideToUtf8(text.GetString()), picture);
    }

    afx_msg void OnPick()
    {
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

    afx_msg void OnDrawItem(int id, LPDRAWITEMSTRUCT item)
    {
        if (id != IDC_PROFILE_AVATAR)
            return CDialogEx::OnDrawItem(id, item);
        const auto& pixels = picture ? picture->pixels : current;
        CDC* dc = CDC::FromHandle(item->hDC);
        CRect box(item->rcItem);
        dc->FillSolidRect(box, Theme::Surface);
        const int diameter = (std::min)(box.Width(), box.Height());
        CRect rect(CPoint((box.Width() - diameter) / 2, (box.Height() - diameter) / 2), CSize(diameter, diameter));
        const int saved = dc->SaveDC();
        CRgn clip;
        clip.CreateEllipticRgnIndirect(rect);
        dc->SelectClipRgn(&clip);
        if (pixels.size() == 4 * MediaQueue::Side * MediaQueue::Side)
        {
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = MediaQueue::Side;
            info.bmiHeader.biHeight = -MediaQueue::Side;
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            dc->SetStretchBltMode(HALFTONE);
            ::StretchDIBits(
                item->hDC, rect.left, rect.top, diameter, diameter, 0, 0, MediaQueue::Side, MediaQueue::Side,
                pixels.data(), &info, DIB_RGB_COLORS, SRCCOPY);
        }
        else
        {
            dc->FillSolidRect(rect, Theme::Selected);
            Theme::Icon(item->hDC, rect, L'\uf007', Theme::Accent);
        }
        dc->RestoreDC(saved);
    }

    afx_msg void OnButtonDraw(UINT, NMHDR* header, LRESULT* result)
    {
        *result = Theme::DrawButton(*reinterpret_cast<NMCUSTOMDRAW*>(header));
    }

    afx_msg HBRUSH OnCtlColor(CDC* dc, CWnd* wnd, UINT type)
    {
        return Theme::ControlColor(dc, type, CDialogEx::OnCtlColor(dc, wnd, type));
    }
    DECLARE_MESSAGE_MAP()
};

BEGIN_MESSAGE_MAP(CProfileDlg, CDialogEx)
    ON_BN_CLICKED(IDC_PROFILE_PICK, &CProfileDlg::OnPick)
    ON_WM_CTLCOLOR()
    ON_WM_DRAWITEM()
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDOK, IDCANCEL, &CProfileDlg::OnButtonDraw)
END_MESSAGE_MAP()
}

void CMainDlg::EditProfile()
{
    if (m_profileBusy || m_closing)
        return;
    auto page = std::make_shared<CProfileDlg>(this);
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
            ui.m_self.status = status;
            ui.m_self.statusText = signature;
            if (!image)
                return finish(ui, true, L"个人信息已保存");
            ui.m_files.SetAvatar(
                ui.m_api->GetSession(), image, ui.Bind([finish, changed](CMainDlg& owner, const Action& a) {
                    if (!a.success)
                    {
                        std::wstring note = changed ? L"状态和签名已保存，头像上传失败  " : L"头像上传失败  ";
                        return finish(owner, false, note + Utf8ToWide(a.error));
                    }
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
        ui.m_self = out.user;
        dlg->Ready(ui.m_self);
        ui.m_images.Avatar(
            ui.m_api->GetSession(), ui.m_self.userId, ui.m_self.username,
            ui.Bind([weak](CMainDlg&, const MediaQueue::Pixels& pixels) {
                if (auto dialog = weak.lock(); dialog && dialog->GetSafeHwnd())
                {
                    dialog->current = pixels;
                    dialog->GetDlgItem(IDC_PROFILE_AVATAR)->Invalidate();
                }
            }));
    }));
    page->DoModal();
}
