#include "ui_hijack_guard.h"
#include "log.h"
#include <commctrl.h>
#include <imm.h>
#include <atomic>

void DllAddRef();
void DllRelease();

namespace {

SRWLOCK g_hookLock = SRWLOCK_INIT;
bool g_sourceHooked = false;
bool g_uiMgrHooked = false;

thread_local bool g_suppressNativeCandUI = false;
thread_local bool g_tlsCurrentBeginIsCandList = false;
thread_local bool g_tlsTsfUiHijacked = false;
thread_local bool g_tlsImmUiHijacked = false;
thread_local ExplicitUiHijackCallback g_tlsHijackCb = nullptr;
thread_local void* g_tlsHijackCtx = nullptr;

// Passive IMM32 observer state (set synchronously during DefWindowProc -> Default IME window)
thread_local bool g_tlsInSetContextObserve = false;
thread_local bool g_tlsSawDefaultImeSetContext = false;
thread_local bool g_tlsDefaultImeHadCandFlag = false;
thread_local HWND g_tlsObservedDefaultImeHwnd = nullptr;

using AdviseSinkFn = HRESULT(STDMETHODCALLTYPE*)(ITfSource*, REFIID, IUnknown*, DWORD*);
using UnadviseSinkFn = HRESULT(STDMETHODCALLTYPE*)(ITfSource*, DWORD);
using BeginUIElementFn = HRESULT(STDMETHODCALLTYPE*)(ITfUIElementMgr*, ITfUIElement*, BOOL*, DWORD*);

AdviseSinkFn g_origAdviseSink = nullptr;
UnadviseSinkFn g_origUnadviseSink = nullptr;
BeginUIElementFn g_origBeginUIElement = nullptr;

static void NotifyExplicitUiHijack(bool isTsf) {
    bool prev = g_tlsTsfUiHijacked || g_tlsImmUiHijacked;
    if (isTsf) {
        g_tlsTsfUiHijacked = true;
    } else {
        g_tlsImmUiHijacked = true;
    }
    if (!prev) {
        DebugLog("UiHijackGuard: Explicit IME UI takeover detected via %s!", isTsf ? "TSF (*pbShow=FALSE)" : "IMM32 (WM_IME_SETCONTEXT)");
    }
    if (g_tlsHijackCb) {
        g_tlsHijackCb(g_tlsHijackCtx);
    }
}

// Wraps an application's ITfUIElementSink to distinguish passive observers (e.g. Chromium/Electron
// returning *pbShow = TRUE) from games explicitly hijacking IME UI (returning *pbShow = FALSE).
class GuardedUIElementSink : public ITfUIElementSink {
    LONG m_ref = 1;
    ITfUIElementSink* m_inner = nullptr;
    bool m_hijackDetected = false;
    bool m_suppressed = false;
    DWORD m_suppressedId = (DWORD)-1;

public:
    explicit GuardedUIElementSink(ITfUIElementSink* inner) : m_inner(inner) {
        if (m_inner) m_inner->AddRef();
        DllAddRef();
    }
    ~GuardedUIElementSink() {
        if (m_inner) {
            m_inner->Release();
            m_inner = nullptr;
        }
        DllRelease();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        if (riid == IID_IUnknown || riid == IID_ITfUIElementSink) {
            *ppv = static_cast<ITfUIElementSink*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_ref); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return r;
    }

    STDMETHODIMP BeginUIElement(DWORD dwUIElementId, BOOL* pbShow) override {
        if (!m_inner) return S_OK;

        // Only guard/probe candidate list UI elements; let non-candidate elements (e.g. status/reading/mode) pass through.
        if (!g_tlsCurrentBeginIsCandList) {
            return m_inner->BeginUIElement(dwUIElementId, pbShow);
        }

        if (!IsEnabledFast() || !IsForceNativeUIFast()) {
            m_suppressed = false;
            m_suppressedId = (DWORD)-1;
            return m_inner->BeginUIElement(dwUIElementId, pbShow);
        }

        // Already confirmed this sink explicitly hijacks candidate UI: block it cleanly
        if (m_hijackDetected || g_tlsTsfUiHijacked) {
            m_suppressed = true;
            m_suppressedId = dwUIElementId;
            if (pbShow) *pbShow = g_suppressNativeCandUI ? FALSE : TRUE;
            return S_OK;
        }

        // First-time protocol probe on an actual ITfCandidateListUIElement:
        // ask the app's sink whether it explicitly wants to hide native candidate UI (*pbShow = FALSE).
        BOOL appShow = TRUE;
        HRESULT hr = m_inner->BeginUIElement(dwUIElementId, &appShow);
        if (SUCCEEDED(hr) && !appShow) {
            // App explicitly requested UI-less candidate takeover (*pbShow = FALSE)!
            m_hijackDetected = true;
            m_suppressed = true;
            m_suppressedId = dwUIElementId;
            // Immediately end element on the app's sink so its internal candidate bar never renders
            m_inner->EndUIElement(dwUIElementId);
            NotifyExplicitUiHijack(true);
            if (pbShow) *pbShow = g_suppressNativeCandUI ? FALSE : TRUE;
            return S_OK;
        }

        // Passive observer (appShow == TRUE, e.g. Chromium/Electron): pass through untouched
        m_suppressed = false;
        m_suppressedId = (DWORD)-1;
        if (pbShow) *pbShow = appShow;
        return hr;
    }

