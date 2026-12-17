#include "shadow_store.h"
#include "preedit_window.h"
#include "log.h"
#include <algorithm>

ShadowTextStore::ShadowTextStore(IShadowStoreHost* host, PreeditWindow* preeditWnd)
    : m_host(host), m_preeditWnd(preeditWnd) {}

ShadowTextStore::~ShadowTextStore() {
    if (m_sink) {
        m_sink->Release();
        m_sink = nullptr;
    }
}

void ShadowTextStore::DetachHost() {
    m_host = nullptr;
    m_preeditWnd = nullptr;
}

void ShadowTextStore::ForceHidePreedit() {
    if (m_preeditWnd) m_preeditWnd->Hide(false);
}

std::wstring ShadowTextStore::PeekUncommittedText() const {
    if ((LONG)m_text.size() <= m_committedPrefix) return L"";
    return m_text.substr(m_committedPrefix);
}

void ShadowTextStore::MarkAllCommitted() {
    m_committedPrefix = (LONG)m_text.size();
}

void ShadowTextStore::ResetStateLocal() {
    m_text.clear();
    m_selStart = 0;
    m_selEnd = 0;
    m_committedPrefix = 0;
    m_inComp = false;
    ForceHidePreedit();
}

STDMETHODIMP ShadowTextStore::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_INVALIDARG;
    if (riid == IID_IUnknown || riid == IID_ITextStoreACP) {
        *ppv = static_cast<ITextStoreACP*>(this);
    } else if (riid == IID_ITfContextOwnerCompositionSink) {
        *ppv = static_cast<ITfContextOwnerCompositionSink*>(this);
    } else {
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) ShadowTextStore::AddRef() { return InterlockedIncrement(&m_ref); }
STDMETHODIMP_(ULONG) ShadowTextStore::Release() {
    ULONG r = InterlockedDecrement(&m_ref);
    if (r == 0) delete this;
    return r;
}

STDMETHODIMP ShadowTextStore::AdviseSink(REFIID riid, IUnknown* punk, DWORD dwMask) {
    if (riid != IID_ITextStoreACPSink) return E_INVALIDARG;
    if (!punk) return E_INVALIDARG;
    if (m_sink) {
        m_sink->Release();
        m_sink = nullptr;
    }
    HRESULT hr = punk->QueryInterface(IID_ITextStoreACPSink, (void**)&m_sink);
    if (SUCCEEDED(hr)) m_sinkMask = dwMask;
    return hr;
}

STDMETHODIMP ShadowTextStore::UnadviseSink(IUnknown*) {
    if (m_sink) {
        m_sink->Release();
        m_sink = nullptr;
    }
    m_sinkMask = 0;
    return S_OK;
}

STDMETHODIMP ShadowTextStore::RequestLock(DWORD dwLockFlags, HRESULT* phrSession) {
    if (!phrSession) return E_INVALIDARG;
    if (!m_sink) return E_UNEXPECTED;

    if (m_locked) {
        if (dwLockFlags & TS_LF_SYNC) {
            *phrSession = TS_E_SYNCHRONOUS;
            return S_OK;
        }
        m_pendingLockFlags |= (dwLockFlags & (TS_LF_READ | TS_LF_READWRITE));
        *phrSession = TS_S_ASYNC;
        return S_OK;
    }

    m_locked = true;
    m_lockType = dwLockFlags & (TS_LF_READ | TS_LF_READWRITE);
    *phrSession = m_sink->OnLockGranted(m_lockType);

    while (m_pendingLockFlags != 0) {
        DWORD nextFlags = m_pendingLockFlags;
        m_pendingLockFlags = 0;
        m_lockType = (nextFlags & TS_LF_READWRITE) ? TS_LF_READWRITE : TS_LF_READ;
        m_sink->OnLockGranted(m_lockType);
    }

    m_locked = false;
    m_lockType = 0;
    if (!m_clearing && m_host) {
        m_host->WakeTargetMessageLoop();
    }
    return S_OK;
}

STDMETHODIMP ShadowTextStore::GetStatus(TS_STATUS* pdcs) {
    if (!pdcs) return E_INVALIDARG;
    pdcs->dwDynamicFlags = 0;
    pdcs->dwStaticFlags = TS_SS_NOHIDDENTEXT;
    return S_OK;
}

