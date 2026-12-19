#include "text_service.h"
#include "guids.h"
#include "log.h"
#include "ui_hijack_guard.h"
#include "overlay_ipc.h"
#include <imm.h>
#include <vector>
#include <algorithm>

namespace {

thread_local HHOOK g_tlsGetMsgHook = nullptr;
thread_local HWND g_tlsWakeTargetHwnd = nullptr;
thread_local bool g_tlsWokeInHook = false;

static UINT GetWakeIdleMsg() {
    static const UINT s_wakeMsg = RegisterWindowMessageW(L"MspyNoInlineWakeIdle");
    return s_wakeMsg;
}

static LRESULT CALLBACK TransitoryGetMsgHookProc(int code, WPARAM wParam, LPARAM lParam) {
    MSG* pMsg = (code == HC_ACTION && wParam == PM_REMOVE) ? reinterpret_cast<MSG*>(lParam) : nullptr;
    bool wasKey = false;
    HWND origHwnd = nullptr;
    if (pMsg && pMsg->message >= WM_KEYFIRST && pMsg->message <= WM_KEYLAST) {
        wasKey = true;
        origHwnd = pMsg->hwnd;
        g_tlsWokeInHook = false;
    }

    LRESULT res = CallNextHookEx(g_tlsGetMsgHook, code, wParam, lParam);

    if (wasKey && pMsg->message == WM_NULL && !g_tlsWokeInHook) {
        HWND target = (origHwnd && IsWindow(origHwnd)) ? origHwnd : g_tlsWakeTargetHwnd;
        if (target && IsWindow(target)) {
            UINT wakeMsg = GetWakeIdleMsg();
            if (wakeMsg) {
                PostMessageW(target, wakeMsg, 0, 0);
            }
        }
    }
    return res;
}

static void InstallTransitoryWakeHook(HWND targetHwnd) {
    g_tlsWakeTargetHwnd = targetHwnd;
    if (!g_tlsGetMsgHook) {
        g_tlsGetMsgHook = SetWindowsHookExW(WH_GETMESSAGE, TransitoryGetMsgHookProc, nullptr, GetCurrentThreadId());
    }
}

static void UninstallTransitoryWakeHook() {
    if (g_tlsGetMsgHook) {
        UnhookWindowsHookEx(g_tlsGetMsgHook);
        g_tlsGetMsgHook = nullptr;
    }
    g_tlsWakeTargetHwnd = nullptr;
}

class ScopedBoolFlag {
    bool& m_flag;
    bool m_prev;
public:
    explicit ScopedBoolFlag(bool& f) : m_flag(f), m_prev(f) { m_flag = true; }
    ~ScopedBoolFlag() { m_flag = m_prev; }
};

class InsertCommitEditSession : public ITfEditSession, public ITfCompositionSink {
    LONG m_ref = 1;
    ITfContext* m_ctx;
    std::wstring m_text;
public:
    bool m_inserted = false;

    InsertCommitEditSession(ITfContext* ctx, const std::wstring& text)
        : m_ctx(ctx), m_text(text) {
        m_ctx->AddRef();
    }
    ~InsertCommitEditSession() { m_ctx->Release(); }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        if (riid == IID_IUnknown || riid == IID_ITfEditSession) {
            *ppv = static_cast<ITfEditSession*>(this);
        } else if (riid == IID_ITfCompositionSink) {
            *ppv = static_cast<ITfCompositionSink*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_ref); }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = InterlockedDecrement(&m_ref); if (r == 0) delete this; return r; }
    STDMETHODIMP OnCompositionTerminated(TfEditCookie, ITfComposition*) override { return S_OK; }

    STDMETHODIMP DoEditSession(TfEditCookie ec) override {
        ITfInsertAtSelection* ias = nullptr;
        HRESULT hr = m_ctx->QueryInterface(IID_ITfInsertAtSelection, (void**)&ias);
        if (FAILED(hr) || !ias) return hr;

        ITfRange* range = nullptr;
        hr = ias->InsertTextAtSelection(ec, TF_IAS_QUERYONLY, nullptr, 0, &range);
        if (SUCCEEDED(hr) && range) {
            ITfComposition* comp = nullptr;
            ITfContextComposition* cc = nullptr;
            if (SUCCEEDED(m_ctx->QueryInterface(IID_ITfContextComposition, (void**)&cc)) && cc) {
                cc->StartComposition(ec, range, static_cast<ITfCompositionSink*>(this), &comp);
                cc->Release();
            }
            hr = range->SetText(ec, 0, m_text.c_str(), (LONG)m_text.size());
            if (comp) {
                comp->EndComposition(ec);
                comp->Release();
            }
            if (SUCCEEDED(hr)) {
                m_inserted = true;
                range->Collapse(ec, TF_ANCHOR_END);
                TF_SELECTION sel{};
                sel.range = range;
                sel.style.ase = TF_AE_END;
                sel.style.fInterimChar = FALSE;
                m_ctx->SetSelection(ec, 1, &sel);
            }
            range->Release();
        } else {
            // Fallback: direct InsertTextAtSelection without QUERYONLY
            ITfRange* range2 = nullptr;
            hr = ias->InsertTextAtSelection(ec, 0, m_text.c_str(), (LONG)m_text.size(), &range2);
            if (SUCCEEDED(hr)) {
                m_inserted = true;
                if (range2) {
                    range2->Collapse(ec, TF_ANCHOR_END);
                    TF_SELECTION sel{};
                    sel.range = range2;
                    sel.style.ase = TF_AE_END;
                    sel.style.fInterimChar = FALSE;
                    m_ctx->SetSelection(ec, 1, &sel);
                    range2->Release();
                }
            }
        }
        ias->Release();
        return hr;
    }
};

class ClearShadowEditSession : public ITfEditSession {
    LONG m_ref = 1;
    ITfContext* m_ctx;
public:
    explicit ClearShadowEditSession(ITfContext* ctx) : m_ctx(ctx) { m_ctx->AddRef(); }
    ~ClearShadowEditSession() { m_ctx->Release(); }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        if (riid == IID_IUnknown || riid == IID_ITfEditSession) {
            *ppv = static_cast<ITfEditSession*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_ref); }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = InterlockedDecrement(&m_ref); if (r == 0) delete this; return r; }

    STDMETHODIMP DoEditSession(TfEditCookie ec) override {
        ITfRange *rStart = nullptr, *rEnd = nullptr;
        if (SUCCEEDED(m_ctx->GetStart(ec, &rStart)) && SUCCEEDED(m_ctx->GetEnd(ec, &rEnd))) {
            rStart->ShiftEndToRange(ec, rEnd, TF_ANCHOR_END);
            rStart->SetText(ec, 0, L"", 0);
            TF_SELECTION sel{};
            sel.range = rStart;
            sel.style.ase = TF_AE_END;
            sel.style.fInterimChar = FALSE;
            m_ctx->SetSelection(ec, 1, &sel);
        }
        if (rStart) rStart->Release();
        if (rEnd) rEnd->Release();
        return S_OK;
    }
};

