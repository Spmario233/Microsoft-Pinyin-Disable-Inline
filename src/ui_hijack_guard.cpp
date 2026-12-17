#include "ui_hijack_guard.h"
#include "log.h"
#include <commctrl.h>
#include <imm.h>
#include <atomic>

void DllAddRef();

namespace {

SRWLOCK g_hookLock = SRWLOCK_INIT;
bool g_sourceHooked = false;
bool g_uiMgrHooked = false;
LONG g_dummyCookieSeq = 0;

thread_local bool g_suppressNativeCandUI = false;

static const DWORD kSwallowedCookieMask = 0xFFFF0000;
static const DWORD kSwallowedCookieTag  = 0x7E9A0000;

using AdviseSinkFn = HRESULT(STDMETHODCALLTYPE*)(ITfSource*, REFIID, IUnknown*, DWORD*);
using UnadviseSinkFn = HRESULT(STDMETHODCALLTYPE*)(ITfSource*, DWORD);
using BeginUIElementFn = HRESULT(STDMETHODCALLTYPE*)(ITfUIElementMgr*, ITfUIElement*, BOOL*, DWORD*);

AdviseSinkFn g_origAdviseSink = nullptr;
UnadviseSinkFn g_origUnadviseSink = nullptr;
BeginUIElementFn g_origBeginUIElement = nullptr;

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

static HRESULT STDMETHODCALLTYPE Hooked_AdviseSink(ITfSource* pThis, REFIID riid, IUnknown* punk, DWORD* pdwCookie) {
    if (IsEqualIID(riid, IID_ITfUIElementSink) && IsEnabledFast() && IsForceNativeUIFast()) {
        DWORD cookie = kSwallowedCookieTag | (DWORD)(InterlockedIncrement(&g_dummyCookieSeq) & 0xFFFF);
        if (pdwCookie) *pdwCookie = cookie;
        DebugLog("UiHijackGuard: Swallowed ITfSource::AdviseSink(IID_ITfUIElementSink) -> dummy cookie=0x%08lX", cookie);
        return S_OK;
    }
    return g_origAdviseSink ? g_origAdviseSink(pThis, riid, punk, pdwCookie) : E_FAIL;
}

static HRESULT STDMETHODCALLTYPE Hooked_UnadviseSink(ITfSource* pThis, DWORD dwCookie) {
    if ((dwCookie & kSwallowedCookieMask) == kSwallowedCookieTag) {
        DebugLog("UiHijackGuard: Swallowed ITfSource::UnadviseSink(0x%08lX)", dwCookie);
        return S_OK;
    }
    return g_origUnadviseSink ? g_origUnadviseSink(pThis, dwCookie) : E_FAIL;
}

static HRESULT STDMETHODCALLTYPE Hooked_BeginUIElement(ITfUIElementMgr* pThis, ITfUIElement* pElement, BOOL* pbShow, DWORD* pdwUIElementId) {
    HRESULT hr = g_origBeginUIElement ? g_origBeginUIElement(pThis, pElement, pbShow, pdwUIElementId) : E_FAIL;
    if (SUCCEEDED(hr) && pbShow && IsEnabledFast() && IsForceNativeUIFast()) {
        if (g_suppressNativeCandUI) {
            *pbShow = FALSE;
        } else if (!*pbShow) {
            *pbShow = TRUE;
        }
    }
    return hr;
}

static const UINT_PTR kImmGuardSubclassId = 0x4D535059; // 'MSPY'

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

bool AttachImmUiGuard(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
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