STDMETHODIMP ShadowTextStore::QueryInsert(LONG acpTestStart, LONG acpTestEnd, ULONG,
                                          LONG* pacpResultStart, LONG* pacpResultEnd) {
    LONG len = (LONG)m_text.size();
    acpTestStart = std::clamp<LONG>(acpTestStart, 0, len);
    acpTestEnd = std::clamp<LONG>(acpTestEnd, acpTestStart, len);
    if (pacpResultStart) *pacpResultStart = acpTestStart;
    if (pacpResultEnd) *pacpResultEnd = acpTestEnd;
    return S_OK;
}

STDMETHODIMP ShadowTextStore::GetSelection(ULONG ulIndex, ULONG ulCount, TS_SELECTION_ACP* pSelection, ULONG* pcFetched) {
    if (!pSelection || !pcFetched) return E_INVALIDARG;
    if (ulIndex != TF_DEFAULT_SELECTION && ulIndex != 0) {
        *pcFetched = 0;
        return TS_E_NOSELECTION;
    }
    if (ulCount == 0) {
        *pcFetched = 0;
        return S_OK;
    }
    pSelection[0].acpStart = m_selStart;
    pSelection[0].acpEnd = m_selEnd;
    pSelection[0].style.ase = TS_AE_END;
    pSelection[0].style.fInterimChar = FALSE;
    *pcFetched = 1;
    return S_OK;
}

STDMETHODIMP ShadowTextStore::SetSelection(ULONG ulCount, const TS_SELECTION_ACP* pSelection) {
    if (ulCount > 0 && pSelection) {
        LONG len = (LONG)m_text.size();
        m_selStart = std::clamp<LONG>(pSelection[0].acpStart, 0, len);
        m_selEnd = std::clamp<LONG>(pSelection[0].acpEnd, m_selStart, len);
        if (m_inComp && !m_clearing) {
            RefreshPreeditUI();
        }
    }
    return S_OK;
}

STDMETHODIMP ShadowTextStore::GetText(LONG acpStart, LONG acpEnd, WCHAR* pchPlain, ULONG cchPlainReq, ULONG* pcchPlainRet,
                                      TS_RUNINFO* prgRunInfo, ULONG cRunInfoReq, ULONG* pcRunInfoRet, LONG* pacpNext) {
    LONG len = (LONG)m_text.size();
    if (acpStart < 0) acpStart = 0;
    if (acpStart > len) acpStart = len;
    if (acpEnd == -1 || acpEnd > len) acpEnd = len;
    if (acpEnd < acpStart) acpEnd = acpStart;

    ULONG avail = (ULONG)(acpEnd - acpStart);
    ULONG copy = (cchPlainReq > 0 && pchPlain) ? std::min<ULONG>(avail, cchPlainReq) : 0;
    if (copy > 0) {
        memcpy(pchPlain, m_text.data() + acpStart, copy * sizeof(WCHAR));
    }
    if (pcchPlainRet) *pcchPlainRet = copy;
    if (prgRunInfo && cRunInfoReq > 0 && copy > 0) {
        prgRunInfo[0].uCount = copy;
        prgRunInfo[0].type = TS_RT_PLAIN;
        if (pcRunInfoRet) *pcRunInfoRet = 1;
    } else if (pcRunInfoRet) {
        *pcRunInfoRet = 0;
    }
    if (pacpNext) *pacpNext = acpStart + (LONG)copy;
    return S_OK;
}

STDMETHODIMP ShadowTextStore::SetText(DWORD, LONG acpStart, LONG acpEnd, const WCHAR* pchText, ULONG cch, TS_TEXTCHANGE* pChange) {
    LONG len = (LONG)m_text.size();
    acpStart = std::clamp<LONG>(acpStart, 0, len);
    acpEnd = std::clamp<LONG>(acpEnd, acpStart, len);

    std::wstring ins(pchText ? pchText : L"", cch);
    m_text.replace(acpStart, acpEnd - acpStart, ins);
    m_selStart = m_selEnd = acpStart + (LONG)cch;
    if (m_committedPrefix > (LONG)m_text.size()) {
        m_committedPrefix = (LONG)m_text.size();
    }

    if (pChange) {
        pChange->acpStart = acpStart;
        pChange->acpOldEnd = acpEnd;
        pChange->acpNewEnd = acpStart + (LONG)cch;
    }

    DebugLog("ShadowStore::SetText clearing=%d inComp=%d range=[%ld,%ld] text='%s' full='%s'",
        m_clearing ? 1 : 0, m_inComp ? 1 : 0, acpStart, acpEnd,
        WideToUtf8(ins).c_str(), WideToUtf8(m_text).c_str());

    if (!m_clearing) {
        if (!m_inComp && !m_text.empty()) {
            // Direct commit without composition (e.g. Chinese punctuation or symbol)
            if (m_host) m_host->QueueFlushCommit();
        } else if (m_inComp) {
            RefreshPreeditUI();
        }
    }
    return S_OK;
}