static bool ProbeCaretRectInContext(
    ITfContext* ctx, TfEditCookie ec,
    RECT& outRc, bool& outWideFallback,
    HRESULT& outExtHr, LONG& outSelStart, LONG& outSelEnd)
{
    outRc = { 0, 0, 0, 0 };
    outWideFallback = false;
    outExtHr = E_FAIL;
    outSelStart = -1;
    outSelEnd = -1;

    TF_SELECTION sel{};
    ULONG fetched = 0;
    if (FAILED(ctx->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &fetched)) || fetched == 0 || !sel.range) {
        return false;
    }

    ITfRangeACP* acp = nullptr;
    if (SUCCEEDED(sel.range->QueryInterface(IID_ITfRangeACP, (void**)&acp)) && acp) {
        LONG len = 0;
        if (SUCCEEDED(acp->GetExtent(&outSelStart, &len))) {
            outSelEnd = outSelStart + len;
        }
        acp->Release();
    }

    bool ok = false;
    ITfContextView* view = nullptr;
    if (SUCCEEDED(ctx->GetActiveView(&view)) && view) {
        BOOL clipped = FALSE;
        auto isReasonableLineHeight = [](const RECT& r) {
            LONG h = r.bottom - r.top;
            return (h > 0 && h < 120) || (h == 0 && r.right > r.left);
        };
        auto isWideFallbackRect = [](const RECT& r) {
            LONG w = r.right - r.left;
            LONG h = r.bottom - r.top;
            return (w > 32) && (h > 0 && h < 4000);
        };

        // 1. When a non-empty text span is selected, first probe a collapsed 0-char range at the
        //    start of selection. Standard TSF stores return a crisp 0-2px caret rect here;
        //    EditContext stores whose updateSelectionBounds falls back to full-line width when
        //    selection is non-empty return width > 32px even for a collapsed 0-char range.
        if (outSelStart >= 0 && outSelEnd > outSelStart) {
            ITfRange* col = nullptr;
            if (SUCCEEDED(sel.range->Clone(&col)) && col) {
                col->Collapse(ec, TF_ANCHOR_START);
                RECT rcCol{};
                HRESULT hrCol = view->GetTextExt(ec, col, &rcCol, &clipped);
                outExtHr = hrCol;
                if (SUCCEEDED(hrCol)) {
                    if (isReasonableLineHeight(rcCol) && (rcCol.right - rcCol.left) <= 32) {
                        outRc = rcCol;
                        outWideFallback = false;
                        ok = true;
                    } else if (isWideFallbackRect(rcCol)) {
                        outRc = rcCol;
                        outWideFallback = true;
                        ok = true;
                    }
                }
                col->Release();
            }
        }

        // 2. Query sel.range directly (empty caret, or collapsed probe failed).
        if (!ok) {
            RECT rc{};
            outExtHr = view->GetTextExt(ec, sel.range, &rc, &clipped);
            if (SUCCEEDED(outExtHr)) {
                bool isCollapsedSel = (outSelStart >= 0 && outSelEnd == outSelStart);
                if (isReasonableLineHeight(rc)) {
                    outRc = rc;
                    outWideFallback = isCollapsedSel && ((rc.right - rc.left) > 32);
                    ok = true;
                } else if (isWideFallbackRect(rc)) {
                    outRc = rc;
                    outWideFallback = true;
                    ok = true;
                }
            }
        }

        // 3. Fallback for stores returning TS_E_NOLAYOUT or empty rect:
        //    collapse to active caret end and probe collapsed & +/-1 adjacent character bounds.
        if (!ok) {
            ITfRange* probe = nullptr;
            if (SUCCEEDED(sel.range->Clone(&probe)) && probe) {
                TfActiveSelEnd ase = sel.style.ase;
                probe->Collapse(ec, (ase == TF_AE_START) ? TF_ANCHOR_START : TF_ANCHOR_END);
                RECT rc0{};
                HRESULT hr0 = view->GetTextExt(ec, probe, &rc0, &clipped);
                if (SUCCEEDED(hr0) && isReasonableLineHeight(rc0)) {
                    outRc = rc0;
                    outWideFallback = ((rc0.right - rc0.left) > 32);
                    outExtHr = hr0;
                    ok = true;
                }
                if (!ok) {
                    LONG shifted = 0;
                    if (SUCCEEDED(probe->ShiftEnd(ec, 1, &shifted, nullptr)) && shifted > 0) {
                        RECT rc2{};
                        HRESULT hr2 = view->GetTextExt(ec, probe, &rc2, &clipped);
                        if (SUCCEEDED(hr2) && isReasonableLineHeight(rc2)) {
                            outRc = { rc2.left, rc2.top, rc2.left + 2, rc2.bottom };
                            outWideFallback = ((rc2.right - rc2.left) > 120);
                            outExtHr = hr2;
                            ok = true;
                        }
                    }
                }
                if (!ok) {
                    probe->Collapse(ec, TF_ANCHOR_START);
                    LONG shifted = 0;
                    if (SUCCEEDED(probe->ShiftStart(ec, -1, &shifted, nullptr)) && shifted < 0) {
                        RECT rc2{};
                        HRESULT hr2 = view->GetTextExt(ec, probe, &rc2, &clipped);
                        if (SUCCEEDED(hr2) && isReasonableLineHeight(rc2)) {
                            outRc = { rc2.right, rc2.top, rc2.right + 2, rc2.bottom };
                            outWideFallback = ((rc2.right - rc2.left) > 120);
                            outExtHr = hr2;
                            ok = true;
                        }
                    }
                }
                probe->Release();
            }
        }

        view->Release();
    }

    sel.range->Release();
    return ok;
}

class GetCaretRectEditSession : public ITfEditSession {
    LONG m_ref = 1;
    ITfContext* m_ctx;
public:
    RECT m_rc = { 0, 0, 0, 0 };
    bool m_ok = false;
    bool m_isWideLineFallback = false;
    HRESULT m_extHr = E_FAIL;
    LONG m_selStart = -1;
    LONG m_selEnd = -1;

    explicit GetCaretRectEditSession(ITfContext* ctx) : m_ctx(ctx) { m_ctx->AddRef(); }
    ~GetCaretRectEditSession() { m_ctx->Release(); }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        if (riid == IID_IUnknown || riid == IID_ITfEditSession) {
            *ppv = static_cast<ITfEditSession*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_ref); }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = InterlockedDecrement(&m_ref); if (r == 0) delete this; return r; }

    STDMETHODIMP DoEditSession(TfEditCookie ec) override {
        m_ok = ProbeCaretRectInContext(m_ctx, ec, m_rc, m_isWideLineFallback, m_extHr, m_selStart, m_selEnd);
        return S_OK;
    }
};

class PassiveCaretEditSession : public ITfEditSession {
    LONG m_ref = 1;
    TextService* m_svc;
    ITfContext* m_ctx;
public:
    PassiveCaretEditSession(TextService* svc, ITfContext* ctx) : m_svc(svc), m_ctx(ctx) {
        m_svc->AddRef();
        m_ctx->AddRef();
    }
    ~PassiveCaretEditSession() {
        m_svc->OnPassiveCaretSessionEnded();
        m_ctx->Release();
        m_svc->Release();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        if (riid == IID_IUnknown || riid == IID_ITfEditSession) {
            *ppv = static_cast<ITfEditSession*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_ref); }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = InterlockedDecrement(&m_ref); if (r == 0) delete this; return r; }

    STDMETHODIMP DoEditSession(TfEditCookie ec) override {
        if (!m_svc->IsActiveForPassiveCaret()) return S_OK;
        RECT rc{};
        bool isWide = false;
        HRESULT extHr = E_FAIL;
        LONG selStart = -1, selEnd = -1;
        if (ProbeCaretRectInContext(m_ctx, ec, rc, isWide, extHr, selStart, selEnd)) {
            m_svc->OnPassiveCaretCaptured(rc, isWide);
        }
        return S_OK;
    }
};

static bool IsCompartmentNonZero(IUnknown* obj, REFGUID guid) {
    if (!obj) return false;
    ITfCompartmentMgr* cm = nullptr;
    bool res = false;
    if (SUCCEEDED(obj->QueryInterface(IID_ITfCompartmentMgr, (void**)&cm)) && cm) {
        ITfCompartment* c = nullptr;
        if (SUCCEEDED(cm->GetCompartment(guid, &c)) && c) {
            VARIANT v;
            VariantInit(&v);
            if (SUCCEEDED(c->GetValue(&v)) && v.vt == VT_I4 && v.lVal != 0) {
                res = true;
            }
            VariantClear(&v);
            c->Release();
        }
        cm->Release();
    }
    return res;
}

static DWORD GetCompartmentDword(IUnknown* obj, REFGUID guid, DWORD defaultVal = 0) {
    if (!obj) return defaultVal;
    ITfCompartmentMgr* cm = nullptr;
    DWORD res = defaultVal;
    if (SUCCEEDED(obj->QueryInterface(IID_ITfCompartmentMgr, (void**)&cm)) && cm) {
        ITfCompartment* c = nullptr;
        if (SUCCEEDED(cm->GetCompartment(guid, &c)) && c) {
            VARIANT v;
            VariantInit(&v);
            if (SUCCEEDED(c->GetValue(&v)) && v.vt == VT_I4) {
                res = (DWORD)v.lVal;
            }
            VariantClear(&v);
            c->Release();
        }
        cm->Release();
    }
    return res;
}

} // namespace

TextService::TextService(HINSTANCE hInst) : m_hInst(hInst) {}

TextService::~TextService() {
    Deactivate();
}

