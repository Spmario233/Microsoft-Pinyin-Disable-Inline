#include "tray_overlay.h"
#include "overlay_ipc.h"
#include <sddl.h>
#include <algorithm>
#include <string>
#include <vector>

static const UINT_PTR kWatchdogTimerId = 1;

namespace {

static bool IsImeHelperProcess(DWORD pid) {
    if (pid == 0) return false;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return false;
    wchar_t path[MAX_PATH] = {};
    DWORD sz = MAX_PATH;
    bool isIme = false;
    if (QueryFullProcessImageNameW(hProc, 0, path, &sz) && sz > 0) {
        const wchar_t* name = wcsrchr(path, L'\\');
        name = name ? name + 1 : path;
        if (_wcsicmp(name, L"ChsIME.exe") == 0 ||
            _wcsicmp(name, L"ChtIME.exe") == 0 ||
            _wcsicmp(name, L"TextInputHost.exe") == 0 ||
            _wcsicmp(name, L"ctfmon.exe") == 0) {
            isIme = true;
        }
    }
    CloseHandle(hProc);
    return isIme;
}

} // namespace

TrayOverlayHost::~TrayOverlayHost() {
    Stop();
}

bool TrayOverlayHost::Start(HINSTANCE hInst) {
    m_hInst = hInst;

    // Create shared memory with permissive DACL + Low Mandatory Integrity Label
    // so Medium-integrity games, elevated apps, and AppContainer (Win11 Notepad/Edge) can all write.
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    PSECURITY_DESCRIPTOR pSD = nullptr;
    const wchar_t* sddl = L"D:(A;;GA;;;WD)(A;;GA;;;AC)(A;;GA;;;S-1-15-2-2)S:(ML;;NW;;;LW)";
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &pSD, nullptr)) {
        sa.lpSecurityDescriptor = pSD;
    }

    m_hMap = CreateFileMappingW(
        INVALID_HANDLE_VALUE,
        pSD ? &sa : nullptr,
        PAGE_READWRITE,
        0,
        sizeof(OverlayShmData),
        kOverlayShmName);

    if (pSD) LocalFree(pSD);

    if (m_hMap) {
        m_shm = static_cast<OverlayShmData*>(MapViewOfFile(m_hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(OverlayShmData)));
        if (m_shm) {
            memset(m_shm, 0, sizeof(OverlayShmData));
        }
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = TrayOverlayHost::WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kOverlayHostClassName;
    RegisterClassExW(&wc);

    // PLAIN OPAQUE WS_POPUP: NO WS_EX_LAYERED, NO CS_DROPSHADOW!
    // Prevents NVIDIA G-Sync / VRR 1-FPS lock on borderless fullscreen games!
    m_hwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kOverlayHostClassName,
        L"",
        WS_POPUP,
        -10000, -10000, 1, 1,
        nullptr, nullptr, hInst, this);

    if (!m_hwnd) return false;

    // Allow messages from lower-integrity processes (e.g. Medium-integrity games / AppContainer)
    // even if MspyNoInlineTray.exe was launched from an elevated installer.
    ChangeWindowMessageFilterEx(m_hwnd, WM_OVERLAY_SYNC, MSGFLT_ALLOW, nullptr);
    return true;
}