STDMETHODIMP ShadowTextStore::GetFormattedText(LONG, LONG, IDataObject**) { return E_NOTIMPL; }
STDMETHODIMP ShadowTextStore::GetEmbedded(LONG, REFGUID, REFIID, IUnknown**) { return E_NOTIMPL; }
STDMETHODIMP ShadowTextStore::QueryInsertEmbedded(const GUID*, const FORMATETC*, BOOL* pfInsertable) {
    if (pfInsertable) *pfInsertable = FALSE;
    return S_OK;
}
STDMETHODIMP ShadowTextStore::InsertEmbedded(DWORD, LONG, LONG, IDataObject*, TS_TEXTCHANGE*) { return E_NOTIMPL; }

STDMETHODIMP ShadowTextStore::InsertTextAtSelection(DWORD dwFlags, const WCHAR* pchText, ULONG cch,
                                                    LONG* pacpStart, LONG* pacpEnd, TS_TEXTCHANGE* pChange) {
    if (dwFlags & TS_IAS_QUERYONLY) {
        if (pacpStart) *pacpStart = m_selStart;
        if (pacpEnd) *pacpEnd = m_selEnd;
        return S_OK;
    }
    TS_TEXTCHANGE ch{};
    HRESULT hr = SetText(0, m_selStart, m_selEnd, pchText, cch, &ch);
    if (pacpStart) *pacpStart = ch.acpStart;
    if (pacpEnd) *pacpEnd = ch.acpNewEnd;
    if (pChange) *pChange = ch;
    return hr;
}

STDMETHODIMP ShadowTextStore::InsertEmbeddedAtSelection(DWORD, IDataObject*, LONG*, LONG*, TS_TEXTCHANGE*) { return E_NOTIMPL; }
STDMETHODIMP ShadowTextStore::RequestSupportedAttrs(DWORD, ULONG, const TS_ATTRID*) { return S_OK; }
STDMETHODIMP ShadowTextStore::RequestAttrsAtPosition(LONG, ULONG, const TS_ATTRID*, DWORD) { return S_OK; }
STDMETHODIMP ShadowTextStore::RequestAttrsTransitioningAtPosition(LONG, ULONG, const TS_ATTRID*, DWORD) { return S_OK; }
STDMETHODIMP ShadowTextStore::FindNextAttrTransition(LONG, LONG, ULONG, const TS_ATTRID*, DWORD,
                                                   LONG* pacpNext, BOOL* pfFound, LONG* plFoundOffset) {
    if (pacpNext) *pacpNext = 0;
    if (pfFound) *pfFound = FALSE;
    if (plFoundOffset) *plFoundOffset = 0;
    return S_OK;
}
STDMETHODIMP ShadowTextStore::RetrieveRequestedAttrs(ULONG, TS_ATTRVAL*, ULONG* pcFetched) {
    if (pcFetched) *pcFetched = 0;
    return S_OK;
}

STDMETHODIMP ShadowTextStore::GetEndACP(LONG* pacp) {
    if (!pacp) return E_INVALIDARG;
    *pacp = (LONG)m_text.size();
    return S_OK;
}

STDMETHODIMP ShadowTextStore::GetActiveView(TsViewCookie* pvcView) {
    if (!pvcView) return E_INVALIDARG;
    *pvcView = 1;
    return S_OK;
}

STDMETHODIMP ShadowTextStore::GetACPFromPoint(TsViewCookie, const POINT*, DWORD, LONG*) { return E_NOTIMPL; }

STDMETHODIMP ShadowTextStore::GetTextExt(TsViewCookie, LONG, LONG, RECT* prc, BOOL* pfClipped) {
    if (!prc) return E_INVALIDARG;
    if (pfClipped) *pfClipped = FALSE;

    RECT caretRc = m_host ? m_host->GetRealCaretRect() : RECT{ 200, 200, 202, 224 };
    if (m_inComp && m_preeditWnd) {
        std::wstring active = (m_committedPrefix < (LONG)m_text.size())
            ? m_text.substr(m_committedPrefix) : L"";
        if (!active.empty()) {
            LONG caretOffset = std::max<LONG>(0, m_selStart - m_committedPrefix);
            bool gameUnified = m_host ? m_host->IsGameUnifiedMode() : false;
            RECT barRc = m_preeditWnd->UpdateAndShow(active, caretOffset, caretRc, gameUnified);
            // ChsIME shifts its candidate window ~2px left of GetTextExt.left,
            // so offset left by +2 to align candidate window flush with our Preedit Bar border.
            barRc.left += 2;
            *prc = barRc;
            return S_OK;
        }
    }
    *prc = caretRc;
    return S_OK;
}

