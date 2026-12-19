#include "preedit_window.h"
#include "overlay_ipc.h"
#include "log.h"
#include <algorithm>

static const wchar_t* const kMsgClassName = L"MspyNoInlineMsgSinkWnd";
static const wchar_t* const kFallbackClassName = L"MspyNoInlineFallbackOpaqueWnd";

namespace {

static UINT QueryMonitorDpi(HMONITOR hMon) {
    if (hMon) {
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        static HMODULE hShcore = LoadLibraryW(L"shcore.dll");
        static auto fn = hShcore ? (GetDpiForMonitorFn)GetProcAddress(hShcore, "GetDpiForMonitor") : nullptr;
        if (fn) {
            UINT dx = 96, dy = 96;
            if (SUCCEEDED(fn(hMon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx > 0) return dx;
        }
    }
    return 96;
}

static DPI_AWARENESS GetCurrentThreadDpiAwareness() {
    using GetThreadDpiCtxFn = DPI_AWARENESS_CONTEXT(WINAPI*)();
    using GetAwarenessFn = DPI_AWARENESS(WINAPI*)(DPI_AWARENESS_CONTEXT);
    static auto fnCtx = (GetThreadDpiCtxFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetThreadDpiAwarenessContext");
    static auto fnAw  = (GetAwarenessFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetAwarenessFromDpiAwarenessContext");
    if (fnCtx && fnAw) {
        return fnAw(fnCtx());
    }
    return DPI_AWARENESS_UNAWARE;
}

static UINT QuerySystemDpi() {
    using GetDpiForSysFn = UINT(WINAPI*)();
    static auto fn = (GetDpiForSysFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForSystem");
    if (fn) {
        UINT d = fn();
        if (d > 0) return d;
    }
    HDC hdc = GetDC(nullptr);
    UINT d = hdc ? (UINT)GetDeviceCaps(hdc, LOGPIXELSX) : 96;
    if (hdc) ReleaseDC(nullptr, hdc);
    return d > 0 ? d : 96;
}

static DPI_AWARENESS_CONTEXT ScopedSetThreadDpiContext(DPI_AWARENESS_CONTEXT ctx) {
    using SetCtxFn = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
    static auto fn = (SetCtxFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext");
    return fn ? fn(ctx) : nullptr;
}

static bool TryLogicalToPhysical(HWND hwnd, POINT& pt) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    using LogToPhysFn = BOOL(WINAPI*)(HWND, LPPOINT);
    static auto fn = (LogToPhysFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "LogicalToPhysicalPointForPerMonitorDPI");
    return fn ? (fn(hwnd, &pt) != FALSE) : false;
}

static volatile LONG g_activeOverlayTid = 0;

} // namespace

PreeditWindow::PreeditWindow(HINSTANCE hInst, IPreeditHostCallbacks* cb)
    : m_hInst(hInst), m_cb(cb) {}

PreeditWindow::~PreeditWindow() {
    Destroy();
}

bool PreeditWindow::Create() {
    if (m_msgHwnd) return true;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = PreeditWindow::MsgWndProc;
    wc.hInstance = m_hInst;
    wc.lpszClassName = kMsgClassName;
    RegisterClassExW(&wc);

    m_msgHwnd = CreateWindowExW(
        0, kMsgClassName, L"", 0,
        0, 0, 0, 0,
        HWND_MESSAGE, nullptr, m_hInst, this);

    return m_msgHwnd != nullptr;
}

void PreeditWindow::Destroy() {
    Hide(true);
    CloseIpc();
    if (m_fallbackHwnd) {
        DestroyWindow(m_fallbackHwnd);
        m_fallbackHwnd = nullptr;
    }
    if (m_fallbackFont) {
        DeleteObject(m_fallbackFont);
        m_fallbackFont = nullptr;
    }
    if (m_msgHwnd) {
        DestroyWindow(m_msgHwnd);
        m_msgHwnd = nullptr;
    }
    m_wantVisible = false;
}

bool PreeditWindow::EnsureIpcConnected() {
    if (m_remoteHostHwnd && IsWindow(m_remoteHostHwnd) && m_shm) {
        return true;
    }
    CloseIpc();

    HWND host = FindWindowW(kOverlayHostClassName, nullptr);
    if (!host) return false;

    HANDLE hMap = OpenFileMappingW(FILE_MAP_WRITE | FILE_MAP_READ, FALSE, kOverlayShmName);
    if (!hMap) return false;

    auto* shm = static_cast<OverlayShmData*>(MapViewOfFile(hMap, FILE_MAP_WRITE | FILE_MAP_READ, 0, 0, sizeof(OverlayShmData)));
    if (!shm) {
        CloseHandle(hMap);
        return false;
    }

    m_hMap = hMap;
    m_shm = shm;
    m_remoteHostHwnd = host;
    return true;
}

void PreeditWindow::CloseIpc() {
    if (m_shm) { UnmapViewOfFile(m_shm); m_shm = nullptr; }
    if (m_hMap) { CloseHandle(m_hMap); m_hMap = nullptr; }
    m_remoteHostHwnd = nullptr;
}

void PreeditWindow::PushShmState(bool visible) {
    if (!m_shm || !m_remoteHostHwnd) return;

    DWORD myPid = GetCurrentProcessId();
    LONG myTid = (LONG)GetCurrentThreadId();
    // Don't clobber another foreground app's or another UI thread's active overlay when hiding
    if (!visible) {
        if (m_shm->ownerPid != 0 && m_shm->ownerPid != myPid) {
            return;
        }
        LONG activeTid = InterlockedCompareExchange(&g_activeOverlayTid, 0, 0);
        if (activeTid != 0 && activeTid != myTid) {
            return;
        }
    } else {
        InterlockedExchange(&g_activeOverlayTid, myTid);
    }

    InterlockedIncrement(&m_shm->seq); // odd = writing
    MemoryBarrier();

    m_shm->ownerPid = myPid;
    m_shm->visible = visible ? TRUE : FALSE;
    m_shm->gameUnifiedMode = m_gameMode ? TRUE : FALSE;
    m_shm->x = m_physX;
    m_shm->y = m_physY;
    m_shm->workArea = m_workArea;
    m_shm->dpi = m_dpi;
    m_shm->fontSize = m_fontSize;
    m_shm->dark = m_dark ? TRUE : FALSE;
    m_shm->caretPos = m_caretPos;

    if (visible && !m_text.empty()) {
        wcsncpy_s(m_shm->preedit, m_text.c_str(), _TRUNCATE);
    } else {
        m_shm->preedit[0] = L'\0';
    }

    if (visible && m_gameMode && m_cand.active) {
        int n = (int)std::min<size_t>(m_cand.items.size(), 10);
        m_shm->candCount = n;
        m_shm->selectedIdx = m_cand.selectedIdx;
        m_shm->curPage = m_cand.curPage;
        m_shm->totalPages = m_cand.totalPages;
        for (int i = 0; i < n; ++i) {
            wcsncpy_s(m_shm->cands[i], m_cand.items[i].c_str(), _TRUNCATE);
        }
    } else {
        m_shm->candCount = 0;
        m_shm->selectedIdx = 0;
        m_shm->curPage = 0;
        m_shm->totalPages = 0;
    }

    MemoryBarrier();
    InterlockedIncrement(&m_shm->seq); // even = stable
    if (!visible) {
        InterlockedCompareExchange(&g_activeOverlayTid, 0, myTid);
    }

    PostMessageW(m_remoteHostHwnd, WM_OVERLAY_SYNC, myPid, 0);
}

RECT PreeditWindow::UpdateAndShow(const std::wstring& text, LONG caretPos, const RECT& targetCaretRect, bool gameUnifiedMode) {
    if (text.empty()) {
        Hide(false);
        return targetCaretRect;
    }

    LONG clampedCaret = std::clamp<LONG>(caretPos, 0, (LONG)text.size());

    bool overlayStillAlive = m_usingRemote
        ? (m_remoteHostHwnd && IsWindow(m_remoteHostHwnd) && IsWindowVisible(m_remoteHostHwnd) &&
           m_shm && m_shm->visible && m_shm->ownerPid == GetCurrentProcessId())
        : (m_fallbackHwnd && IsWindowVisible(m_fallbackHwnd));

    if (m_wantVisible && overlayStillAlive && m_text == text && m_caretPos == clampedCaret &&
        m_gameMode == gameUnifiedMode && EqualRect(&m_lastAnchor, &targetCaretRect)) {
        return m_targetRect;
    }

    m_text = text;
    m_caretPos = clampedCaret;
    m_lastAnchor = targetCaretRect;
    m_gameMode = gameUnifiedMode;
    m_wantVisible = true;

    const CachedConfig& cc = GetCachedConfig();
    m_fontSize = cc.settings.fontSize;
    m_dark = (cc.settings.theme == 2) || (cc.settings.theme == 0 && cc.darkTheme);

    POINT anchorPt = { targetCaretRect.left, targetCaretRect.bottom };
    HMONITOR hMon = MonitorFromPoint(anchorPt, MONITOR_DEFAULTTONEAREST);
    UINT monDpi = QueryMonitorDpi(hMon);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT localWork = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (hMon && GetMonitorInfoW(hMon, &mi)) localWork = mi.rcWork;

    DPI_AWARENESS awareness = GetCurrentThreadDpiAwareness();
    UINT sysDpi = QuerySystemDpi();
    UINT localDpi = (awareness == DPI_AWARENESS_UNAWARE) ? 96
                  : (awareness == DPI_AWARENESS_SYSTEM_AWARE) ? sysDpi
                  : monDpi;

    // Compute layout in caller's coordinate space (needed for ChsIME GetTextExt docking in desktop mode)
    int charPx = MulDiv(m_fontSize, (int)localDpi, 96);
    int padX = MulDiv(10, (int)localDpi, 96);
    int padY = MulDiv(4, (int)localDpi, 96);
    int gapY = MulDiv(2, (int)localDpi, 96);
    int estW = std::max(MulDiv(54, (int)localDpi, 96), (int)m_text.size() * (charPx * 6 / 10) + padX * 2 + 8);
    int estH = (charPx * 13 / 10) + padY * 2;

    int lx = targetCaretRect.left;
    int ly = targetCaretRect.bottom + gapY;
    // Microsoft Pinyin horizontal candidate bar is ~38-40 logical px tall;
    // only flip above the cursor when there genuinely isn't room for preedit + candidate bar below.
    int candH = MulDiv(gameUnifiedMode ? 44 : 40, (int)localDpi, 96);
    int candReserve = candH + MulDiv(2, (int)localDpi, 96);
    if (ly + estH + candReserve > localWork.bottom) {
        // Place preedit just high enough above the caret so the candidate bar docking beneath it
        // sits right above the active line instead of covering the text being typed.
        int flipY = targetCaretRect.top - estH - candH - gapY;
        if (flipY >= localWork.top) {
            ly = flipY;
        } else if (targetCaretRect.top - estH - gapY >= localWork.top) {
            ly = targetCaretRect.top - estH - gapY;
        }
    }
    if (lx + estW > localWork.right) lx = localWork.right - estW;
    if (lx < localWork.left) lx = localWork.left;
    if (ly + estH > localWork.bottom) ly = localWork.bottom - estH;
    if (ly < localWork.top) ly = localWork.top;

    m_targetRect = { lx, ly, lx + estW, ly + estH };

    // Convert coordinates to physical screen space for Per-Monitor DPI Aware MspyNoInlineTray.exe.
    // Note: inside SYSTEM_AWARE (e.g. 32-bit TIM) or UNAWARE processes on a secondary monitor with
    // different DPI, BOTH GetMonitorInfoW and GetDpiForMonitor return virtualized system-DPI values,
    // and LogicalToPhysicalPointForPerMonitorDPI fails for points outside refHwnd!
    // Use a thread-local PMV2 scope to map refHwnd's logical rect -> physical rect and query true monitor DPI/workArea.
    m_dpi = monDpi;
    if (awareness != DPI_AWARENESS_PER_MONITOR_AWARE) {
        HWND refHwnd = GetFocus();
        if (refHwnd) refHwnd = GetAncestor(refHwnd, GA_ROOT);
        if (!refHwnd) {
            HWND fg = GetForegroundWindow();
            DWORD fgPid = 0;
            if (fg) GetWindowThreadProcessId(fg, &fgPid);
            if (fgPid == GetCurrentProcessId()) refHwnd = fg;
        }

        bool converted = false;
        RECT rcLog{};
        if (refHwnd && IsWindow(refHwnd) && GetWindowRect(refHwnd, &rcLog)) {
            int logW = rcLog.right - rcLog.left;
            int logH = rcLog.bottom - rcLog.top;
            if (logW > 0 && logH > 0) {
                DPI_AWARENESS_CONTEXT prevCtx = ScopedSetThreadDpiContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
                if (prevCtx) {
                    RECT rcPhys{};
                    if (GetWindowRect(refHwnd, &rcPhys)) {
                        int physW = rcPhys.right - rcPhys.left;
                        int physH = rcPhys.bottom - rcPhys.top;
                        if (physW > 0 && physH > 0) {
                            m_physX = rcPhys.left + MulDiv(lx - rcLog.left, physW, logW);
                            m_physY = rcPhys.top  + MulDiv(ly - rcLog.top,  physH, logH);

                            HMONITOR hPhysMon = MonitorFromPoint({ m_physX, m_physY }, MONITOR_DEFAULTTONEAREST);
                            UINT physDpi = QueryMonitorDpi(hPhysMon);
                            if (physDpi > 0) m_dpi = physDpi;
                            MONITORINFO miPhys{};
                            miPhys.cbSize = sizeof(miPhys);
                            if (hPhysMon && GetMonitorInfoW(hPhysMon, &miPhys)) {
                                m_workArea = miPhys.rcWork;
                            } else {
                                m_workArea = localWork;
                            }
                            converted = true;
                        }
                    }
                    ScopedSetThreadDpiContext(prevCtx);
                }
            }
        }

        if (!converted) {
            POINT ptPos = { lx, ly };
            if (TryLogicalToPhysical(refHwnd, ptPos)) {
                m_physX = ptPos.x;
                m_physY = ptPos.y;
                DPI_AWARENESS_CONTEXT prevCtx = ScopedSetThreadDpiContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
                if (prevCtx) {
                    HMONITOR hPhysMon = MonitorFromPoint({ m_physX, m_physY }, MONITOR_DEFAULTTONEAREST);
                    UINT physDpi = QueryMonitorDpi(hPhysMon);
                    if (physDpi > 0) m_dpi = physDpi;
                    MONITORINFO miPhys{};
                    miPhys.cbSize = sizeof(miPhys);
                    if (hPhysMon && GetMonitorInfoW(hPhysMon, &miPhys)) {
                        m_workArea = miPhys.rcWork;
                    } else {
                        m_workArea = localWork;
                    }
                    ScopedSetThreadDpiContext(prevCtx);
                } else {
                    m_workArea = localWork;
                }
            } else if (localDpi != monDpi && localDpi > 0) {
                m_physX = MulDiv(lx, (int)monDpi, (int)localDpi);
                m_physY = MulDiv(ly, (int)monDpi, (int)localDpi);
                m_workArea.left   = MulDiv(localWork.left,   (int)monDpi, (int)localDpi);
                m_workArea.top    = MulDiv(localWork.top,    (int)monDpi, (int)localDpi);
                m_workArea.right  = MulDiv(localWork.right,  (int)monDpi, (int)localDpi);
                m_workArea.bottom = MulDiv(localWork.bottom, (int)monDpi, (int)localDpi);
            } else {
                m_physX = lx;
                m_physY = ly;
                m_workArea = localWork;
            }
        }
    } else {
        m_physX = lx;
        m_physY = ly;
        m_workArea = localWork;
    }

    if (EnsureIpcConnected()) {
        m_usingRemote = true;
        HideFallbackWindow();
        PushShmState(true);
    } else {
        m_usingRemote = false;
        ShowFallbackWindow();
    }

    return m_targetRect;
}

void PreeditWindow::UpdateCandidates(const CandidateSnapshot& snap) {
    m_cand = snap;
    if (m_wantVisible && m_gameMode) {
        if (m_usingRemote && EnsureIpcConnected()) {
            PushShmState(true);
        }
    }
}

void PreeditWindow::Hide(bool) {
    m_text.clear();
    m_caretPos = 0;
    m_cand.active = false;
    m_cand.items.clear();

    bool wasVisible = m_wantVisible;
    m_wantVisible = false;
    if (!wasVisible && !m_fallbackHwnd) return;

    if (m_usingRemote && EnsureIpcConnected()) {
        PushShmState(false);
    }
    HideFallbackWindow();
}

// --- Minimal Plain-Opaque Fallback (only if user closed MspyNoInlineTray.exe) ---

void PreeditWindow::ShowFallbackWindow() {
    if (!m_fallbackHwnd) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = PreeditWindow::FallbackWndProc;
        wc.hInstance = m_hInst;
        wc.lpszClassName = kFallbackClassName;
        RegisterClassExW(&wc);

        m_fallbackHwnd = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
            kFallbackClassName, L"", WS_POPUP,
            -10000, -10000, 1, 1,
            nullptr, nullptr, m_hInst, this);
    }
    if (!m_fallbackHwnd) return;

    int w = m_targetRect.right - m_targetRect.left;
    int h = m_targetRect.bottom - m_targetRect.top;
    SetWindowPos(m_fallbackHwnd, HWND_TOPMOST, m_targetRect.left, m_targetRect.top, w, h,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(m_fallbackHwnd, nullptr, FALSE);
}

void PreeditWindow::HideFallbackWindow() {
    if (m_fallbackHwnd && IsWindowVisible(m_fallbackHwnd)) {
        ShowWindow(m_fallbackHwnd, SW_HIDE);
    }
}

void PreeditWindow::PaintFallback(HDC hdc) {
    RECT rc{};
    GetClientRect(m_fallbackHwnd, &rc);
    HBRUSH hBg = CreateSolidBrush(m_dark ? RGB(36, 36, 38) : RGB(255, 255, 255));
    FillRect(hdc, &rc, hBg);
    DeleteObject(hBg);

    HPEN hPen = CreatePen(PS_SOLID, 1, RGB(0, 120, 215));
    HGDIOBJ oldP = SelectObject(hdc, hPen);
    HGDIOBJ oldB = SelectObject(hdc, GetStockObject(NULL_BRUSH));
    Rectangle(hdc, rc.left, rc.top, rc.right, rc.bottom);
    SelectObject(hdc, oldB);
    SelectObject(hdc, oldP);
    DeleteObject(hPen);

    if (!m_fallbackFont) {
        m_fallbackFont = CreateFontW(-MulDiv(m_fontSize, 96, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    }
    HGDIOBJ oldF = SelectObject(hdc, m_fallbackFont);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, m_dark ? RGB(242, 242, 242) : RGB(24, 24, 24));
    RECT tRc = { 8, 0, rc.right - 8, rc.bottom };
    DrawTextW(hdc, m_text.c_str(), (int)m_text.size(), &tRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(hdc, oldF);
}

LRESULT CALLBACK PreeditWindow::FallbackWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    PreeditWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = reinterpret_cast<PreeditWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<PreeditWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    switch (msg) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_NCHITTEST:     return HTTRANSPARENT;
    case WM_ERASEBKGND:    return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        if (self) self->PaintFallback(hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

// --- Message-Only Sink on TSF Thread ---

LRESULT CALLBACK PreeditWindow::MsgWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    PreeditWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = reinterpret_cast<PreeditWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->m_msgHwnd = hwnd;
    } else {
        self = reinterpret_cast<PreeditWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMsgWnd(msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT PreeditWindow::HandleMsgWnd(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_APP_COMMIT_DIRECT: {
        auto* pText = reinterpret_cast<std::wstring*>(lp);
        if (pText) {
            std::wstring text = std::move(*pText);
            delete pText;
            if (m_cb) m_cb->OnHostCommitDirect(text);
        }
        return 0;
    }
    case WM_APP_FLUSH_COMMIT:
        if (m_cb) m_cb->OnHostFlushCommit();
        return 0;
    case WM_APP_DEFERRED_SYNC:
        if (m_cb) m_cb->OnHostDeferredSync();
        return 0;
    case WM_NCDESTROY:
        m_msgHwnd = nullptr;
        return 0;
    default:
        return DefWindowProcW(m_msgHwnd, msg, wp, lp);
    }
}