STDMETHODIMP TextService::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_INVALIDARG;
    if (riid == IID_IUnknown || riid == IID_ITfTextInputProcessor || riid == IID_ITfTextInputProcessorEx) {
        *ppv = static_cast<ITfTextInputProcessorEx*>(this);
    } else if (riid == IID_ITfThreadMgrEventSink) {
        *ppv = static_cast<ITfThreadMgrEventSink*>(this);
    } else if (riid == IID_ITfThreadFocusSink) {
        *ppv = static_cast<ITfThreadFocusSink*>(this);
    } else if (riid == IID_ITfActiveLanguageProfileNotifySink) {
        *ppv = static_cast<ITfActiveLanguageProfileNotifySink*>(this);
    } else if (riid == IID_ITfCompartmentEventSink) {
        *ppv = static_cast<ITfCompartmentEventSink*>(this);
    } else if (riid == IID_ITfUIElementSink) {
        *ppv = static_cast<ITfUIElementSink*>(this);
    } else if (riid == IID_ITfTextLayoutSink) {
        *ppv = static_cast<ITfTextLayoutSink*>(this);
    } else {
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) TextService::AddRef() { return InterlockedIncrement(&m_ref); }
STDMETHODIMP_(ULONG) TextService::Release() {
    ULONG r = InterlockedDecrement(&m_ref);
    if (r == 0) delete this;
    return r;
}

bool TextService::IsExcludedProcess() const {
    wchar_t path[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) return false;
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;

    static const wchar_t* const kExcluded[] = {
        L"ChsIME.exe",
        L"ChtIME.exe",
        L"ctfmon.exe",
        L"TextInputHost.exe",
        L"LockApp.exe",
        L"LogonUI.exe",
        L"consent.exe",
        L"csrss.exe",
        L"winlogon.exe",
        L"explorer.exe",
        L"ShellHost.exe",
        L"ShellExperienceHost.exe",
        L"StartMenuExperienceHost.exe",
        L"SearchHost.exe",
        L"Widgets.exe",
        L"Taskmgr.exe",
        L"MspyNoInlineTray.exe"
    };
    for (const wchar_t* ex : kExcluded) {
        if (_wcsicmp(name, ex) == 0) return true;
    }
    return false;
}

STDMETHODIMP TextService::Activate(ITfThreadMgr* ptim, TfClientId tid) {
    return ActivateEx(ptim, tid, 0);
}

STDMETHODIMP TextService::ActivateEx(ITfThreadMgr* ptim, TfClientId tid, DWORD dwFlags) {
    if (!ptim) return E_INVALIDARG;
    if (m_active) return S_OK;

    if ((dwFlags & TF_TMAE_SECUREMODE) || IsExcludedProcess()) {
        m_excluded = true;
        DebugLog("ActivateEx skipped (dwFlags=0x%lX excluded=%d)", dwFlags, m_excluded ? 1 : 0);
        return S_OK;
    }

    m_tm = ptim;
    m_tm->AddRef();
    m_tid = tid;
    m_activateFlags = dwFlags;
    m_active = true;

    CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER,
        IID_ITfInputProcessorProfileMgr, (void**)&m_profileMgr);

    DebugLog("ActivateEx tid=%lu dwFlags=0x%lX", tid, dwFlags);

    // Install process-wide TSF UI-less guard BEFORE returning from ActivateEx
    // so games calling ITfSource::AdviseSink(IID_ITfUIElementSink) afterward are wrapped to detect explicit takeover.
    SetThreadUiHijackCallback(&TextService::StaticOnExplicitUiHijack, this);
    InstallTsfUiLessGuard(m_tm);

    // Advise our own internal ITfUIElementSink (bypasses game-sink swallow hook)
    m_tm->QueryInterface(IID_ITfUIElementMgr, (void**)&m_uiElementMgr);
    AdviseInternalUIElementSink(m_tm, static_cast<ITfUIElementSink*>(this), &m_uiElementCookie);

    // Create PreeditWindow (also serves as our thread message sink)
    m_preeditWnd = new PreeditWindow(m_hInst, this);
    m_preeditWnd->Create();

    // Create Shadow DocumentMgr + Context
    HRESULT hr = m_tm->CreateDocumentMgr(&m_shadowDoc);
    if (SUCCEEDED(hr) && m_shadowDoc) {
        m_store = new ShadowTextStore(this, m_preeditWnd);
        TfEditCookie ec = 0;
        hr = m_shadowDoc->CreateContext(m_tid, 0, static_cast<ITextStoreACP*>(m_store), &m_shadowCtx, &ec);
        if (SUCCEEDED(hr) && m_shadowCtx) {
            m_shadowDoc->Push(m_shadowCtx);
        }
    }

    // Advise TSF thread sinks
    ITfSource* src = nullptr;
    if (SUCCEEDED(m_tm->QueryInterface(IID_ITfSource, (void**)&src)) && src) {
        src->AdviseSink(IID_ITfThreadMgrEventSink, static_cast<ITfThreadMgrEventSink*>(this), &m_tmEventCookie);
        src->AdviseSink(IID_ITfThreadFocusSink, static_cast<ITfThreadFocusSink*>(this), &m_threadFocusCookie);
        src->AdviseSink(IID_ITfActiveLanguageProfileNotifySink, static_cast<ITfActiveLanguageProfileNotifySink*>(this), &m_langProfileCookie);
        src->Release();
    }

    AdviseCompartment(GUID_COMPARTMENT_KEYBOARD_OPENCLOSE, &m_compOpenClose, &m_compOpenCloseCookie);
    AdviseCompartment(GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION, &m_compConversion, &m_compConversionCookie);

    // Capture current focus if any
    ITfDocumentMgr* curFocus = nullptr;
    if (SUCCEEDED(m_tm->GetFocus(&curFocus)) && curFocus) {
        if (curFocus != m_shadowDoc) {
            m_realDoc = curFocus;
            m_realDoc->AddRef();
        }
        curFocus->Release();
    }
    UpdateRealLayoutSink();

    PostDeferredSync();
    return S_OK;
}

STDMETHODIMP TextService::Deactivate() {
    if (m_excluded) {
        m_excluded = false;
        return S_OK;
    }
    if (!m_active) return S_OK;

    DebugLog("Deactivate tid=%lu", m_tid);
    m_active = false;

    UnadviseRealLayoutSink();
    DisengageShadow(true);
    UninstallTransitoryWakeHook();
    SetThreadUiHijackCallback(nullptr, nullptr);
    if (m_immObservedHwnd) {
        DetachImmHijackObserver(m_immObservedHwnd);
        m_immObservedHwnd = nullptr;
    }

    UnadviseCompartment(&m_compOpenClose, &m_compOpenCloseCookie);
    UnadviseCompartment(&m_compConversion, &m_compConversionCookie);

    if (m_tm) {
        if (m_uiElementCookie != TF_INVALID_COOKIE) {
            UnadviseInternalUIElementSink(m_tm, m_uiElementCookie);
            m_uiElementCookie = TF_INVALID_COOKIE;
        }
        ITfSource* src = nullptr;
        if (SUCCEEDED(m_tm->QueryInterface(IID_ITfSource, (void**)&src)) && src) {
            if (m_tmEventCookie != TF_INVALID_COOKIE) { src->UnadviseSink(m_tmEventCookie); m_tmEventCookie = TF_INVALID_COOKIE; }
            if (m_threadFocusCookie != TF_INVALID_COOKIE) { src->UnadviseSink(m_threadFocusCookie); m_threadFocusCookie = TF_INVALID_COOKIE; }
            if (m_langProfileCookie != TF_INVALID_COOKIE) { src->UnadviseSink(m_langProfileCookie); m_langProfileCookie = TF_INVALID_COOKIE; }
            src->Release();
        }
    }
    if (m_uiElementMgr) {
        m_uiElementMgr->Release();
        m_uiElementMgr = nullptr;
    }

    if (m_store) {
        m_store->DetachHost();
    }
    if (m_shadowDoc) {
        m_shadowDoc->Pop(TF_POPF_ALL);
        m_shadowDoc->Release();
        m_shadowDoc = nullptr;
    }
    if (m_shadowCtx) {
        m_shadowCtx->Release();
        m_shadowCtx = nullptr;
    }
    if (m_store) {
        m_store->Release();
        m_store = nullptr;
    }
    if (m_realDoc) {
        m_realDoc->Release();
        m_realDoc = nullptr;
    }
    if (m_prevAssocDoc) {
        m_prevAssocDoc->Release();
        m_prevAssocDoc = nullptr;
    }
    if (m_preeditWnd) {
        m_preeditWnd->Destroy();
        delete m_preeditWnd;
        m_preeditWnd = nullptr;
    }
    if (m_profileMgr) {
        m_profileMgr->Release();
        m_profileMgr = nullptr;
    }
    if (m_tm) {
        m_tm->Release();
        m_tm = nullptr;
    }
    m_tid = TF_CLIENTID_NULL;
    return S_OK;
}

