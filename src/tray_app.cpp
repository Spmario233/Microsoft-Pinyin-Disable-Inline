#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <shellapi.h>
#include <string>
#include "guids.h"
#include "log.h"
#include "tray_overlay.h"

static const UINT WM_TRAYICON = WM_APP + 1;
static const UINT ID_TRAY_TOGGLE = 1001;
static const UINT ID_FORCE_NATIVE_UI = 1002;
static const UINT ID_TOGGLE_REGISTER = 1003;
static const UINT ID_THEME_AUTO = 1010;
static const UINT ID_THEME_LIGHT = 1011;
static const UINT ID_THEME_DARK = 1012;
static const UINT ID_FONT_13 = 1020;
static const UINT ID_FONT_15 = 1021;
static const UINT ID_FONT_18 = 1022;
static const UINT ID_FONT_22 = 1023;
static const UINT ID_AUTORUN = 1030;
static const UINT ID_DEBUGLOG = 1031;
static const UINT ID_EXIT = 1099;

static const wchar_t* const kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* const kRunValue = L"MspyNoInlineTray";

static HWND g_hwnd = nullptr;
static NOTIFYICONDATAW g_nid{};
static HICON g_iconEnabled = nullptr;
static HICON g_iconPaused = nullptr;
static HICON g_iconUnregistered = nullptr;

static std::wstring GetExeDir() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s(path);
    size_t pos = s.find_last_of(L"\\/");
    return (pos != std::wstring::npos) ? s.substr(0, pos) : L".";
}

static bool IsTsfRegistered() {
    wchar_t clsidStr[64] = {};
    if (StringFromGUID2(CLSID_MspyNoInline, clsidStr, 64) == 0) return false;
    std::wstring keyPath = std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + clsidStr + L"\\InprocServer32";
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, keyPath.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &hk) == ERROR_SUCCESS) {
        RegCloseKey(hk);
        return true;
    }
    return false;
}

static bool CanWriteSystemRegistry() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\CLSID", 0, KEY_WRITE | KEY_WOW64_64KEY, &hk) == ERROR_SUCCESS) {
        RegCloseKey(hk);
        return true;
    }
    return false;
}

static bool RunProcessSilent(const std::wstring& exePath, const std::wstring& args) {
    std::wstring cmdLine = L"\"" + exePath + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exePath.c_str(), cmdLine.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    WaitForSingleObject(pi.hProcess, 15000);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return exitCode == 0;
}

static bool ExecuteRegistrationChange(bool wantRegister) {
    wchar_t winDir[MAX_PATH] = {};
    GetWindowsDirectoryW(winDir, MAX_PATH);
    std::wstring dir = GetExeDir();
    std::wstring dll64 = dir + L"\\MspyNoInline_x64.dll";
    std::wstring dll32 = dir + L"\\MspyNoInline_x86.dll";
    std::wstring reg64 = std::wstring(winDir) + L"\\System32\\regsvr32.exe";
    std::wstring reg32 = std::wstring(winDir) + L"\\SysWOW64\\regsvr32.exe";
    std::wstring flag = wantRegister ? L"/s " : L"/s /u ";

    bool ok64 = RunProcessSilent(reg64, flag + L"\"" + dll64 + L"\"");
    bool ok32 = true;
    if (GetFileAttributesW(dll32.c_str()) != INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(reg32.c_str()) != INVALID_FILE_ATTRIBUTES) {
        ok32 = RunProcessSilent(reg32, flag + L"\"" + dll32 + L"\"");
    }
    return ok64 && ok32 && (IsTsfRegistered() == wantRegister);
}

