#pragma once

#ifndef VC_EXTRALEAN
#define VC_EXTRALEAN            // 仅包含 Windows 头文件的常用部分，缩短编译时间
#endif

// 启用 Common Controls 6.0（视觉样式），MFC 应用必需
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#include <afxwin.h>             // MFC 核心与标准组件
#include <afxext.h>             // MFC 扩展
#include <afxcmn.h>             // 公共控件（CListCtrl 等）
#include <afxdialogex.h>        // CDialogEx
#include <afxwinappex.h>        // CWinAppEx