void TextService::AdviseCompartment(REFGUID rguid, ITfCompartment** ppComp, DWORD* pCookie) {
    if (!m_tm || !ppComp || !pCookie) return;
    ITfCompartmentMgr* cm = nullptr;
    if (SUCCEEDED(m_tm->QueryInterface(IID_ITfCompartmentMgr, (void**)&cm)) && cm) {
        ITfCompartment* c = nullptr;
        if (SUCCEEDED(cm->GetCompartment(rguid, &c)) && c) {
            ITfSource* src = nullptr;
            if (SUCCEEDED(c->QueryInterface(IID_ITfSource, (void**)&src)) && src) {
                if (SUCCEEDED(src->AdviseSink(IID_ITfCompartmentEventSink, static_cast<ITfCompartmentEventSink*>(this), pCookie))) {
                    *ppComp = c;
                    c->AddRef();
                }
                src->Release();
            }
            c->Release();
        }
        cm->Release();
    }
}

void TextService::UnadviseCompartment(ITfCompartment** ppComp, DWORD* pCookie) {
    if (ppComp && *ppComp) {
        if (pCookie && *pCookie != TF_INVALID_COOKIE) {
            ITfSource* src = nullptr;
            if (SUCCEEDED((*ppComp)->QueryInterface(IID_ITfSource, (void**)&src)) && src) {
                src->UnadviseSink(*pCookie);
                src->Release();
            }
            *pCookie = TF_INVALID_COOKIE;
        }
        (*ppComp)->Release();
        *ppComp = nullptr;
    }
}

bool TextService::IsMspyActiveAndChinese() const {
    if (!m_tm || !m_profileMgr) return false;
    bool isMspy = false;
    TF_INPUTPROCESSORPROFILE act{};
    if (SUCCEEDED(m_profileMgr->GetActiveProfile(GUID_TFCAT_TIP_KEYBOARD, &act))) {
        if (act.dwProfileType == TF_PROFILETYPE_INPUTPROCESSOR &&
            act.langid == 0x0804 &&
            IsEqualCLSID(act.clsid, CLSID_ChsPinyin) &&
            IsEqualGUID(act.guidProfile, GUID_ProfileMspy)) {
            isMspy = true;
        }
    }
    if (!isMspy) return false;

    DWORD openClose = GetCompartmentDword(m_tm, GUID_COMPARTMENT_KEYBOARD_OPENCLOSE, 0);
    DWORD conv = GetCompartmentDword(m_tm, GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION, 0);
    return (openClose != 0) && ((conv & TF_CONVERSIONMODE_NATIVE) != 0);
}

bool TextService::IsDocEligibleForShadow(ITfDocumentMgr* doc) const {
    if (!doc || doc == m_shadowDoc) return false;
    ITfContext* ctx = nullptr;
    if (FAILED(doc->GetTop(&ctx)) || !ctx) return false;

    bool eligible = true;
    TF_STATUS st{};
    if (SUCCEEDED(ctx->GetStatus(&st))) {
        if (st.dwDynamicFlags & TS_SD_READONLY) {
            eligible = false;
        }
    }
    if (eligible && IsCompartmentNonZero(ctx, GUID_COMPARTMENT_KEYBOARD_DISABLED)) {
        eligible = false;
    }
    if (eligible && IsCompartmentNonZero(ctx, GUID_COMPARTMENT_EMPTYCONTEXT)) {
        eligible = false;
    }
    ctx->Release();
    return eligible;
}

void TextService::PostDeferredSync() {
    ULONGLONG now = GetTickCount64();
    if (m_syncQueuedMs != 0 && (now - m_syncQueuedMs) < 80) return;
    if (!m_preeditWnd) return;
    HWND msgHwnd = m_preeditWnd->GetHwnd();
    if (!msgHwnd || !IsWindow(msgHwnd)) {
        m_preeditWnd->Create();
        msgHwnd = m_preeditWnd->GetHwnd();
    }
    if (msgHwnd && IsWindow(msgHwnd)) {
        if (PostMessageW(msgHwnd, WM_APP_DEFERRED_SYNC, 0, 0)) {
            m_syncQueuedMs = (now != 0) ? now : 1;
        } else {
            m_syncQueuedMs = 0;
        }
    }
}

void TextService::SyncInterceptionState() {
    m_syncQueuedMs = 0;
    if (!m_active || !m_tm || !m_shadowDoc) return;

    BOOL isThreadFocus = FALSE;
    m_tm->IsThreadFocus(&isThreadFocus);
    bool wantShadow = isThreadFocus && IsEnabledFast() && IsMspyActiveAndChinese() && IsDocEligibleForShadow(m_realDoc);

    DebugLog("SyncInterceptionState wantShadow=%d curIntercept=%d threadFocus=%d realDoc=%p",
        wantShadow ? 1 : 0, m_intercepting ? 1 : 0, isThreadFocus ? 1 : 0, m_realDoc);

    if (wantShadow) {
        if (!m_intercepting) {
            EngageShadow();
        } else {
            // Ensure shadowDoc still holds focus
            ITfDocumentMgr* cur = nullptr;
            if (SUCCEEDED(m_tm->GetFocus(&cur))) {
                if (cur != m_shadowDoc) {
                    ScopedBoolFlag guard(m_switchingFocus);
                    m_tm->SetFocus(m_shadowDoc);
                }
                if (cur) cur->Release();
            }
        }
    } else {
        if (m_intercepting) {
            DisengageShadow(true);
        }
    }
}

void TextService::EngageShadow() {
    if (!m_tm || !m_shadowDoc || !m_realDoc || m_intercepting) return;

    ScopedBoolFlag guard(m_switchingFocus);

    // Determine focused HWND and whether realCtx is CUAS/transitory
    m_realCtxIsTransitory = false;
    HWND hwnd = GetFocus();
    {
        ITfContext* realCtx = nullptr;
        if (SUCCEEDED(m_realDoc->GetTop(&realCtx)) && realCtx) {
            TF_STATUS st{};
            if (SUCCEEDED(realCtx->GetStatus(&st))) {
                m_realCtxIsTransitory = (st.dwStaticFlags & TS_SS_TRANSITORY) != 0;
            }
            if (!hwnd) {
                ITfContextView* view = nullptr;
                if (SUCCEEDED(realCtx->GetActiveView(&view)) && view) {
                    view->GetWnd(&hwnd);
                    view->Release();
                }
            }
            realCtx->Release();
        }
    }
    m_realHwnd = hwnd;

    if (m_prevAssocDoc) {
        m_prevAssocDoc->Release();
        m_prevAssocDoc = nullptr;
    }
    m_associated = false;

    if (m_realHwnd && IsWindow(m_realHwnd)) {
        if (SUCCEEDED(m_tm->AssociateFocus(m_realHwnd, m_shadowDoc, &m_prevAssocDoc))) {
            m_associated = true;
        }
    }

    HRESULT hr = m_tm->SetFocus(m_shadowDoc);
    if (SUCCEEDED(hr)) {
        m_intercepting = true;

        // Attach passive IMM32 observer for CUAS/transitory windows so legacy IMM32-only games
        // that strip ISC_SHOWUIALLCANDIDATEWINDOW are detected cleanly without misclassifying Qt/desktop apps.
        if (m_realCtxIsTransitory && m_realHwnd && IsWindow(m_realHwnd)) {
            if (m_immObservedHwnd && m_immObservedHwnd != m_realHwnd) {
                DetachImmHijackObserver(m_immObservedHwnd);
                m_immObservedHwnd = nullptr;
            }
            if (m_immObservedHwnd != m_realHwnd) {
                AttachImmHijackObserver(m_realHwnd);
                m_immObservedHwnd = m_realHwnd;
            }
        }

        // Only enter Game Unified Mode when the app/game EXPLICITLY requested IME UI takeover
        // (via TSF ITfUIElementSink::BeginUIElement returning *pbShow = FALSE, or IMM32 WM_IME_SETCONTEXT
        // stripping ISC_SHOWUIALLCANDIDATEWINDOW). Desktop apps like Electron/Chromium/Qt stay in default mode!
        m_isGameMode = (IsForceNativeUIFast() && IsThreadAppHijackingUi());
        if (m_isGameMode) {
            UnadviseRealLayoutSink();
        } else {
            UpdateRealLayoutSink();
        }
        if (m_isGameMode && m_realHwnd && IsWindow(m_realHwnd)) {
            if (m_immGuardedHwnd && m_immGuardedHwnd != m_realHwnd) {
                DetachImmUiGuard(m_immGuardedHwnd);
                m_immGuardedHwnd = nullptr;
            }
            if (m_immGuardedHwnd != m_realHwnd && AttachImmUiGuard(m_realHwnd)) {
                m_immGuardedHwnd = m_realHwnd;
            }
        }
        // Check once on EngageShadow whether out-of-process overlay host is running
        m_hasRemoteOverlay = (FindWindowW(kOverlayHostClassName, nullptr) != nullptr);
        m_lastOverlayCheckMs = GetTickCount64();
        SetThreadSuppressNativeCandidateUI(IsGameUnifiedMode());
        if (m_realCtxIsTransitory && m_realHwnd && IsWindow(m_realHwnd)) {
            InstallTransitoryWakeHook(m_realHwnd);
        }
        WakeTargetMessageLoop();

        DebugLog("EngageShadow OK realDoc=%p realHwnd=%p prevAssoc=%p transitory=%d gameMode=%d explicitHijack=%d",
            m_realDoc, m_realHwnd, m_prevAssocDoc, m_realCtxIsTransitory ? 1 : 0, m_isGameMode ? 1 : 0,
            IsThreadAppHijackingUi() ? 1 : 0);
    } else {
        DebugLog("EngageShadow FAILED hr=0x%08lX", hr);
        if (m_associated && m_realHwnd && IsWindow(m_realHwnd)) {
            ITfDocumentMgr* tmp = nullptr;
            m_tm->AssociateFocus(m_realHwnd, m_prevAssocDoc, &tmp);
            if (tmp) tmp->Release();
        }
        if (m_prevAssocDoc) { m_prevAssocDoc->Release(); m_prevAssocDoc = nullptr; }
        m_associated = false;
    }
}