static bool RequestRegistrationToggle(bool wantRegister) {
    bool ok = false;
    if (CanWriteSystemRegistry()) {
        ok = ExecuteRegistrationChange(wantRegister);
    } else {
        wchar_t exePath[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.hwnd = g_hwnd;
        sei.lpVerb = L"runas";
        sei.lpFile = exePath;
        sei.lpParameters = wantRegister ? L"--register" : L"--unregister";
        sei.nShow = SW_HIDE;
        if (ShellExecuteExW(&sei) && sei.hProcess) {
            WaitForSingleObject(sei.hProcess, 20000);
            CloseHandle(sei.hProcess);
            ok = (IsTsfRegistered() == wantRegister);
        }
    }
    if (!wantRegister && ok) {
        // Also clear per-user TSF TIP cache under current non-elevated user profile
        wchar_t clsidStr[64] = {};
        if (StringFromGUID2(CLSID_MspyNoInline, clsidStr, 64) > 0) {
            std::wstring tipKey = std::wstring(L"Software\\Microsoft\\CTF\\TIP\\") + clsidStr;
            RegDeleteTreeW(HKEY_CURRENT_USER, tipKey.c_str());
        }
    }
    return ok;
}

static void ShowTrayBalloon(const wchar_t* title, const wchar_t* text) {
    g_nid.uFlags = NIF_INFO;
    wcsncpy_s(g_nid.szInfoTitle, title, _TRUNCATE);
    wcsncpy_s(g_nid.szInfo, text, _TRUNCATE);
    g_nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void WriteDwordSetting(const wchar_t* name, DWORD val) {
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegSettingsPath, 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(hk, name, 0, REG_DWORD, (const BYTE*)&val, sizeof(DWORD));
        RegCloseKey(hk);
    }
}

static bool IsAutorunEnabled() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &hk) != ERROR_SUCCESS) return false;
    DWORD type = 0, cb = 0;
    bool ok = (RegQueryValueExW(hk, kRunValue, nullptr, &type, nullptr, &cb) == ERROR_SUCCESS && cb > 0);
    RegCloseKey(hk);
    return ok;
}

static void SetAutorunEnabled(bool enable) {
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
        if (enable) {
            wchar_t path[MAX_PATH] = {};
            GetModuleFileNameW(nullptr, path, MAX_PATH);
            std::wstring cmd = std::wstring(L"\"") + path + L"\"";
            RegSetValueExW(hk, kRunValue, 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
        } else {
            RegDeleteValueW(hk, kRunValue);
        }
        RegCloseKey(hk);
    }
}

