#pragma once
#include <windows.h>

class TrayOverlayHost {
public:
    TrayOverlayHost() = default;
    ~TrayOverlayHost();

    bool Start(HINSTANCE hInst);
    void Stop();

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT HandleMessage(UINT msg, WPARAM wp, LPARAM lp);
    void SyncFromShm();
    void Paint(HDC hdc);
    void EnsureFonts(UINT dpi, int fontSize);

    HINSTANCE m_hInst = nullptr;
    HWND m_hwnd = nullptr;
    HANDLE m_hMap = nullptr;
    struct OverlayShmData* m_shm = nullptr;

    // Local snapshot rendered in WM_PAINT
    bool m_visible = false;
    DWORD m_ownerPid = 0;
    int m_fgMismatchTicks = 0;
    bool m_gameUnified = false;
    int m_x = 200;
    int m_y = 200;
    int m_w = 100;
    int m_h = 32;
    RECT m_workArea = { 0, 0, 1920, 1080 };
    UINT m_dpi = 96;
    int m_fontSize = 15;
    bool m_dark = false;
    int m_caretPos = 0;
    wchar_t m_preedit[256] = {};
    int m_candCount = 0;
    int m_selectedIdx = 0;
    int m_curPage = 0;
    int m_totalPages = 0;
    wchar_t m_cands[10][64] = {};

    HFONT m_font = nullptr;
    HFONT m_smallFont = nullptr;
    UINT m_fontDpi = 0;
    int m_fontPt = 0;
    int m_fontHeight = 18;
    int m_lastGameCardW = 0;
};