void TextService::DisengageShadow(bool restoreFocus) {
    m_isGameMode = false;
    SetThreadSuppressNativeCandidateUI(false);
    UninstallTransitoryWakeHook();

    if (!m_intercepting) {
        if (m_preeditWnd) m_preeditWnd->Hide(true);
        return;
    }

    ScopedBoolFlag guard(m_switchingFocus);

    CancelShadowComposition();
    ClearShadowBuffer();
    if (m_preeditWnd) m_preeditWnd->Hide(true);

    if (m_immGuardedHwnd) {
        DetachImmUiGuard(m_immGuardedHwnd);
        m_immGuardedHwnd = nullptr;
    }

    if (m_associated && m_tm && m_realHwnd && IsWindow(m_realHwnd)) {
        // When restoreFocus==false and the SAME window switched its own ITfDocumentMgr
        // (e.g., Chromium/Electron switching between disabled/text docs on Chrome_WidgetWin_1),
        // avoid clobbering the app's newly associated doc with stale m_prevAssocDoc.
        if (restoreFocus || m_realHwnd != GetFocus()) {
            ITfDocumentMgr* tmp = nullptr;
            m_tm->AssociateFocus(m_realHwnd, m_prevAssocDoc, &tmp);
            if (tmp) tmp->Release();
        }
    }
    if (m_prevAssocDoc) {
        m_prevAssocDoc->Release();
        m_prevAssocDoc = nullptr;
    }
    m_associated = false;

    if (restoreFocus && m_tm && m_realDoc) {
        m_tm->SetFocus(m_realDoc);
    }

    WakeTargetMessageLoop();
    m_intercepting = false;
    DebugLog("DisengageShadow restoreFocus=%d realDoc=%p", restoreFocus ? 1 : 0, m_realDoc);
}

void TextService::CancelShadowComposition() {
    if (m_store) m_store->ForceHidePreedit();
    if (!m_shadowCtx || !m_store) return;
    if (!m_store->IsInComposition()) return;

    m_store->SetClearing(true);
    ITfContextOwnerCompositionServices* compSvc = nullptr;
    if (SUCCEEDED(m_shadowCtx->QueryInterface(IID_ITfContextOwnerCompositionServices, (void**)&compSvc)) && compSvc) {
        compSvc->TerminateComposition(nullptr);
        compSvc->Release();
    }
    m_store->SetClearing(false);
}

void TextService::ClearShadowBuffer() {
    if (!m_shadowCtx || !m_store) return;
    m_store->SetClearing(true);
    HRESULT hrSess = S_OK;
    auto* clr = new ClearShadowEditSession(m_shadowCtx);
    m_shadowCtx->RequestEditSession(m_tid, clr, TF_ES_ASYNCDONTCARE | TF_ES_READWRITE, &hrSess);
    clr->Release();
    m_store->SetClearing(false);
    m_store->ForceHidePreedit();
}

// ITfThreadMgrEventSink
STDMETHODIMP TextService::OnInitDocumentMgr(ITfDocumentMgr*) { return S_OK; }

STDMETHODIMP TextService::OnUninitDocumentMgr(ITfDocumentMgr* pdim) {
    if (pdim && pdim == m_realDoc) {
        DebugLog("OnUninitDocumentMgr realDoc=%p", pdim);
        UnadviseRealLayoutSink();
        DisengageShadow(false);
        m_realDoc->Release();
        m_realDoc = nullptr;
        m_realHwnd = nullptr;
    }
    return S_OK;
}

STDMETHODIMP TextService::OnSetFocus(ITfDocumentMgr* pdimFocus, ITfDocumentMgr* pdimPrevFocus) {
    if (m_switchingFocus || !m_active) return S_OK;
    if (pdimFocus == m_shadowDoc) return S_OK;

    DebugLog("OnSetFocus new=%p prev=%p curReal=%p", pdimFocus, pdimPrevFocus, m_realDoc);

    // If switching away from an intercepted document to a different real document (or NULL)
    if (m_intercepting) {
        DisengageShadow(false);
    }

    if (m_realDoc) {
        m_realDoc->Release();
        m_realDoc = nullptr;
    }
    if (pdimFocus) {
        m_realDoc = pdimFocus;
        m_realDoc->AddRef();
    }
    HWND newFocus = GetFocus();
    if (newFocus != m_immObservedHwnd) {
        if (m_immObservedHwnd) {
            DetachImmHijackObserver(m_immObservedHwnd);
            m_immObservedHwnd = nullptr;
        }
        ResetThreadImmUiHijack();
        if (m_realDoc && newFocus && IsWindow(newFocus)) {
            ITfContext* topCtx = nullptr;
            if (SUCCEEDED(m_realDoc->GetTop(&topCtx)) && topCtx) {
                TF_STATUS st{};
                if (SUCCEEDED(topCtx->GetStatus(&st)) && (st.dwStaticFlags & TS_SS_TRANSITORY)) {
                    AttachImmHijackObserver(newFocus);
                    m_immObservedHwnd = newFocus;
                }
                topCtx->Release();
            }
        }
    }
    m_realHwnd = newFocus;
    m_hasValidCaret = false;
    m_lastCaretQueryMs = 0;
    UpdateRealLayoutSink();

    PostDeferredSync();
    return S_OK;
}

STDMETHODIMP TextService::OnPushContext(ITfContext*) {
    if (m_active && !m_switchingFocus) {
        UpdateRealLayoutSink();
        if (!m_intercepting) PostDeferredSync();
    }
    return S_OK;
}
STDMETHODIMP TextService::OnPopContext(ITfContext* pic) {
    if (pic && pic == m_layoutSinkCtx) {
        UnadviseRealLayoutSink();
        UpdateRealLayoutSink();
    }
    return S_OK;
}

// ITfThreadFocusSink
STDMETHODIMP TextService::OnSetThreadFocus() {
    if (!m_active) return S_OK;
    DebugLog("OnSetThreadFocus");
    PostDeferredSync();
    return S_OK;
}

STDMETHODIMP TextService::OnKillThreadFocus() {
    if (!m_active) return S_OK;
    DebugLog("OnKillThreadFocus");
    CancelShadowComposition();
    if (m_preeditWnd) m_preeditWnd->Hide(true);
    return S_OK;
}

// ITfActiveLanguageProfileNotifySink
STDMETHODIMP TextService::OnActivated(REFCLSID clsid, REFGUID guidProfile, BOOL fActivated) {
    if (!m_active) return S_OK;
    DebugLog("OnActivated fActivated=%d isMspy=%d", fActivated ? 1 : 0,
        (IsEqualCLSID(clsid, CLSID_ChsPinyin) && IsEqualGUID(guidProfile, GUID_ProfileMspy)) ? 1 : 0);
    PostDeferredSync();
    return S_OK;
}