STDMETHODIMP ShadowTextStore::GetScreenExt(TsViewCookie, RECT* prc) {
    if (!prc) return E_INVALIDARG;
    RECT caretRc = m_host ? m_host->GetRealCaretRect() : RECT{ 200, 200, 202, 224 };
    POINT pt = { caretRc.left, caretRc.bottom };
    HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        *prc = mi.rcWork;
    } else {
        *prc = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    }
    return S_OK;
}

STDMETHODIMP ShadowTextStore::GetWnd(TsViewCookie, HWND* phwnd) {
    if (!phwnd) return E_INVALIDARG;
    *phwnd = m_host ? m_host->GetRealFocusHwnd() : GetFocus();
    return S_OK;
}

void ShadowTextStore::RefreshPreeditUI() {
    if (!m_preeditWnd || !m_host) return;
    if (!m_inComp) {
        m_preeditWnd->Hide(false);
        return;
    }
    std::wstring active = (m_committedPrefix < (LONG)m_text.size())
        ? m_text.substr(m_committedPrefix) : L"";
    if (active.empty()) {
        m_preeditWnd->Hide(false);
        return;
    }
    RECT caretRc = m_host->GetRealCaretRect();
    LONG caretOffset = std::max<LONG>(0, m_selStart - m_committedPrefix);
    m_preeditWnd->UpdateAndShow(active, caretOffset, caretRc, m_host->IsGameUnifiedMode());
}

STDMETHODIMP ShadowTextStore::OnStartComposition(ITfCompositionView*, BOOL* pfOk) {
    m_inComp = true;
    m_committedPrefix = 0;
    if (pfOk) *pfOk = TRUE;
    DebugLog("ShadowStore::OnStartComposition");
    return S_OK;
}

STDMETHODIMP ShadowTextStore::OnUpdateComposition(ITfCompositionView* pComposition, ITfRange* pRangeNew) {
    if (m_clearing) return S_OK;

    ITfRange* range = pRangeNew;
    bool releaseRange = false;
    if (!range && pComposition) {
        if (SUCCEEDED(pComposition->GetRange(&range)) && range) {
            releaseRange = true;
        }
    }

    if (range) {
        ITfRangeACP* rangeAcp = nullptr;
        if (SUCCEEDED(range->QueryInterface(IID_ITfRangeACP, (void**)&rangeAcp)) && rangeAcp) {
            LONG acpStart = 0, cch = 0;
            if (SUCCEEDED(rangeAcp->GetExtent(&acpStart, &cch))) {
                if (acpStart > m_committedPrefix && acpStart <= (LONG)m_text.size()) {
                    std::wstring partial = m_text.substr(m_committedPrefix, acpStart - m_committedPrefix);
                    m_committedPrefix = acpStart;
                    DebugLog("ShadowStore::PartialCommit '%s' newPrefix=%ld", WideToUtf8(partial).c_str(), m_committedPrefix);
                    if (m_host && !partial.empty()) {
                        m_host->QueueCommitDirect(partial);
                    }
                }
            }
            rangeAcp->Release();
        }
        if (releaseRange) range->Release();
    }

    RefreshPreeditUI();
    return S_OK;
}

STDMETHODIMP ShadowTextStore::OnEndComposition(ITfCompositionView*) {
    m_inComp = false;
    ForceHidePreedit();

    DebugLog("ShadowStore::OnEndComposition clearing=%d committedPrefix=%ld full='%s'",
        m_clearing ? 1 : 0, m_committedPrefix, WideToUtf8(m_text).c_str());

    if (!m_clearing && !m_text.empty()) {
        // Defer reading m_text until after any immediate follow-up cancel/erase edit session
        // (ChsIME on ESC/Backspace-to-empty calls EndComposition first, then immediately clears text!)
        if (m_host) m_host->QueueFlushCommit();
    }
    if (m_host) m_host->WakeTargetMessageLoop();
    return S_OK;
}