    STDMETHODIMP UpdateUIElement(DWORD dwUIElementId) override {
        if (!m_inner) return S_OK;
        if (m_suppressed && dwUIElementId == m_suppressedId) return S_OK;
        if (m_hijackDetected && IsEnabledFast() && IsForceNativeUIFast()) return S_OK;
        return m_inner->UpdateUIElement(dwUIElementId);
    }

    STDMETHODIMP EndUIElement(DWORD dwUIElementId) override {
        if (!m_inner) return S_OK;
        if (m_suppressed && dwUIElementId == m_suppressedId) {
            m_suppressed = false;
            m_suppressedId = (DWORD)-1;
            return S_OK;
        }
        if (m_hijackDetected && IsEnabledFast() && IsForceNativeUIFast()) return S_OK;
        return m_inner->EndUIElement(dwUIElementId);
    }
};

static bool PatchVtableSlot(void** vtable, size_t index, void* newFn, void** outOrigFn) {
    if (!vtable || !newFn) return false;
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        return false;
    }
    if (outOrigFn) *outOrigFn = vtable[index];
    vtable[index] = newFn;
    DWORD dummy = 0;
    VirtualProtect(&vtable[index], sizeof(void*), oldProt, &dummy);
    return true;
}

static bool IsSystemImeSink(ITfUIElementSink* sink, std::wstring* outModName = nullptr) {
    if (!sink) return false;
    void** vtbl = *reinterpret_cast<void***>(sink);
    if (!vtbl || !vtbl[3]) return false;
    HMODULE hMod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(vtbl[3]), &hMod) || !hMod) {
        return false;
    }
    wchar_t path[MAX_PATH] = {};
    if (GetModuleFileNameW(hMod, path, MAX_PATH) == 0) return false;
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    if (outModName) *outModName = path;
    static const wchar_t* const kSysModules[] = {
        L"msctf.dll",
        L"TextInputFramework.dll",
        L"InputHost.dll",
        L"Windows.UI.Core.TextInput.dll",
        L"Windows.UI.Xaml.dll",
        L"Microsoft.UI.Xaml.dll",
        L"CoreMessaging.dll",
        L"imm32.dll",
        L"user32.dll",
        L"ChsIME.exe",
        L"ChsPinyin.dll",
    };
    for (const wchar_t* sys : kSysModules) {
        if (_wcsicmp(name, sys) == 0) return true;
    }
    return false;
}

static HRESULT STDMETHODCALLTYPE Hooked_AdviseSink(ITfSource* pThis, REFIID riid, IUnknown* punk, DWORD* pdwCookie) {
    if (IsEqualIID(riid, IID_ITfUIElementSink) && punk && g_origAdviseSink) {
        ITfUIElementSink* appSink = nullptr;
        if (SUCCEEDED(punk->QueryInterface(IID_ITfUIElementSink, (void**)&appSink)) && appSink) {
            std::wstring modPath;
            bool isSys = IsSystemImeSink(appSink, &modPath);
            DebugLog("UiHijackGuard: AdviseSink(ITfUIElementSink) mod='%s' isSys=%d", WideToUtf8(modPath).c_str(), isSys ? 1 : 0);
            if (!isSys) {
                auto* wrapper = new GuardedUIElementSink(appSink);
                appSink->Release();
                HRESULT hr = g_origAdviseSink(pThis, riid, static_cast<ITfUIElementSink*>(wrapper), pdwCookie);
                wrapper->Release();
                return hr;
            }
            appSink->Release();
        }
    }
    return g_origAdviseSink ? g_origAdviseSink(pThis, riid, punk, pdwCookie) : E_FAIL;
}