// ITfCompartmentEventSink
STDMETHODIMP TextService::OnChange(REFGUID) {
    if (!m_active) return S_OK;
    PostDeferredSync();
    return S_OK;
}

// ITfUIElementSink
STDMETHODIMP TextService::BeginUIElement(DWORD dwUIElementId, BOOL* pbShow) {
    if (!m_active || !pbShow) return S_OK;
    m_activeCandElementId = dwUIElementId;
    if (IsGameUnifiedMode()) {
        // Suppress ChsIME's in-thread CandidateWindow.Host so it NEVER stalls DirectX/game render thread!
        *pbShow = FALSE;
    } else {
        // Desktop mode (or fallback when overlay host isn't running): ALWAYS set *pbShow = TRUE
        // because pbShow is an [out] parameter that msctf initializes to FALSE!
        *pbShow = TRUE;
    }
    WakeTargetMessageLoop();
    return S_OK;
}

STDMETHODIMP TextService::UpdateUIElement(DWORD dwUIElementId) {
    if (!m_active || !IsGameUnifiedMode() || !m_uiElementMgr || !m_preeditWnd) return S_OK;

    ITfUIElement* el = nullptr;
    if (SUCCEEDED(m_uiElementMgr->GetUIElement(dwUIElementId, &el)) && el) {
        ITfCandidateListUIElement* cl = nullptr;
        if (SUCCEEDED(el->QueryInterface(IID_ITfCandidateListUIElement, (void**)&cl)) && cl) {
            UINT count = 0, sel = 0, curPage = 0, pageCnt = 0;
            cl->GetCount(&count);
            cl->GetSelection(&sel);
            cl->GetCurrentPage(&curPage);
            cl->GetPageIndex(nullptr, 0, &pageCnt);

            std::vector<UINT> pages(pageCnt);
            if (pageCnt > 0) cl->GetPageIndex(pages.data(), pageCnt, &pageCnt);

            UINT start = (curPage < pageCnt) ? pages[curPage] : 0;
            UINT end = (curPage + 1 < pageCnt) ? pages[curPage + 1] : count;
            if (end > count) end = count;
            if (end > start + 10) end = start + 10;

            CandidateSnapshot snap;
            snap.active = (count > 0 && end > start);
            snap.curPage = (int)curPage;
            snap.totalPages = (int)pageCnt;
            snap.selectedIdx = (sel >= start && sel < end) ? (int)(sel - start) : 0;
            snap.items.reserve(end > start ? (end - start) : 0);

            for (UINT i = start; i < end; ++i) {
                BSTR bstr = nullptr;
                if (SUCCEEDED(cl->GetString(i, &bstr)) && bstr) {
                    snap.items.emplace_back(bstr, SysStringLen(bstr));
                    SysFreeString(bstr);
                }
            }
            m_preeditWnd->UpdateCandidates(snap);
            cl->Release();
            WakeTargetMessageLoop();
        }
        el->Release();
    }
    return S_OK;
}

STDMETHODIMP TextService::EndUIElement(DWORD dwUIElementId) {
    if (!m_active) return S_OK;
    if (dwUIElementId == m_activeCandElementId) {
        m_activeCandElementId = (DWORD)-1;
        if (m_preeditWnd) {
            CandidateSnapshot empty;
            m_preeditWnd->UpdateCandidates(empty);
        }
    }
    if (!m_intercepting && IsEnabledFast()) {
        PostDeferredSync();
    }
    WakeTargetMessageLoop();
    return S_OK;
}

bool TextService::IsGameUnifiedMode() const {
    if (!m_intercepting || !m_isGameMode || !IsEnabledFast() || !IsForceNativeUIFast()) {
        return false;
    }
    return m_hasRemoteOverlay;
}

void TextService::StaticOnExplicitUiHijack(void* ctx) {
    if (ctx) static_cast<TextService*>(ctx)->OnExplicitUiHijackDetected();
}

void TextService::OnExplicitUiHijackDetected() {
    if (!m_active || !IsEnabledFast() || !IsForceNativeUIFast()) return;
    bool wasGameMode = m_isGameMode;
    m_isGameMode = true;
    UnadviseRealLayoutSink();
    m_hasRemoteOverlay = (FindWindowW(kOverlayHostClassName, nullptr) != nullptr);
    m_lastOverlayCheckMs = GetTickCount64();

    if (m_intercepting && m_realHwnd && IsWindow(m_realHwnd)) {
        if (m_immGuardedHwnd && m_immGuardedHwnd != m_realHwnd) {
            DetachImmUiGuard(m_immGuardedHwnd);
            m_immGuardedHwnd = nullptr;
        }
        if (m_immGuardedHwnd != m_realHwnd && AttachImmUiGuard(m_realHwnd)) {
            m_immGuardedHwnd = m_realHwnd;
        }
    }
    SetThreadSuppressNativeCandidateUI(IsGameUnifiedMode());

    if (!wasGameMode) {
        m_hasValidCaret = false;
        m_lastCaretQueryMs = 0;
        DebugLog("OnExplicitUiHijackDetected -> switched to GameUnifiedMode=%d", IsGameUnifiedMode() ? 1 : 0);
        if (m_store && m_store->IsInComposition()) {
            m_store->RefreshPreeditUI();
        }
    }
}

void TextService::WakeTargetMessageLoop() {
    // When TSF/msctf eats WM_KEYDOWN/WM_KEYUP for our ShadowDoc, the target WinForms/XNA game HWND
    // (like Terraria.exe) receives WM_NULL instead of WM_IME_COMPOSITION, which causes
    // .NET WinForms FPushMessageLoop to skip Application.Idle and sleep indefinitely in WaitMessage()!
    // Posting a harmless registered message directly to m_realHwnd re-arms Application.Idle cleanly.
    if (!m_realCtxIsTransitory || !m_realHwnd || !IsWindow(m_realHwnd)) return;
    UINT wakeMsg = GetWakeIdleMsg();
    if (wakeMsg) {
        g_tlsWokeInHook = true;
        PostMessageW(m_realHwnd, wakeMsg, 0, 0);
    }
}

void TextService::UnadviseRealLayoutSink() {
    if (m_layoutSinkCtx) {
        if (m_layoutSinkCookie != TF_INVALID_COOKIE) {
            ITfSource* src = nullptr;
            if (SUCCEEDED(m_layoutSinkCtx->QueryInterface(IID_ITfSource, (void**)&src)) && src) {
                src->UnadviseSink(m_layoutSinkCookie);
                src->Release();
            }
            m_layoutSinkCookie = TF_INVALID_COOKIE;
        }
        m_layoutSinkCtx->Release();
        m_layoutSinkCtx = nullptr;
    }
}

void TextService::UpdateRealLayoutSink() {
    if (!m_active || m_isGameMode || !m_realDoc) {
        UnadviseRealLayoutSink();
        return;
    }
    ITfContext* topCtx = nullptr;
    if (FAILED(m_realDoc->GetTop(&topCtx)) || !topCtx) {
        UnadviseRealLayoutSink();
        return;
    }
    if (topCtx == m_layoutSinkCtx) {
        topCtx->Release();
        return;
    }
    UnadviseRealLayoutSink();
    ITfSource* src = nullptr;
    if (SUCCEEDED(topCtx->QueryInterface(IID_ITfSource, (void**)&src)) && src) {
        DWORD cookie = TF_INVALID_COOKIE;
        if (SUCCEEDED(src->AdviseSink(IID_ITfTextLayoutSink, static_cast<ITfTextLayoutSink*>(this), &cookie))) {
            m_layoutSinkCtx = topCtx;
            m_layoutSinkCtx->AddRef();
            m_layoutSinkCookie = cookie;
            RequestPassiveCaretCapture();
        }
        src->Release();
    }
    topCtx->Release();
}

void TextService::RequestPassiveCaretCapture() {
    if (!m_active || m_isGameMode || !m_layoutSinkCtx) return;
    if (m_store && m_store->IsInComposition()) return;
    if (m_passiveCaretPending) return;

    m_passiveCaretPending = true;
    auto* es = new PassiveCaretEditSession(this, m_layoutSinkCtx);
    HRESULT hrSess = S_OK;
    m_layoutSinkCtx->RequestEditSession(m_tid, es, TF_ES_READ, &hrSess);
    es->Release();
}

STDMETHODIMP TextService::OnLayoutChange(ITfContext* pContext, TfLayoutCode lcode, ITfContextView*) {
    if (!m_active || m_isGameMode || !pContext || pContext != m_layoutSinkCtx) return S_OK;
    if (lcode != TF_LC_CHANGE) return S_OK;
    RequestPassiveCaretCapture();
    return S_OK;
}

