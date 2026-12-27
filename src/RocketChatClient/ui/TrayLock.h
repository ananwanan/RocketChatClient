#pragma once

class CWnd;

/// 本次登录的临时窗口锁。锁屏码只在当前进程中保存，解锁时清除。
class CTrayLock
{
public:
    CTrayLock() = default;
    ~CTrayLock();
    CTrayLock(const CTrayLock&) = delete;
    CTrayLock& operator=(const CTrayLock&) = delete;

    /// 当前是否需要输入锁屏码才能恢复聊天窗口。
    bool Locked() const { return m_bLocked; }

    /// 设置并确认新的临时数字码。取消或失败时不锁定。
    bool Lock(CWnd* owner);
    /// 验证临时数字码。取消或失败时继续锁定。
    bool Unlock(CWnd* owner);

private:
    class CCodeDlg;
    static constexpr int CODE_UNITS = 24;  // 含终止符和填充，长度是 Windows 内存保护块的整数倍。
    bool m_bLocked = false;
    wchar_t m_protectedCode[CODE_UNITS]{};
};