static HRESULT STDMETHODCALLTYPE Hooked_UnadviseSink(ITfSource* pThis, DWORD dwCookie) {
    return g_origUnadviseSink ? g_origUnadviseSink(pThis, dwCookie) : E_FAIL;
}

static HRESULT STDMETHODCALLTYPE Hooked_BeginUIElement(ITfUIElementMgr* pThis, ITfUIElement* pElement, BOOL* pbShow, DWORD* pdwUIElementId) {
    bool isCandList = false;
    if (pElement) {
        ITfCandidateListUIElement* cl = nullptr;
        if (SUCCEEDED(pElement->QueryInterface(IID_ITfCandidateListUIElement, (void**)&cl)) && cl) {
            isCandList = true;
            cl->Release();
        }
    }

    bool prevCandFlag = g_tlsCurrentBeginIsCandList;
    g_tlsCurrentBeginIsCandList = isCandList;
    HRESULT hr = g_origBeginUIElement ? g_origBeginUIElement(pThis, pElement, pbShow, pdwUIElementId) : E_FAIL;
    g_tlsCurrentBeginIsCandList = prevCandFlag;
    DebugLog("UiHijackGuard: Hooked_BeginUIElement isCand=%d hr=0x%08lX pbShow=%d suppress=%d hijacked=%d",
        isCandList ? 1 : 0, hr, pbShow ? (*pbShow ? 1 : 0) : -1, g_suppressNativeCandUI ? 1 : 0,
        (g_tlsTsfUiHijacked || g_tlsImmUiHijacked) ? 1 : 0);

    if (isCandList && SUCCEEDED(hr) && pbShow && IsEnabledFast() && IsForceNativeUIFast()) {
        if (g_suppressNativeCandUI) {
            *pbShow = FALSE;
        } else {
            *pbShow = TRUE;
        }
    }
    return hr;
}

static const UINT_PTR kImmGuardSubclassId = 0x4D535059;        // 'MSPY'
static const UINT_PTR kImmObsWndSubclassId = 0x4D53505A;       // 'MSPZ'
static const UINT_PTR kDefaultImeObsSubclassId = 0x4D53505B;   // 'MSP['

static bool IsUnsafeToSubclass(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return true;

    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId() || tid != GetCurrentThreadId()) return true;

    wchar_t cls[128] = {};
    if (GetClassNameW(hwnd, cls, 128) > 0) {
        if (wcsstr(cls, L"Xaml") || wcsstr(cls, L"InputSite") || wcsstr(cls, L"CoreWindow") ||
            wcsstr(cls, L"Composition") || wcsstr(cls, L"Shell_Tray") || wcsstr(cls, L"Shell_SecondaryTray") ||
            wcsstr(cls, L"Overflow") || _wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0) {
            return true;
        }
    }

    // Never subclass a window whose WndProc belongs to InputHost / XAML / WinUI / CoreMessaging:
    // InputHost.dll's WindowsMessageDeliveryAdapter fail-fasts with E_UNEXPECTED (0xC0000409)
    // if GWLP_WNDPROC is replaced by comctl32!MasterSubclassProc!
    LONG_PTR wp = GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
    if (wp) {
        HMODULE hMod = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(wp), &hMod) && hMod) {
            wchar_t path[MAX_PATH] = {};
            if (GetModuleFileNameW(hMod, path, MAX_PATH) > 0) {
                const wchar_t* name = wcsrchr(path, L'\\');
                name = name ? name + 1 : path;
                static const wchar_t* const kProtectedMods[] = {
                    L"InputHost.dll",
                    L"Windows.UI.Xaml.dll",
                    L"Windows.UI.Core.TextInput.dll",
                    L"CoreMessaging.dll",
                    L"Microsoft.UI.Xaml.dll",
                    L"Microsoft.UI.Input.dll",
                };
                for (const wchar_t* m : kProtectedMods) {
                    if (_wcsicmp(name, m) == 0) return true;
                }
            }
        }
    }
    return false;
}

