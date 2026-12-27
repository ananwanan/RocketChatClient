#include "pch.h"
#include "TrayLock.h"
#include "Theme.h"
#include "resource.h"
#include <wincrypt.h>
#include <dpapi.h>
#include <algorithm>

#pragma comment(lib, "crypt32.lib")

class CTrayLock::CCodeDlg final : public CDialogEx
{
public:
    CCodeDlg(CTrayLock& lock, CWnd* owner)
        : CDialogEx(lock.Locked() ? IDD_TRAY_UNLOCK : IDD_TRAY_LOCK, owner),
          m_lock(lock)
    {
    }

private:
    CTrayLock& m_lock;
    static constexpr int MAX_DIGITS = 16;

    struct Code
    {
        wchar_t value[CODE_UNITS]{};

        ~Code() { SecureZeroMemory(value, sizeof(value)); }
    };

    BOOL OnInitDialog() override
    {
        CDialogEx::OnInitDialog();
        Theme::Apply(*this);
        // 多接收一位用于识别超长粘贴，不能把截断后的数字当作有效码。
        SendDlgItemMessage(IDC_LOCK_CODE, EM_SETLIMITTEXT, MAX_DIGITS + 1);
        if (!m_lock.Locked())
            SendDlgItemMessage(IDC_LOCK_CONFIRM, EM_SETLIMITTEXT, MAX_DIGITS + 1);
        GetDlgItem(IDC_LOCK_CODE)->SetFocus();
        return FALSE;
    }

    void ClearEdits()
    {
        SetDlgItemText(IDC_LOCK_CODE, L"");
        if (!m_lock.Locked())
            SetDlgItemText(IDC_LOCK_CONFIRM, L"");
    }

    void Fail(const wchar_t* hint)
    {
        SetDlgItemText(IDC_LOCK_HINT, hint);
        GetDlgItem(IDC_LOCK_CODE)->SetFocus();
    }

    void OnOK() override
    {
        Code entered, expected;
        static_assert(sizeof(entered.value) % CRYPTPROTECTMEMORY_BLOCK_SIZE == 0);
        const auto length = ::GetDlgItemTextW(m_hWnd, IDC_LOCK_CODE, entered.value, _countof(entered.value));
        if (!m_lock.Locked())
            ::GetDlgItemTextW(m_hWnd, IDC_LOCK_CONFIRM, expected.value, _countof(expected.value));
        ClearEdits();
        if (length < 6 || length > MAX_DIGITS ||
            !std::all_of(entered.value, entered.value + length, [](wchar_t c) { return c >= L'0' && c <= L'9'; }))
            return Fail(L"请使用 6 至 16 位数字。");

        // 只解密副本。校验失败或用户取消时，原有锁屏码始终保持加密。
        if (m_lock.Locked())
        {
            memcpy(expected.value, m_lock.m_protectedCode, sizeof(expected.value));
            if (!::CryptUnprotectMemory(expected.value, sizeof(expected.value), CRYPTPROTECTMEMORY_SAME_PROCESS))
                return Fail(L"无法验证锁屏码，请重试。");
        }
        unsigned difference = 0;
        for (size_t i = 0; i < _countof(entered.value); ++i)
            difference |= entered.value[i] ^ expected.value[i];
        if (difference)
            return Fail(m_lock.Locked() ? L"锁屏码不正确，请重新输入。" : L"两次输入的锁屏码不一致，请重新输入。");
        if (!m_lock.Locked())
        {
            if (!::CryptProtectMemory(entered.value, sizeof(entered.value), CRYPTPROTECTMEMORY_SAME_PROCESS))
                return Fail(L"无法保护锁屏码，聊天窗口未锁定。");
            memcpy(m_lock.m_protectedCode, entered.value, sizeof(entered.value));
        }
        EndDialog(IDOK);
    }

    void OnCancel() override
    {
        ClearEdits();
        CDialogEx::OnCancel();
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

BEGIN_MESSAGE_MAP(CTrayLock::CCodeDlg, CDialogEx)
    ON_WM_CTLCOLOR()
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDOK, IDCANCEL, &CCodeDlg::OnButtonDraw)
END_MESSAGE_MAP()

CTrayLock::~CTrayLock()
{
    SecureZeroMemory(m_protectedCode, sizeof(m_protectedCode));
}

bool CTrayLock::Lock(CWnd* owner)
{
    if (!m_bLocked && owner && owner->IsWindowEnabled())
        m_bLocked = CCodeDlg(*this, owner).DoModal() == IDOK;
    return m_bLocked;
}

bool CTrayLock::Unlock(CWnd* owner)
{
    if (m_bLocked && owner && owner->IsWindowEnabled() && CCodeDlg(*this, owner).DoModal() == IDOK)
    {
        SecureZeroMemory(m_protectedCode, sizeof(m_protectedCode));
        m_bLocked = false;
    }
    return !m_bLocked;
}
