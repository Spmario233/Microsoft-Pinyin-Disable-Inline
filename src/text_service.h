#pragma once
#include <windows.h>
#include <msctf.h>
#include <string>
#include "preedit_window.h"
#include "shadow_store.h"

class TextService
    : public ITfTextInputProcessorEx
    , public ITfThreadMgrEventSink
    , public ITfThreadFocusSink
    , public ITfActiveLanguageProfileNotifySink
    , public ITfCompartmentEventSink
    , public ITfUIElementSink
    , public ITfTextLayoutSink
    , public IPreeditHostCallbacks
    , public IShadowStoreHost {
public:
    explicit TextService(HINSTANCE hInst);
    ~TextService();

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override;
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    // ITfTextInputProcessor
    STDMETHODIMP Activate(ITfThreadMgr* ptim, TfClientId tid) override;
    STDMETHODIMP Deactivate() override;

    // ITfTextInputProcessorEx
    STDMETHODIMP ActivateEx(ITfThreadMgr* ptim, TfClientId tid, DWORD dwFlags) override;

    // ITfThreadMgrEventSink
    STDMETHODIMP OnInitDocumentMgr(ITfDocumentMgr* pdim) override;
    STDMETHODIMP OnUninitDocumentMgr(ITfDocumentMgr* pdim) override;
    STDMETHODIMP OnSetFocus(ITfDocumentMgr* pdimFocus, ITfDocumentMgr* pdimPrevFocus) override;
    STDMETHODIMP OnPushContext(ITfContext* pic) override;
    STDMETHODIMP OnPopContext(ITfContext* pic) override;

    // ITfThreadFocusSink
    STDMETHODIMP OnSetThreadFocus() override;
    STDMETHODIMP OnKillThreadFocus() override;

    // ITfActiveLanguageProfileNotifySink
    STDMETHODIMP OnActivated(REFCLSID clsid, REFGUID guidProfile, BOOL fActivated) override;

    // ITfCompartmentEventSink
    STDMETHODIMP OnChange(REFGUID rguid) override;

    // ITfUIElementSink
    STDMETHODIMP BeginUIElement(DWORD dwUIElementId, BOOL* pbShow) override;
    STDMETHODIMP UpdateUIElement(DWORD dwUIElementId) override;
    STDMETHODIMP EndUIElement(DWORD dwUIElementId) override;

    // ITfTextLayoutSink
    STDMETHODIMP OnLayoutChange(ITfContext* pContext, TfLayoutCode lcode, ITfContextView* pView) override;

    // Passive caret capture helpers (called by PassiveCaretEditSession)
    bool IsActiveForPassiveCaret() const { return m_active && !m_isGameMode; }
    void OnPassiveCaretCaptured(const RECT& rc, bool isWideFallback);
    void OnPassiveCaretSessionEnded() { m_passiveCaretPending = false; }

    // IPreeditHostCallbacks
    void OnHostCommitDirect(const std::wstring& text) override;
    void OnHostFlushCommit() override;
    void OnHostDeferredSync() override;

    // IShadowStoreHost
    RECT GetRealCaretRect() override;
    HWND GetRealFocusHwnd() override;
    bool IsGameUnifiedMode() const override;
    void WakeTargetMessageLoop() override;
    void QueueCommitDirect(const std::wstring& text) override;
    void QueueFlushCommit() override;

private:
    void CommitTextToRealApp(const std::wstring& text);
    bool IsExcludedProcess() const;
    bool IsMspyActiveAndChinese() const;
    bool IsDocEligibleForShadow(ITfDocumentMgr* doc) const;
    void SyncInterceptionState();
    void EngageShadow();
    void DisengageShadow(bool restoreFocus);
    void CancelShadowComposition();
    void ClearShadowBuffer();
    void CommitViaUnicodeInput(const std::wstring& text);
    void PostDeferredSync();
    void OnExplicitUiHijackDetected();
    static void StaticOnExplicitUiHijack(void* ctx);

    void AdviseCompartment(REFGUID rguid, ITfCompartment** ppComp, DWORD* pCookie);
    void UnadviseCompartment(ITfCompartment** ppComp, DWORD* pCookie);
    void UpdateRealLayoutSink();
    void UnadviseRealLayoutSink();
    void RequestPassiveCaretCapture();

    LONG m_ref = 1;
    HINSTANCE m_hInst = nullptr;
    bool m_active = false;
    bool m_excluded = false;

    ITfThreadMgr* m_tm = nullptr;
    ITfUIElementMgr* m_uiElementMgr = nullptr;
    ITfInputProcessorProfileMgr* m_profileMgr = nullptr;
    TfClientId m_tid = TF_CLIENTID_NULL;

    DWORD m_tmEventCookie = TF_INVALID_COOKIE;
    DWORD m_threadFocusCookie = TF_INVALID_COOKIE;
    DWORD m_langProfileCookie = TF_INVALID_COOKIE;
    DWORD m_uiElementCookie = TF_INVALID_COOKIE;
    DWORD m_activeCandElementId = (DWORD)-1;

    ITfCompartment* m_compOpenClose = nullptr;
    DWORD m_compOpenCloseCookie = TF_INVALID_COOKIE;
    ITfCompartment* m_compConversion = nullptr;
    DWORD m_compConversionCookie = TF_INVALID_COOKIE;

    PreeditWindow* m_preeditWnd = nullptr;
    ShadowTextStore* m_store = nullptr;
    ITfDocumentMgr* m_shadowDoc = nullptr;
    ITfContext* m_shadowCtx = nullptr;

    ITfDocumentMgr* m_realDoc = nullptr;
    HWND m_realHwnd = nullptr;
    HWND m_immGuardedHwnd = nullptr;
    HWND m_immObservedHwnd = nullptr;
    ITfDocumentMgr* m_prevAssocDoc = nullptr;
    bool m_associated = false;
    bool m_realCtxIsTransitory = false;
    bool m_isGameMode = false;
    bool m_hasRemoteOverlay = false;
    ULONGLONG m_lastOverlayCheckMs = 0;
    DWORD m_activateFlags = 0;

    bool m_intercepting = false;
    bool m_switchingFocus = false;
    ULONGLONG m_flushQueuedMs = 0;
    ULONGLONG m_syncQueuedMs = 0;
    RECT m_lastValidCaret = { 200, 200, 202, 224 };
    bool m_hasValidCaret = false;
    ULONGLONG m_lastCaretQueryMs = 0;

    ITfContext* m_layoutSinkCtx = nullptr;
    DWORD m_layoutSinkCookie = TF_INVALID_COOKIE;
    bool m_passiveCaretPending = false;
    RECT m_lastNarrowCaret = { 0, 0, 0, 0 };
    HWND m_lastNarrowHwnd = nullptr;
    bool m_hasNarrowCaret = false;
};
