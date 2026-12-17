#pragma once
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string>
#include "guids.h"

struct Settings {
    bool enabled = true;
    bool forceNativeUI = true;
    bool debugLog = false;
    int fontSize = 15;
    int theme = 0; // 0 = auto (follow Windows light/dark), 1 = light, 2 = dark
};

inline Settings LoadSettings() {
    Settings s;
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegSettingsPath, 0, KEY_READ, &hk) == ERROR_SUCCESS) {
        DWORD val = 0, cb = sizeof(DWORD);
        if (RegQueryValueExW(hk, L"Enabled", nullptr, nullptr, (LPBYTE)&val, &cb) == ERROR_SUCCESS)
            s.enabled = (val != 0);
        cb = sizeof(DWORD);
        if (RegQueryValueExW(hk, L"ForceNativeUI", nullptr, nullptr, (LPBYTE)&val, &cb) == ERROR_SUCCESS)
            s.forceNativeUI = (val != 0);
        cb = sizeof(DWORD);
        if (RegQueryValueExW(hk, L"DebugLog", nullptr, nullptr, (LPBYTE)&val, &cb) == ERROR_SUCCESS)
            s.debugLog = (val != 0);
        cb = sizeof(DWORD);
        if (RegQueryValueExW(hk, L"FontSize", nullptr, nullptr, (LPBYTE)&val, &cb) == ERROR_SUCCESS && val >= 10 && val <= 40)
            s.fontSize = (int)val;
        cb = sizeof(DWORD);
        if (RegQueryValueExW(hk, L"Theme", nullptr, nullptr, (LPBYTE)&val, &cb) == ERROR_SUCCESS)
            s.theme = (int)val;
        RegCloseKey(hk);
    }
    return s;
}

inline bool IsEnabledQuick() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegSettingsPath, 0, KEY_READ, &hk) != ERROR_SUCCESS)
        return true; // default enabled when installed
    DWORD val = 1, cb = sizeof(DWORD);
    RegQueryValueExW(hk, L"Enabled", nullptr, nullptr, (LPBYTE)&val, &cb);
    RegCloseKey(hk);
    return val != 0;
}

inline bool IsForceNativeUIQuick() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegSettingsPath, 0, KEY_READ, &hk) != ERROR_SUCCESS)
        return true; // default enabled
    DWORD val = 1, cb = sizeof(DWORD);
    RegQueryValueExW(hk, L"ForceNativeUI", nullptr, nullptr, (LPBYTE)&val, &cb);
    RegCloseKey(hk);
    return val != 0;
}

inline bool IsDebugLogEnabled() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegSettingsPath, 0, KEY_READ, &hk) != ERROR_SUCCESS)
        return false;
    DWORD val = 0, cb = sizeof(DWORD);
    RegQueryValueExW(hk, L"DebugLog", nullptr, nullptr, (LPBYTE)&val, &cb);
    RegCloseKey(hk);
    return val != 0;
}

inline bool IsSystemDarkTheme() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        0, KEY_READ, &hk) == ERROR_SUCCESS) {
        DWORD val = 1, cb = sizeof(DWORD);
        RegQueryValueExW(hk, L"AppsUseLightTheme", nullptr, nullptr, (LPBYTE)&val, &cb);
        RegCloseKey(hk);
        return val == 0;
    }
    return false;
}

struct CachedConfig {
    Settings settings;
    bool darkTheme = false;
    ULONGLONG lastRefreshMs = 0;
};

inline const CachedConfig& GetCachedConfig() {
    thread_local CachedConfig cache{};
    ULONGLONG now = GetTickCount64();
    if (cache.lastRefreshMs == 0 || (now - cache.lastRefreshMs) >= 1000) {
        cache.settings = LoadSettings();
        cache.darkTheme = IsSystemDarkTheme();
        cache.lastRefreshMs = now;
    }
    return cache;
}

inline bool IsEnabledFast() { return GetCachedConfig().settings.enabled; }
inline bool IsForceNativeUIFast() { return GetCachedConfig().settings.forceNativeUI; }
inline bool IsDebugLogFast() { return GetCachedConfig().settings.debugLog; }

inline void DebugLog(const char* fmt, ...) {
    if (!IsDebugLogFast()) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    wchar_t procPath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, procPath, MAX_PATH);
    const wchar_t* procName = wcsrchr(procPath, L'\\');
    procName = procName ? procName + 1 : procPath;

    char procUtf8[128] = {};
    WideCharToMultiByte(CP_UTF8, 0, procName, -1, procUtf8, sizeof(procUtf8), nullptr, nullptr);

    char line[1280];
    SYSTEMTIME st{};
    GetLocalTime(&st);
    int len = snprintf(line, sizeof(line), "[%02d:%02d:%02d.%03d][%s:%lu:%lu] %s\r\n",
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        procUtf8, GetCurrentProcessId(), GetCurrentThreadId(), buf);

    wchar_t tempDir[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tempDir) > 0) {
        std::wstring path = std::wstring(tempDir) + L"mspy_no_inline.log";
        HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(h, line, (DWORD)len, &written, nullptr);
            CloseHandle(h);
        }
    }
}

inline std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), (int)ws.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string out(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), (int)ws.size(), &out[0], n, nullptr, nullptr);
    return out;
}
