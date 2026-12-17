#pragma once
#include <windows.h>
#include <string>
#include <vector>

static const UINT WM_APP_COMMIT_DIRECT = WM_APP + 101;
static const UINT WM_APP_FLUSH_COMMIT = WM_APP + 102;
static const UINT WM_APP_DEFERRED_SYNC = WM_APP + 103;

class IPreeditHostCallbacks {
public:
    virtual ~IPreeditHostCallbacks() = default;
    virtual void OnHostCommitDirect(const std::wstring& text) = 0;
    virtual void OnHostFlushCommit() = 0;
    virtual void OnHostDeferredSync() = 0;
};

struct CandidateSnapshot {
    std::vector<std::wstring> items;
    int selectedIdx = 0;
    int curPage = 0;
    int totalPages = 0;
    bool active = false;
};

class PreeditWindow {
public:
    PreeditWindow(HINSTANCE hInst, IPreeditHostCallbacks* cb);
    ~PreeditWindow();

    bool Create();
    void Destroy();

    // Message-only HWND on the TSF thread (invisible, zero DWM/DirectX presence)
    HWND GetHwnd() const { return m_msgHwnd; }

    // Ultra-fast non-blocking update: writes shared memory & posts WM_OVERLAY_SYNC to MspyNoInlineTray.exe.
    // Zero windows and zero background threads created inside the target game/app!
    RECT UpdateAndShow(const std::wstring& text, LONG caretPos, const RECT& targetCaretRect, bool gameUnifiedMode);
    void UpdateCandidates(const CandidateSnapshot& snap);
    void Hide(bool fullHideWindow = false);

    bool IsVisible() const { return m_wantVisible; }
    RECT GetLastRect() const { return m_targetRect; }

private:
    static LRESULT CALLBACK MsgWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT HandleMsgWnd(UINT msg, WPARAM wp, LPARAM lp);

    bool EnsureIpcConnected();
    void CloseIpc();
    void PushShmState(bool visible);

    // Fallback in-process plain opaque popup (only used if MspyNoInlineTray.exe is not running)
    static LRESULT CALLBACK FallbackWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void ShowFallbackWindow();
    void HideFallbackWindow();
    void PaintFallback(HDC hdc);

    HINSTANCE m_hInst = nullptr;
    IPreeditHostCallbacks* m_cb = nullptr;
    HWND m_msgHwnd = nullptr;

    // Out-of-process IPC to MspyNoInlineTray.exe
    HANDLE m_hMap = nullptr;
    struct OverlayShmData* m_shm = nullptr;
    HWND m_remoteHostHwnd = nullptr;
    bool m_usingRemote = false;

    // Fallback in-process opaque popup (only if Tray is closed)
    HWND m_fallbackHwnd = nullptr;
    HFONT m_fallbackFont = nullptr;

    // Cached state
    std::wstring m_text;
    LONG m_caretPos = 0;
    CandidateSnapshot m_cand;
    RECT m_lastAnchor = { 0, 0, 0, 0 };
    RECT m_targetRect = { 0, 0, 0, 0 };
    RECT m_workArea = { 0, 0, 1920, 1080 };
    int m_physX = 200;
    int m_physY = 200;
    UINT m_dpi = 96;
    int m_fontSize = 15;
    bool m_dark = false;
    bool m_wantVisible = false;
    bool m_gameMode = false;
};