static HICON CreateBadgeIcon(COLORREF bg, const wchar_t* glyph) {
    const int sz = 32;
    HDC hScreen = GetDC(nullptr);
    HDC hMem = CreateCompatibleDC(hScreen);

    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = sz;
    bi.bV5Height = -sz;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    void* bits = nullptr;
    HBITMAP hColor = CreateDIBSection(hScreen, (BITMAPINFO*)&bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HBITMAP hMask = CreateBitmap(sz, sz, 1, 1, nullptr);
    HGDIOBJ hOld = SelectObject(hMem, hColor);

    RECT rc = { 0, 0, sz, sz };
    HBRUSH hBr = CreateSolidBrush(bg);
    FillRect(hMem, &rc, hBr);
    DeleteObject(hBr);

    HFONT hFont = CreateFontW(-20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    HGDIOBJ hOldF = SelectObject(hMem, hFont);
    SetBkMode(hMem, TRANSPARENT);
    SetTextColor(hMem, RGB(255, 255, 255));
    DrawTextW(hMem, glyph, 1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hMem, hOldF);
    DeleteObject(hFont);

    // Ensure full alpha on all pixels
    if (bits) {
        DWORD* px = (DWORD*)bits;
        for (int i = 0; i < sz * sz; ++i) px[i] |= 0xFF000000;
    }

    SelectObject(hMem, hOld);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = hColor;
    ii.hbmMask = hMask;
    HICON hIcon = CreateIconIndirect(&ii);

    DeleteObject(hColor);
    DeleteObject(hMask);
    DeleteDC(hMem);
    ReleaseDC(nullptr, hScreen);
    return hIcon;
}

static void UpdateTrayIcon() {
    bool registered = IsTsfRegistered();
    Settings s = LoadSettings();
    if (!registered) {
        g_nid.hIcon = g_iconUnregistered;
        wcsncpy_s(g_nid.szTip, L"微软拼音非内嵌预编辑 - 已停用注册（反作弊兼容模式）", _TRUNCATE);
    } else if (s.enabled) {
        g_nid.hIcon = g_iconEnabled;
        wcsncpy_s(g_nid.szTip, L"微软拼音非内嵌预编辑 - 已启用", _TRUNCATE);
    } else {
        g_nid.hIcon = g_iconPaused;
        wcsncpy_s(g_nid.szTip, L"微软拼音非内嵌预编辑 - 已暂停", _TRUNCATE);
    }
    g_nid.uFlags = NIF_ICON | NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void ShowContextMenu(HWND hwnd) {
    bool registered = IsTsfRegistered();
    Settings s = LoadSettings();
    HMENU hMenu = CreatePopupMenu();

    AppendMenuW(hMenu, MF_STRING | (registered && s.enabled ? MF_CHECKED : 0) | (!registered ? MF_GRAYED : 0),
        ID_TRAY_TOGGLE,
        !registered ? L"启用非内嵌预编辑 (已停用系统注册)"
            : (s.enabled ? L"启用非内嵌预编辑 (当前已启用)" : L"启用非内嵌预编辑 (当前已暂停)"));
    AppendMenuW(hMenu, MF_STRING | (s.forceNativeUI ? MF_CHECKED : 0) | (!registered ? MF_GRAYED : 0),
        ID_FORCE_NATIVE_UI,
        L"屏蔽游戏内接管（强制显示原生候选框）");
    AppendMenuW(hMenu, MF_STRING | (!registered ? MF_CHECKED : 0), ID_TOGGLE_REGISTER,
        !registered
            ? L"停用系统注册 / 反作弊兼容模式 (当前已停用，点击恢复)"
            : L"停用系统注册 / 反作弊兼容模式 (防 EA Javelin 等拦截)");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    HMENU hTheme = CreatePopupMenu();
    AppendMenuW(hTheme, MF_STRING | (s.theme == 0 ? MF_CHECKED : 0), ID_THEME_AUTO, L"跟随系统 (自动)");
    AppendMenuW(hTheme, MF_STRING | (s.theme == 1 ? MF_CHECKED : 0), ID_THEME_LIGHT, L"浅色模式");
    AppendMenuW(hTheme, MF_STRING | (s.theme == 2 ? MF_CHECKED : 0), ID_THEME_DARK, L"深色模式");
    AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)hTheme, L"预编辑框主题");

    HMENU hFont = CreatePopupMenu();
    AppendMenuW(hFont, MF_STRING | (s.fontSize == 13 ? MF_CHECKED : 0), ID_FONT_13, L"较小 (13)");
    AppendMenuW(hFont, MF_STRING | (s.fontSize == 15 ? MF_CHECKED : 0), ID_FONT_15, L"标准 (15)");
    AppendMenuW(hFont, MF_STRING | (s.fontSize == 18 ? MF_CHECKED : 0), ID_FONT_18, L"较大 (18)");
    AppendMenuW(hFont, MF_STRING | (s.fontSize == 22 ? MF_CHECKED : 0), ID_FONT_22, L"特大 (22)");
    AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)hFont, L"预编辑框字号");

    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING | (IsAutorunEnabled() ? MF_CHECKED : 0), ID_AUTORUN, L"开机自动启动托盘");
    AppendMenuW(hMenu, MF_STRING | (s.debugLog ? MF_CHECKED : 0), ID_DEBUGLOG, L"开启调试日志");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, ID_EXIT, L"退出托盘图标");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(hMenu, TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(hMenu);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    static UINT s_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (msg == s_taskbarCreated && s_taskbarCreated != 0) {
        UpdateTrayIcon();
        g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        return 0;
    }

    switch (msg) {
    case WM_TRAYICON:
        if (lp == WM_RBUTTONUP || lp == WM_LBUTTONUP || lp == WM_CONTEXTMENU) {
            ShowContextMenu(hwnd);
        }
        return 0;
    case WM_COMMAND: {
        UINT id = LOWORD(wp);
        Settings s = LoadSettings();
        switch (id) {
        case ID_TRAY_TOGGLE:
            WriteDwordSetting(L"Enabled", s.enabled ? 0 : 1);
            UpdateTrayIcon();
            break;
        case ID_FORCE_NATIVE_UI:
            WriteDwordSetting(L"ForceNativeUI", s.forceNativeUI ? 0 : 1);
            break;
        case ID_TOGGLE_REGISTER: {
            bool wantRegister = !IsTsfRegistered();
            if (RequestRegistrationToggle(wantRegister)) {
                UpdateTrayIcon();
                if (!wantRegister) {
                    ShowTrayBalloon(L"已进入反作弊兼容模式",
                        L"已停用系统 TSF 注册，新启动的 Apex Legends 等反作弊游戏将不再加载本组件。");
                } else {
                    ShowTrayBalloon(L"已恢复系统注册",
                        L"已重新启用微软拼音非内嵌预编辑，新打开的窗口和游戏会立即生效。");
                }
            }
            break;
        }
        case ID_THEME_AUTO:  WriteDwordSetting(L"Theme", 0); break;
        case ID_THEME_LIGHT: WriteDwordSetting(L"Theme", 1); break;
        case ID_THEME_DARK:  WriteDwordSetting(L"Theme", 2); break;
        case ID_FONT_13:     WriteDwordSetting(L"FontSize", 13); break;
        case ID_FONT_15:     WriteDwordSetting(L"FontSize", 15); break;
        case ID_FONT_18:     WriteDwordSetting(L"FontSize", 18); break;
        case ID_FONT_22:     WriteDwordSetting(L"FontSize", 22); break;
        case ID_AUTORUN:     SetAutorunEnabled(!IsAutorunEnabled()); break;
        case ID_DEBUGLOG:    WriteDwordSetting(L"DebugLog", s.debugLog ? 0 : 1); break;
        case ID_EXIT:        DestroyWindow(hwnd); break;
        }
        return 0;
    }
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR lpCmdLine, int) {
    // Elevated helper modes invoked via ShellExecuteEx("runas")
    if (lpCmdLine && wcsstr(lpCmdLine, L"--unregister")) {
        return ExecuteRegistrationChange(false) ? 0 : 1;
    }
    if (lpCmdLine && wcsstr(lpCmdLine, L"--register")) {
        return ExecuteRegistrationChange(true) ? 0 : 1;
    }

    using SetDpiCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    auto setDpiCtx = (SetDpiCtxFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext");
    if (!setDpiCtx || !setDpiCtx(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        SetProcessDPIAware();
    }
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\MspyNoInlineTrayMutex");
    if (!hMutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    TrayOverlayHost overlayHost;
    overlayHost.Start(hInst);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"MspyNoInlineTrayWnd";
    RegisterClassExW(&wc);

    // Use a hidden top-level WS_POPUP window (NOT HWND_MESSAGE!) so Windows broadcasts
    // like TaskbarCreated reach WndProc whenever explorer.exe restarts.
    g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"MspyNoInlineTray", WS_POPUP,
        0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);
    if (g_hwnd) {
        UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        if (taskbarCreated) {
            ChangeWindowMessageFilterEx(g_hwnd, taskbarCreated, MSGFLT_ALLOW, nullptr);
        }
    }

    g_iconEnabled = CreateBadgeIcon(RGB(0, 120, 215), L"拼");
    g_iconPaused = CreateBadgeIcon(RGB(120, 120, 124), L"停");
    g_iconUnregistered = CreateBadgeIcon(RGB(202, 100, 16), L"盾");

    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    bool registered = IsTsfRegistered();
    Settings s = LoadSettings();
    if (!registered) {
        g_nid.hIcon = g_iconUnregistered;
        wcsncpy_s(g_nid.szTip, L"微软拼音非内嵌预编辑 - 已停用注册（反作弊兼容模式）", _TRUNCATE);
    } else if (s.enabled) {
        g_nid.hIcon = g_iconEnabled;
        wcsncpy_s(g_nid.szTip, L"微软拼音非内嵌预编辑 - 已启用", _TRUNCATE);
    } else {
        g_nid.hIcon = g_iconPaused;
        wcsncpy_s(g_nid.szTip, L"微软拼音非内嵌预编辑 - 已暂停", _TRUNCATE);
    }
    Shell_NotifyIconW(NIM_ADD, &g_nid);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    overlayHost.Stop();
    if (g_iconEnabled) DestroyIcon(g_iconEnabled);
    if (g_iconPaused) DestroyIcon(g_iconPaused);
    if (g_iconUnregistered) DestroyIcon(g_iconUnregistered);
    CloseHandle(hMutex);
    return 0;
}