static LRESULT CALLBACK DefaultImeObserverSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                                       UINT_PTR uIdSubclass, DWORD_PTR) {
    if (msg == WM_NCDESTROY) {
        if (g_tlsObservedDefaultImeHwnd == hwnd) g_tlsObservedDefaultImeHwnd = nullptr;
        RemoveWindowSubclass(hwnd, DefaultImeObserverSubclassProc, uIdSubclass);
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
    if (msg == WM_IME_SETCONTEXT && wp != 0 && g_tlsInSetContextObserve) {
        g_tlsSawDefaultImeSetContext = true;
        g_tlsDefaultImeHadCandFlag = ((lp & ISC_SHOWUIALLCANDIDATEWINDOW) != 0);
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

static LRESULT CALLBACK ImmHijackObserverSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                                      UINT_PTR uIdSubclass, DWORD_PTR) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, ImmHijackObserverSubclassProc, uIdSubclass);
        return DefSubclassProc(hwnd, msg, wp, lp);
    }

    // Passively observe whether hwnd's own WndProc strips ISC_SHOWUIALLCANDIDATEWINDOW
    // or swallows WM_IME_SETCONTEXT without forwarding to DefWindowProc/Default IME.
    if (msg == WM_IME_SETCONTEXT && wp != 0 && (lp & ISC_SHOWUIALLCANDIDATEWINDOW) != 0 &&
        IsEnabledFast() && IsForceNativeUIFast() && !g_tlsTsfUiHijacked && !g_tlsImmUiHijacked) {
        HWND defIme = ImmGetDefaultIMEWnd(hwnd);
        if (defIme && IsWindow(defIme)) {
            if (g_tlsObservedDefaultImeHwnd != defIme) {
                if (g_tlsObservedDefaultImeHwnd && IsWindow(g_tlsObservedDefaultImeHwnd)) {
                    RemoveWindowSubclass(g_tlsObservedDefaultImeHwnd, DefaultImeObserverSubclassProc, kDefaultImeObsSubclassId);
                }
                if (SetWindowSubclass(defIme, DefaultImeObserverSubclassProc, kDefaultImeObsSubclassId, 0)) {
                    g_tlsObservedDefaultImeHwnd = defIme;
                }
            }
            if (g_tlsObservedDefaultImeHwnd == defIme) {
                g_tlsInSetContextObserve = true;
                g_tlsSawDefaultImeSetContext = false;
                g_tlsDefaultImeHadCandFlag = false;
                LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
                g_tlsInSetContextObserve = false;

                if (!g_tlsSawDefaultImeSetContext || !g_tlsDefaultImeHadCandFlag) {
                    NotifyExplicitUiHijack(false);
                }
                return r;
            }
        }
    }

    return DefSubclassProc(hwnd, msg, wp, lp);
}

static LRESULT CALLBACK GameImmGuardSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                                 UINT_PTR uIdSubclass, DWORD_PTR) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, GameImmGuardSubclassProc, uIdSubclass);
        return DefSubclassProc(hwnd, msg, wp, lp);
    }

    if (IsEnabledFast() && IsForceNativeUIFast()) {
        switch (msg) {
        case WM_IME_SETCONTEXT:
            // Keep IMM32 quiet when our off-thread overlay renders candidates for games
            lp &= ~ISC_SHOWUIALLCANDIDATEWINDOW;
            return DefWindowProcW(hwnd, msg, wp, lp);

        case WM_IME_NOTIFY:
            switch (wp) {
            case IMN_OPENCANDIDATE:
            case IMN_CHANGECANDIDATE:
            case IMN_CLOSECANDIDATE:
            case IMN_SETCANDIDATEPOS:
            case IMN_GUIDELINE:
                return 0;
            default:
                break;
            }
            break;

        case WM_IME_STARTCOMPOSITION:
        case WM_IME_COMPOSITION:
        case WM_IME_ENDCOMPOSITION:
            return 0;

        default:
            break;
        }
    }

    return DefSubclassProc(hwnd, msg, wp, lp);
}

} // namespace

void SetThreadUiHijackCallback(ExplicitUiHijackCallback cb, void* ctx) {
    g_tlsHijackCb = cb;
    g_tlsHijackCtx = ctx;
}

bool IsThreadAppHijackingUi() {
    return g_tlsTsfUiHijacked || g_tlsImmUiHijacked;
}

void ResetThreadImmUiHijack() {
    g_tlsImmUiHijacked = false;
}

void SetThreadSuppressNativeCandidateUI(bool suppress) {
    g_suppressNativeCandUI = suppress;
}