void TrayOverlayHost::Stop() {
    if (m_hwnd) {
        KillTimer(m_hwnd, kWatchdogTimerId);
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
    if (m_font) { DeleteObject(m_font); m_font = nullptr; }
    if (m_smallFont) { DeleteObject(m_smallFont); m_smallFont = nullptr; }
    if (m_shm) { UnmapViewOfFile(m_shm); m_shm = nullptr; }
    if (m_hMap) { CloseHandle(m_hMap); m_hMap = nullptr; }
}

void TrayOverlayHost::EnsureFonts(UINT dpi, int fontSize) {
    if (m_font && m_fontDpi == dpi && m_fontPt == fontSize) return;
    if (m_font) DeleteObject(m_font);
    if (m_smallFont) DeleteObject(m_smallFont);

    int hMain = -MulDiv(fontSize, (int)dpi, 96);
    int hSmall = -MulDiv(std::max(10, fontSize - 3), (int)dpi, 96);
    m_font = CreateFontW(hMain, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    m_smallFont = CreateFontW(hSmall, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    m_fontDpi = dpi;
    m_fontPt = fontSize;

    HDC hdc = GetDC(m_hwnd);
    if (hdc) {
        HGDIOBJ old = SelectObject(hdc, m_font);
        TEXTMETRICW tm{};
        if (GetTextMetricsW(hdc, &tm)) m_fontHeight = tm.tmHeight;
        SelectObject(hdc, old);
        ReleaseDC(m_hwnd, hdc);
    }
}

void TrayOverlayHost::SyncFromShm() {
    if (!m_shm || !m_hwnd) return;

    // Lock-free seqlock read (retries if writer was mid-copy).
    // NEVER treat a failed read as visible=FALSE (which would spuriously hide the bar mid-typing)!
    OverlayShmData snap{};
    bool gotSnap = false;
    for (int attempt = 0; attempt < 32; ++attempt) {
        LONG s1 = InterlockedCompareExchange(&m_shm->seq, 0, 0);
        if (s1 & 1) { SwitchToThread(); continue; }
        memcpy(&snap, m_shm, sizeof(OverlayShmData));
        MemoryBarrier();
        LONG s2 = InterlockedCompareExchange(&m_shm->seq, 0, 0);
        if (s1 == s2) { gotSnap = true; break; }
        SwitchToThread();
    }
    if (!gotSnap) {
        PostMessageW(m_hwnd, WM_OVERLAY_SYNC, 0, 0);
        return;
    }

    if (!snap.visible || snap.preedit[0] == L'\0') {
        if (m_visible || IsWindowVisible(m_hwnd)) {
            ShowWindow(m_hwnd, SW_HIDE);
            KillTimer(m_hwnd, kWatchdogTimerId);
            m_visible = false;
            m_fgMismatchTicks = 0;
            m_lastGameCardW = 0;
        }
        return;
    }

    m_ownerPid = snap.ownerPid;
    m_fgMismatchTicks = 0;
    m_gameUnified = (snap.gameUnifiedMode != FALSE);
    m_dpi = snap.dpi > 0 ? snap.dpi : 96;
    m_fontSize = std::clamp<int>(snap.fontSize, 10, 40);
    m_dark = (snap.dark != FALSE);
    // Always clamp against the real physical monitor work area (MspyNoInlineTray is PMV2)
    // so mixed-DPI virtualized workArea from legacy clients can never push the overlay off-screen.
    HMONITOR hMon = MonitorFromPoint({ snap.x, snap.y }, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        m_workArea = mi.rcWork;
    } else {
        m_workArea = snap.workArea;
    }
    m_caretPos = snap.caretPos;
    wcsncpy_s(m_preedit, snap.preedit, _TRUNCATE);
    m_candCount = std::clamp<int>(snap.candCount, 0, 10);
    m_selectedIdx = snap.selectedIdx;
    m_curPage = snap.curPage;
    m_totalPages = snap.totalPages;
    for (int i = 0; i < m_candCount; ++i) {
        wcsncpy_s(m_cands[i], snap.cands[i], _TRUNCATE);
    }

    EnsureFonts(m_dpi, m_fontSize);

    HDC hdc = GetDC(m_hwnd);
    HGDIOBJ oldFont = SelectObject(hdc, m_font);

    int padX = MulDiv(10, (int)m_dpi, 96);
    int padY = MulDiv(4, (int)m_dpi, 96);
    SIZE preSz{};
    GetTextExtentPoint32W(hdc, m_preedit, (int)wcslen(m_preedit), &preSz);

    int preRowH = std::max(m_fontHeight, (int)preSz.cy) + padY * 2;
    int newW = std::max(MulDiv(54, (int)m_dpi, 96), (int)preSz.cx + padX * 2 + MulDiv(6, (int)m_dpi, 96));
    int newH = preRowH;

    if (m_gameUnified) {
        int candPadY = MulDiv(6, (int)m_dpi, 96);
        int candRowH = m_fontHeight + candPadY * 2;
        // 100% CONSTANT fixed size for the game unified card -> ZERO SetWindowPos resizes while typing!
        int fixedW = MulDiv(720, (int)m_dpi, 96);
        int maxGameW = std::max(MulDiv(480, (int)m_dpi, 96), (int)(m_workArea.right - m_workArea.left) - MulDiv(80, (int)m_dpi, 96));
        newW = std::min(fixedW, maxGameW);
        newH = preRowH + 1 + candRowH;
        m_lastGameCardW = newW;
    }

    SelectObject(hdc, oldFont);
    ReleaseDC(m_hwnd, hdc);

    int newX = snap.x;
    int newY = snap.y;
    if (m_gameUnified) {
        int workW = m_workArea.right - m_workArea.left;
        newX = m_workArea.left + std::max(0, (workW - newW) / 2);
    }
    if (newX + newW > m_workArea.right) newX = m_workArea.right - newW;
    if (newX < m_workArea.left) newX = m_workArea.left;
    if (newY + newH > m_workArea.bottom) newY = m_workArea.bottom - newH;
    if (newY < m_workArea.top) newY = m_workArea.top;

    bool boundsChanged = (newX != m_x || newY != m_y || newW != m_w || newH != m_h);
    m_x = newX; m_y = newY; m_w = newW; m_h = newH;

    bool needShow = !m_visible || !IsWindowVisible(m_hwnd);
    if (needShow) {
        SetWindowPos(m_hwnd, HWND_TOPMOST, m_x, m_y, m_w, m_h,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
        m_visible = true;
        SetTimer(m_hwnd, kWatchdogTimerId, 400, nullptr);
    } else if (boundsChanged) {
        if (m_gameUnified) {
            SetWindowPos(m_hwnd, nullptr, m_x, m_y, m_w, m_h,
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
        } else {
            // In desktop mode, re-assert HWND_TOPMOST on updates so app popups/tooltips/IME windows
            // cannot bury the preedit bar while typing.
            SetWindowPos(m_hwnd, HWND_TOPMOST, m_x, m_y, m_w, m_h,
                SWP_NOACTIVATE | SWP_NOREDRAW);
        }
    } else if (!m_gameUnified && !(GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
        SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    InvalidateRect(m_hwnd, nullptr, FALSE);
    UpdateWindow(m_hwnd);
}

void TrayOverlayHost::Paint(HDC hdc) {
    RECT rc{};
    GetClientRect(m_hwnd, &rc);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    // Double-buffered GDI paint -> zero flicker, 100% opaque
    HDC memDC = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
    HGDIOBJ oldBmp = SelectObject(memDC, bmp);

    EnsureFonts(m_dpi, m_fontSize);

    COLORREF bgColor      = m_dark ? RGB(36, 36, 38)   : RGB(255, 255, 255);
    COLORREF borderColor  = RGB(0, 120, 215);
    COLORREF dividerColor = m_dark ? RGB(64, 64, 68)   : RGB(228, 228, 232);
    COLORREF textColor    = m_dark ? RGB(242, 242, 242): RGB(24, 24, 24);
    COLORREF subColor     = m_dark ? RGB(170, 170, 175): RGB(110, 110, 115);
    COLORREF accentBg     = RGB(0, 120, 215);
    COLORREF accentText   = RGB(255, 255, 255);
    COLORREF caretColor   = m_dark ? RGB(76, 194, 255) : RGB(0, 120, 215);

    HBRUSH hBg = CreateSolidBrush(bgColor);
    FillRect(memDC, &rc, hBg);
    DeleteObject(hBg);

    int padX = MulDiv(10, (int)m_dpi, 96);
    int padY = MulDiv(4, (int)m_dpi, 96);
    int preRowH = m_gameUnified ? (m_fontHeight + padY * 2) : h;

    SetBkMode(memDC, TRANSPARENT);
    HGDIOBJ oldFont = SelectObject(memDC, m_font);

    // Top row: Preedit string + caret (+ optional page indicator on right in game unified mode)
    int preLen = (int)wcslen(m_preedit);
    SetTextColor(memDC, textColor);
    RECT preRc = { padX, 0, w - padX, preRowH };
    DrawTextW(memDC, m_preedit, preLen, &preRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    int pos = std::clamp<int>(m_caretPos, 0, preLen);
    SIZE prefSz{};
    if (pos > 0) GetTextExtentPoint32W(memDC, m_preedit, pos, &prefSz);
    int cx = padX + (int)prefSz.cx;
    int ch = m_fontHeight;
    int cy = (preRowH - ch) / 2;
    int cw = std::max(1, MulDiv(2, (int)m_dpi, 96));
    RECT caretRc = { cx, cy, cx + cw, cy + ch };
    HBRUSH hCaret = CreateSolidBrush(caretColor);
    FillRect(memDC, &caretRc, hCaret);
    DeleteObject(hCaret);

    if (m_gameUnified) {
        if (m_totalPages > 1) {
            std::wstring pageStr = std::to_wstring(m_curPage + 1) + L"/" + std::to_wstring(m_totalPages);
            SelectObject(memDC, m_smallFont);
            SetTextColor(memDC, subColor);
            RECT pRc = { padX, 0, w - padX, preRowH };
            DrawTextW(memDC, pageStr.c_str(), (int)pageStr.size(), &pRc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }

        // Subtle 1px divider
        RECT divRc = { 1, preRowH, w - 1, preRowH + 1 };
        HBRUSH hDiv = CreateSolidBrush(dividerColor);
        FillRect(memDC, &divRc, hDiv);
        DeleteObject(hDiv);

        // Bottom row: Microsoft Pinyin candidates (with #0078D7 selected block)
        int candTop = preRowH + 1;
        int candBottom = h - 1;
        int candPadX = MulDiv(11, (int)m_dpi, 96);
        int numGap = MulDiv(4, (int)m_dpi, 96);
        int drawX = 1;

        for (int i = 0; i < m_candCount; ++i) {
            int num = i + 1;
            std::wstring nStr = (num == 10) ? L"0" : std::to_wstring(num);
            int wLen = (int)wcslen(m_cands[i]);

            SelectObject(memDC, m_smallFont);
            SIZE nSz{};
            GetTextExtentPoint32W(memDC, nStr.c_str(), (int)nStr.size(), &nSz);
            SelectObject(memDC, m_font);
            SIZE wSz{};
            GetTextExtentPoint32W(memDC, m_cands[i], wLen, &wSz);

            int cellW = candPadX + (int)nSz.cx + numGap + (int)wSz.cx + candPadX;
            if (drawX + cellW > w - 1 && i > 0) break;

            RECT cellRc = { drawX, candTop, std::min(w - 1, drawX + cellW), candBottom };
            bool sel = (i == m_selectedIdx);
            if (sel) {
                HBRUSH hSel = CreateSolidBrush(accentBg);
                FillRect(memDC, &cellRc, hSel);
                DeleteObject(hSel);
            }

            SelectObject(memDC, m_smallFont);
            SetTextColor(memDC, sel ? accentText : subColor);
            RECT nRc = { drawX + candPadX, candTop, drawX + candPadX + (int)nSz.cx, candBottom };
            DrawTextW(memDC, nStr.c_str(), (int)nStr.size(), &nRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

            SelectObject(memDC, m_font);
            SetTextColor(memDC, sel ? accentText : textColor);
            RECT wRc = { drawX + candPadX + (int)nSz.cx + numGap, candTop, cellRc.right - candPadX, candBottom };
            DrawTextW(memDC, m_cands[i], wLen, &wRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

            drawX += cellW;
        }
    }

    // Crisp 1px accent outer border
    HPEN hPen = CreatePen(PS_SOLID, 1, borderColor);
    HGDIOBJ oldPen = SelectObject(memDC, hPen);
    HGDIOBJ oldBr = SelectObject(memDC, GetStockObject(NULL_BRUSH));
    Rectangle(memDC, 0, 0, w, h);
    SelectObject(memDC, oldBr);
    SelectObject(memDC, oldPen);
    DeleteObject(hPen);

    SelectObject(memDC, oldFont);

    BitBlt(hdc, 0, 0, w, h, memDC, 0, 0, SRCCOPY);
    SelectObject(memDC, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDC);
}

LRESULT CALLBACK TrayOverlayHost::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    TrayOverlayHost* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = reinterpret_cast<TrayOverlayHost*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->m_hwnd = hwnd;
    } else {
        self = reinterpret_cast<TrayOverlayHost*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT TrayOverlayHost::HandleMessage(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_ERASEBKGND:
        return 1;
    case WM_OVERLAY_SYNC:
        SyncFromShm();
        return 0;
    case WM_TIMER:
        if (wp == kWatchdogTimerId && m_visible) {
            HWND fg = GetForegroundWindow();
            if (!fg) {
                // Transient NULL foreground during window transitions/popups — do not hide!
                return 0;
            }
            DWORD fgPid = 0;
            GetWindowThreadProcessId(fg, &fgPid);
            if (fgPid == m_ownerPid || fgPid == GetCurrentProcessId() || IsImeHelperProcess(fgPid)) {
                m_fgMismatchTicks = 0;
                if (!IsWindowVisible(m_hwnd)) {
                    SetWindowPos(m_hwnd, HWND_TOPMOST, m_x, m_y, m_w, m_h,
                        SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    InvalidateRect(m_hwnd, nullptr, FALSE);
                    UpdateWindow(m_hwnd);
                }
            } else if (++m_fgMismatchTicks >= 3) {
                ShowWindow(m_hwnd, SW_HIDE);
                KillTimer(m_hwnd, kWatchdogTimerId);
                m_visible = false;
                m_fgMismatchTicks = 0;
                m_lastGameCardW = 0;
            }
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(m_hwnd, &ps);
        Paint(hdc);
        EndPaint(m_hwnd, &ps);
        return 0;
    }
    default:
        return DefWindowProcW(m_hwnd, msg, wp, lp);
    }
}