void TextService::OnPassiveCaretCaptured(const RECT& rc, bool isWideFallback) {
    if (!m_active || m_isGameMode || isWideFallback) return;
    HWND hwnd = GetRealFocusHwnd();
    if (!hwnd || !IsWindow(hwnd)) return;
    RECT wr{};
    if (GetWindowRect(hwnd, &wr)) {
        if (rc.left < wr.left - 32 || rc.left > wr.right + 32 || rc.top < wr.top - 32 || rc.top > wr.bottom + 32) {
            return;
        }
    }
    m_lastNarrowCaret = rc;
    m_lastNarrowHwnd = hwnd;
    m_hasNarrowCaret = true;
    DebugLog("OnLayoutChange narrowCaret hwnd=%p rc=[%ld,%ld,%ld,%ld]", hwnd, rc.left, rc.top, rc.right, rc.bottom);
}

// IShadowStoreHost
RECT TextService::GetRealCaretRect() {
    ULONGLONG now = GetTickCount64();
    if (m_hasValidCaret && (now - m_lastCaretQueryMs) < 50) {
        return m_lastValidCaret;
    }

    HWND hwnd = GetRealFocusHwnd();
    RECT wr{};
    bool hasWr = (hwnd && IsWindow(hwnd) && GetWindowRect(hwnd, &wr));

    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    bool hasGtiCaret = (GetGUIThreadInfo(GetCurrentThreadId(), &gti) && gti.hwndCaret != nullptr);

    RECT work = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (hasWr) {
        HMONITOR hMon = MonitorFromRect(&wr, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (hMon && GetMonitorInfoW(hMon, &mi)) work = mi.rcWork;
    }

    // Fast path ONLY for confirmed UI-hijacking games:
    // NEVER invoke synchronous nested realCtx->RequestEditSession or WM_IME_REQUEST inside ShadowTextStore's lock
    // on DirectX/XNA game loops! Anchor cleanly at lower-center.
    if (m_isGameMode) {
        RECT anchor = { 200, 200, 202, 224 };
        if (hasWr) {
            int winW = wr.right - wr.left;
            int winH = wr.bottom - wr.top;
            if (winW >= 400 && winH >= 300) {
                int anchorX = wr.left + std::max(40, winW / 2 - 160);
                int anchorY = wr.bottom - std::min(180, winH / 4);
                anchorX = std::clamp(anchorX, (int)work.left + 20, std::max((int)work.left + 20, (int)work.right - 460));
                anchorY = std::clamp(anchorY, (int)work.top + 40, std::max((int)work.top + 40, (int)work.bottom - 160));
                anchor = { anchorX, anchorY, anchorX + 2, anchorY + 24 };
            } else {
                anchor = { wr.left + 16, wr.top + 32, wr.left + 18, wr.top + 54 };
            }
        }
        m_lastValidCaret = anchor;
        m_hasValidCaret = true;
        m_lastCaretQueryMs = now;
        return anchor;
    }

    // Query TSF realCtx first for all non-game desktop apps (Chromium/Electron/VS Code EditContext
    // sets TS_SS_TRANSITORY on its native TSFTextStore, so do NOT skip when m_realCtxIsTransitory!).
    auto isNearWindow = [&](int x, int y) {
        if (!hasWr) return (x > 0 || y > 0);
        return (x >= wr.left - 32 && x <= wr.right + 32 && y >= wr.top - 32 && y <= wr.bottom + 32);
    };

    if (m_realDoc) {
        ITfContext* realCtx = nullptr;
        if (SUCCEEDED(m_realDoc->GetTop(&realCtx)) && realCtx) {
            auto* es = new GetCaretRectEditSession(realCtx);
            HRESULT hrSess = S_OK;
            HRESULT hrReq = realCtx->RequestEditSession(m_tid, es, TF_ES_SYNC | TF_ES_READ, &hrSess);
            bool inBounds = es->m_ok && isNearWindow(es->m_rc.left, es->m_rc.top);
            DebugLog("GetRealCaretRect TSF transitory=%d hrReq=0x%08lX hrSess=0x%08lX sel=[%ld,%ld] extHr=0x%08lX ok=%d wide=%d inBounds=%d rc=[%ld,%ld,%ld,%ld]",
                m_realCtxIsTransitory ? 1 : 0, hrReq, hrSess, es->m_selStart, es->m_selEnd, es->m_extHr,
                es->m_ok ? 1 : 0, es->m_isWideLineFallback ? 1 : 0, inBounds ? 1 : 0,
                es->m_rc.left, es->m_rc.top, es->m_rc.right, es->m_rc.bottom);
            if (inBounds) {
                RECT resolved = es->m_rc;
                if (!es->m_isWideLineFallback) {
                    m_lastNarrowCaret = resolved;
                    m_lastNarrowHwnd = hwnd;
                    m_hasNarrowCaret = true;
                } else {
                    // Wide full-line fallback (e.g. VS Code EditContext when text is selected:
                    // left = editor contentLeft, right = editor right, top/bottom = exact line Y).
                    // Recover X from the last narrow caret captured right before selection on the same line,
                    // or from the mouse cursor if currently hovering on that line.
                    bool recovered = false;
                    if (m_hasNarrowCaret && m_lastNarrowHwnd == hwnd &&
                        m_lastNarrowCaret.top >= es->m_rc.top - 8 &&
                        m_lastNarrowCaret.bottom <= es->m_rc.bottom + 8 &&
                        m_lastNarrowCaret.left >= es->m_rc.left - 4 &&
                        m_lastNarrowCaret.left <= es->m_rc.right + 4) {
                        resolved = { m_lastNarrowCaret.left, m_lastNarrowCaret.top, m_lastNarrowCaret.left + 2, m_lastNarrowCaret.bottom };
                        recovered = true;
                        DebugLog("GetRealCaretRect wideFallback -> lastNarrowCaret=[%ld,%ld,%ld,%ld]",
                            resolved.left, resolved.top, resolved.right, resolved.bottom);
                    }
                    if (!recovered) {
                        POINT pt{};
                        if (GetCursorPos(&pt) &&
                            pt.y >= es->m_rc.top - 10 && pt.y <= es->m_rc.bottom + 10 &&
                            pt.x >= es->m_rc.left && pt.x <= es->m_rc.right) {
                            LONG lineH = std::clamp(es->m_rc.bottom - es->m_rc.top, 18L, 48L);
                            LONG top = ((es->m_rc.bottom - es->m_rc.top) > 60) ? (pt.y - lineH / 2) : es->m_rc.top;
                            resolved = { pt.x, top, pt.x + 2, top + lineH };
                            recovered = true;
                            DebugLog("GetRealCaretRect wideFallback -> cursorPos=[%ld,%ld,%ld,%ld]",
                                resolved.left, resolved.top, resolved.right, resolved.bottom);
                        }
                    }
                    if (!recovered) {
                        LONG lineH = std::clamp(es->m_rc.bottom - es->m_rc.top, 18L, 48L);
                        resolved = { es->m_rc.left, es->m_rc.top, es->m_rc.left + 2, es->m_rc.top + lineH };
                        DebugLog("GetRealCaretRect wideFallback -> lineStart=[%ld,%ld,%ld,%ld]",
                            resolved.left, resolved.top, resolved.right, resolved.bottom);
                    }
                }
                m_lastValidCaret = resolved;
                m_hasValidCaret = true;
                m_lastCaretQueryMs = now;
                es->Release();
                realCtx->Release();
                return m_lastValidCaret;
            }
            es->Release();
            realCtx->Release();
        }
    }

    // Fallback 1: Win32 GUIThreadInfo caret (standard Win32 EDIT / legacy controls)
    if (hasGtiCaret) {
        RECT rc = gti.rcCaret;
        if (rc.bottom > rc.top || rc.right > rc.left) {
            POINT tl = { rc.left, rc.top };
            POINT br = { rc.right, rc.bottom };
            ClientToScreen(gti.hwndCaret, &tl);
            ClientToScreen(gti.hwndCaret, &br);
            m_lastValidCaret = { tl.x, tl.y, br.x, br.y };
            m_hasValidCaret = true;
            m_lastCaretQueryMs = now;
            return m_lastValidCaret;
        }
    }

    // Fallback 2: Custom-caret IMM32 desktop apps (Qt / Notepad--, GTK, Java Swing, etc.)
    if (m_realCtxIsTransitory && hwnd && IsWindow(hwnd)) {
        // 2a: WM_IME_REQUEST(IMR_QUERYCHARPOSITION) — supported by Qt (Notepad--), Scintilla, etc.
        IMECHARPOSITION icp{};
        icp.dwSize = sizeof(icp);
        icp.dwCharPos = 0;
        DWORD_PTR res = 0;
        if (SendMessageTimeoutW(hwnd, WM_IME_REQUEST, IMR_QUERYCHARPOSITION, reinterpret_cast<LPARAM>(&icp),
                                SMTO_ABORTIFHUNG | SMTO_NORMAL, 50, &res) && res != 0) {
            if ((icp.pt.x != 0 || icp.pt.y != 0) && isNearWindow(icp.pt.x, icp.pt.y)) {
                int lh = (icp.cLineHeight > 4 && icp.cLineHeight < 200) ? (int)icp.cLineHeight : 24;
                m_lastValidCaret = { icp.pt.x, icp.pt.y, icp.pt.x + 2, icp.pt.y + lh };
                m_hasValidCaret = true;
                m_lastCaretQueryMs = now;
                return m_lastValidCaret;
            }
        }

        // 2b: IMM32 ImmGetCompositionWindow / ImmGetCandidateWindow
        HIMC hImc = ImmGetContext(hwnd);
        if (hImc) {
            POINT pt{};
            bool gotPt = false;
            COMPOSITIONFORM cf{};
            if (ImmGetCompositionWindow(hImc, &cf) && cf.dwStyle != CFS_DEFAULT) {
                pt = cf.ptCurrentPos;
                gotPt = true;
            } else {
                CANDIDATEFORM cand{};
                cand.dwIndex = 0;
                if (ImmGetCandidateWindow(hImc, 0, &cand) && cand.dwStyle != CFS_DEFAULT) {
                    pt = cand.ptCurrentPos;
                    gotPt = true;
                }
            }
            ImmReleaseContext(hwnd, hImc);

            if (gotPt && (pt.x > 0 || pt.y > 0)) {
                ClientToScreen(hwnd, &pt);
                if (isNearWindow(pt.x, pt.y)) {
                    m_lastValidCaret = { pt.x, pt.y, pt.x + 2, pt.y + 24 };
                    m_hasValidCaret = true;
                    m_lastCaretQueryMs = now;
                    return m_lastValidCaret;
                }
            }
        }
    }

    if (m_hasValidCaret) return m_lastValidCaret;

    if (hasWr) {
        return { wr.left + 16, wr.top + 32, wr.left + 18, wr.top + 54 };
    }
    return { 200, 200, 202, 224 };
}

HWND TextService::GetRealFocusHwnd() {
    HWND h = GetFocus();
    if (h) return h;
    if (m_realHwnd && IsWindow(m_realHwnd)) return m_realHwnd;
    return GetForegroundWindow();
}

void TextService::QueueCommitDirect(const std::wstring& text) {
    if (text.empty()) return;
    if (m_preeditWnd && m_preeditWnd->GetHwnd()) {
        auto* copy = new std::wstring(text);
        PostMessageW(m_preeditWnd->GetHwnd(), WM_APP_COMMIT_DIRECT, 0, reinterpret_cast<LPARAM>(copy));
    }
}

void TextService::QueueFlushCommit() {
    ULONGLONG now = GetTickCount64();
    if (m_flushQueuedMs != 0 && (now - m_flushQueuedMs) < 80) return;
    if (!m_preeditWnd) return;
    HWND msgHwnd = m_preeditWnd->GetHwnd();
    if (!msgHwnd || !IsWindow(msgHwnd)) {
        m_preeditWnd->Create();
        msgHwnd = m_preeditWnd->GetHwnd();
    }
    if (msgHwnd && IsWindow(msgHwnd)) {
        if (PostMessageW(msgHwnd, WM_APP_FLUSH_COMMIT, 0, 0)) {
            m_flushQueuedMs = (now != 0) ? now : 1;
        } else {
            m_flushQueuedMs = 0;
        }
    }
}

// IPreeditHostCallbacks
void TextService::OnHostCommitDirect(const std::wstring& text) {
    if (!m_active || text.empty()) return;
    CommitTextToRealApp(text);
}

void TextService::OnHostFlushCommit() {
    m_flushQueuedMs = 0;
    if (!m_active || !m_store) return;

    // If a new composition already started before we flushed, don't wipe it!
    if (m_store->IsInComposition()) return;

    std::wstring text = m_store->PeekUncommittedText();
    bool needClear = m_store->HasText();
    m_store->MarkAllCommitted();

    // Clear shadow buffer synchronously BEFORE committing to real app so shadow is clean immediately
    if (needClear) {
        m_store->SetClearing(true);
        HRESULT hrSess = S_OK;
        auto* clr = new ClearShadowEditSession(m_shadowCtx);
        m_shadowCtx->RequestEditSession(m_tid, clr, TF_ES_SYNC | TF_ES_READWRITE, &hrSess);
        clr->Release();
        m_store->SetClearing(false);
        m_store->ResetStateLocal();
    }

    if (!text.empty()) {
        CommitTextToRealApp(text);
        m_lastCaretQueryMs = 0; // Refresh caret position after text insertion
    }
    WakeTargetMessageLoop();
}

void TextService::CommitTextToRealApp(const std::wstring& text) {
    if (!m_active || text.empty()) return;

    DebugLog("CommitTextToRealApp '%s' realDoc=%p", WideToUtf8(text).c_str(), m_realDoc);

    bool committed = false;

    if (m_realDoc && !m_realCtxIsTransitory) {
        ITfContext* realCtx = nullptr;
        if (SUCCEEDED(m_realDoc->GetTop(&realCtx)) && realCtx) {
            TF_STATUS st{};
            bool isTransitory = false;
            if (SUCCEEDED(realCtx->GetStatus(&st))) {
                isTransitory = (st.dwStaticFlags & TS_SS_TRANSITORY) != 0;
            }
            DebugLog("realCtx status static=0x%lX dynamic=0x%lX transitory=%d",
                st.dwStaticFlags, st.dwDynamicFlags, isTransitory ? 1 : 0);

            if (!isTransitory) {
                // Commit directly on realCtx WITHOUT switching TSF focus away from m_shadowDoc!
                // Switching TSF focus would send OnSetFocus to ChsIME.exe and cancel any remaining
                // multi-clause pinyin (e.g., partial selection of "我喜欢吃" before "ping'guo").
                auto* es = new InsertCommitEditSession(realCtx, text);
                HRESULT hrSess = S_OK;
                HRESULT hr = realCtx->RequestEditSession(m_tid, es, TF_ES_SYNC | TF_ES_READWRITE, &hrSess);
                committed = SUCCEEDED(hr) && SUCCEEDED(hrSess) && es->m_inserted;
                DebugLog("Commit via direct TSF EditSession (no focus switch) hr=0x%08lX hrSess=0x%08lX ok=%d",
                    hr, hrSess, committed ? 1 : 0);
                es->Release();
            }
            realCtx->Release();
        }
    }

    if (!committed) {
        DebugLog("Falling back to Unicode input commit for '%s'", WideToUtf8(text).c_str());
        CommitViaUnicodeInput(text);
    }
}

void TextService::CommitViaUnicodeInput(const std::wstring& text) {
    HWND hwnd = GetRealFocusHwnd();
    // Try SendInput with KEYEVENTF_UNICODE (works in legacy Win32/CUAS/games/terminals)
    std::vector<INPUT> inputs;
    inputs.reserve(text.size() * 2);
    for (wchar_t ch : text) {
        INPUT down{};
        down.type = INPUT_KEYBOARD;
        down.ki.wVk = 0;
        down.ki.wScan = ch;
        down.ki.dwFlags = KEYEVENTF_UNICODE;
        inputs.push_back(down);

        INPUT up = down;
        up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        inputs.push_back(up);
    }
    if (!inputs.empty()) {
        UINT sent = SendInput((UINT)inputs.size(), inputs.data(), sizeof(INPUT));
        if (sent == 0 && hwnd && IsWindow(hwnd)) {
            // AppContainer / UIPI fallback: direct WM_CHAR
            for (wchar_t ch : text) {
                PostMessageW(hwnd, WM_CHAR, (WPARAM)ch, 1);
            }
        }
    }
}

void TextService::OnHostDeferredSync() {
    m_syncQueuedMs = 0;
    if (!m_active) return;
    SyncInterceptionState();
}