void InstallTsfUiLessGuard(ITfThreadMgr* ptm) {
    if (!ptm) return;

    AcquireSRWLockExclusive(&g_hookLock);

    if (!g_sourceHooked) {
        ITfSource* src = nullptr;
        if (SUCCEEDED(ptm->QueryInterface(IID_ITfSource, (void**)&src)) && src) {
            void** vtbl = *reinterpret_cast<void***>(src);
            if (vtbl && vtbl[3] != (void*)&Hooked_AdviseSink) {
                bool ok1 = PatchVtableSlot(vtbl, 3, (void*)&Hooked_AdviseSink, (void**)&g_origAdviseSink);
                bool ok2 = PatchVtableSlot(vtbl, 4, (void*)&Hooked_UnadviseSink, (void**)&g_origUnadviseSink);
                if (ok1 && ok2) {
                    g_sourceHooked = true;
                    DllAddRef();
                    DebugLog("UiHijackGuard: Hooked CThreadMgr ITfSource vtable");
                }
            }
            src->Release();
        }
    }

    if (!g_uiMgrHooked) {
        ITfUIElementMgr* uiMgr = nullptr;
        if (SUCCEEDED(ptm->QueryInterface(IID_ITfUIElementMgr, (void**)&uiMgr)) && uiMgr) {
            void** vtbl = *reinterpret_cast<void***>(uiMgr);
            if (vtbl && vtbl[3] != (void*)&Hooked_BeginUIElement) {
                if (PatchVtableSlot(vtbl, 3, (void*)&Hooked_BeginUIElement, (void**)&g_origBeginUIElement)) {
                    g_uiMgrHooked = true;
                    DllAddRef();
                    DebugLog("UiHijackGuard: Hooked CThreadMgr ITfUIElementMgr vtable");
                }
            }
            uiMgr->Release();
        }
    }

    ReleaseSRWLockExclusive(&g_hookLock);
}

HRESULT AdviseInternalUIElementSink(ITfThreadMgr* ptm, ITfUIElementSink* pSink, DWORD* pdwCookie) {
    if (!ptm || !pSink || !pdwCookie) return E_INVALIDARG;
    ITfSource* src = nullptr;
    HRESULT hr = ptm->QueryInterface(IID_ITfSource, (void**)&src);
    if (FAILED(hr) || !src) return hr;
    if (g_origAdviseSink) {
        hr = g_origAdviseSink(src, IID_ITfUIElementSink, pSink, pdwCookie);
    } else {
        hr = src->AdviseSink(IID_ITfUIElementSink, pSink, pdwCookie);
    }
    src->Release();
    return hr;
}

HRESULT UnadviseInternalUIElementSink(ITfThreadMgr* ptm, DWORD dwCookie) {
    if (!ptm || dwCookie == TF_INVALID_COOKIE) return S_OK;
    ITfSource* src = nullptr;
    HRESULT hr = ptm->QueryInterface(IID_ITfSource, (void**)&src);
    if (FAILED(hr) || !src) return hr;
    if (g_origUnadviseSink) {
        hr = g_origUnadviseSink(src, dwCookie);
    } else {
        hr = src->UnadviseSink(dwCookie);
    }
    src->Release();
    return hr;
}

void AttachImmHijackObserver(HWND hwnd) {
    if (IsUnsafeToSubclass(hwnd)) return;
    SetWindowSubclass(hwnd, ImmHijackObserverSubclassProc, kImmObsWndSubclassId, 0);
}

void DetachImmHijackObserver(HWND hwnd) {
    if (hwnd && IsWindow(hwnd)) {
        RemoveWindowSubclass(hwnd, ImmHijackObserverSubclassProc, kImmObsWndSubclassId);
    }
    if (g_tlsObservedDefaultImeHwnd && IsWindow(g_tlsObservedDefaultImeHwnd)) {
        RemoveWindowSubclass(g_tlsObservedDefaultImeHwnd, DefaultImeObserverSubclassProc, kDefaultImeObsSubclassId);
        g_tlsObservedDefaultImeHwnd = nullptr;
    }
}

bool AttachImmUiGuard(HWND hwnd) {
    if (IsUnsafeToSubclass(hwnd)) return false;
    if (!IsForceNativeUIFast()) return false;

    if (SetWindowSubclass(hwnd, GameImmGuardSubclassProc, kImmGuardSubclassId, 0)) {
        DebugLog("UiHijackGuard: Attached IMM guard to game hwnd=%p", hwnd);
        return true;
    }
    return false;
}

void DetachImmUiGuard(HWND hwnd) {
    if (hwnd && IsWindow(hwnd)) {
        RemoveWindowSubclass(hwnd, GameImmGuardSubclassProc, kImmGuardSubclassId);
    }
}
