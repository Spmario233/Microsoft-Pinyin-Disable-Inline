#pragma once
#include <windows.h>
#include <msctf.h>
#include <tsattrs.h>
#include <string>

class PreeditWindow;

class IShadowStoreHost {
public:
    virtual ~IShadowStoreHost() = default;
    virtual RECT GetRealCaretRect() = 0;
    virtual HWND GetRealFocusHwnd() = 0;
    virtual bool IsGameUnifiedMode() const = 0;
    virtual void WakeTargetMessageLoop() = 0;
    virtual void QueueCommitDirect(const std::wstring& text) = 0;
    virtual void QueueFlushCommit() = 0;
};

class ShadowTextStore : public ITextStoreACP, public ITfContextOwnerCompositionSink {
public:
    ShadowTextStore(IShadowStoreHost* host, PreeditWindow* preeditWnd);
    ~ShadowTextStore();

    void DetachHost();
    void SetClearing(bool clearing) { m_clearing = clearing; }
    bool IsInComposition() const { return m_inComp; }
    std::wstring PeekUncommittedText() const;
    bool HasText() const { return !m_text.empty(); }
    void MarkAllCommitted();
    void ForceHidePreedit();
    void ResetStateLocal();

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override;
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    // ITextStoreACP
    STDMETHODIMP AdviseSink(REFIID riid, IUnknown* punk, DWORD dwMask) override;
    STDMETHODIMP UnadviseSink(IUnknown* punk) override;
    STDMETHODIMP RequestLock(DWORD dwLockFlags, HRESULT* phrSession) override;
    STDMETHODIMP GetStatus(TS_STATUS* pdcs) override;
    STDMETHODIMP QueryInsert(LONG acpTestStart, LONG acpTestEnd, ULONG cch, LONG* pacpResultStart, LONG* pacpResultEnd) override;
    STDMETHODIMP GetSelection(ULONG ulIndex, ULONG ulCount, TS_SELECTION_ACP* pSelection, ULONG* pcFetched) override;
    STDMETHODIMP SetSelection(ULONG ulCount, const TS_SELECTION_ACP* pSelection) override;
    STDMETHODIMP GetText(LONG acpStart, LONG acpEnd, WCHAR* pchPlain, ULONG cchPlainReq, ULONG* pcchPlainRet,
                         TS_RUNINFO* prgRunInfo, ULONG cRunInfoReq, ULONG* pcRunInfoRet, LONG* pacpNext) override;
    STDMETHODIMP SetText(DWORD dwFlags, LONG acpStart, LONG acpEnd, const WCHAR* pchText, ULONG cch, TS_TEXTCHANGE* pChange) override;
    STDMETHODIMP GetFormattedText(LONG acpStart, LONG acpEnd, IDataObject** ppDataObject) override;
    STDMETHODIMP GetEmbedded(LONG acpPos, REFGUID rguidService, REFIID riid, IUnknown** ppunk) override;
    STDMETHODIMP QueryInsertEmbedded(const GUID* pguidService, const FORMATETC* pFormatEtc, BOOL* pfInsertable) override;
    STDMETHODIMP InsertEmbedded(DWORD dwFlags, LONG acpStart, LONG acpEnd, IDataObject* pDataObject, TS_TEXTCHANGE* pChange) override;
    STDMETHODIMP InsertTextAtSelection(DWORD dwFlags, const WCHAR* pchText, ULONG cch, LONG* pacpStart, LONG* pacpEnd, TS_TEXTCHANGE* pChange) override;
    STDMETHODIMP InsertEmbeddedAtSelection(DWORD dwFlags, IDataObject* pDataObject, LONG* pacpStart, LONG* pacpEnd, TS_TEXTCHANGE* pChange) override;
    STDMETHODIMP RequestSupportedAttrs(DWORD dwFlags, ULONG cFilterAttrs, const TS_ATTRID* paFilterAttrs) override;
    STDMETHODIMP RequestAttrsAtPosition(LONG acpPos, ULONG cFilterAttrs, const TS_ATTRID* paFilterAttrs, DWORD dwFlags) override;
    STDMETHODIMP RequestAttrsTransitioningAtPosition(LONG acpPos, ULONG cFilterAttrs, const TS_ATTRID* paFilterAttrs, DWORD dwFlags) override;
    STDMETHODIMP FindNextAttrTransition(LONG acpStart, LONG acpHalt, ULONG cFilterAttrs, const TS_ATTRID* paFilterAttrs,
                                        DWORD dwFlags, LONG* pacpNext, BOOL* pfFound, LONG* plFoundOffset) override;
    STDMETHODIMP RetrieveRequestedAttrs(ULONG ulCount, TS_ATTRVAL* paAttrVals, ULONG* pcFetched) override;
    STDMETHODIMP GetEndACP(LONG* pacp) override;
    STDMETHODIMP GetActiveView(TsViewCookie* pvcView) override;
    STDMETHODIMP GetACPFromPoint(TsViewCookie vcView, const POINT* ptScreen, DWORD dwFlags, LONG* pacp) override;
    STDMETHODIMP GetTextExt(TsViewCookie vcView, LONG acpStart, LONG acpEnd, RECT* prc, BOOL* pfClipped) override;
    STDMETHODIMP GetScreenExt(TsViewCookie vcView, RECT* prc) override;
    STDMETHODIMP GetWnd(TsViewCookie vcView, HWND* phwnd) override;

    // ITfContextOwnerCompositionSink
    STDMETHODIMP OnStartComposition(ITfCompositionView* pComposition, BOOL* pfOk) override;
    STDMETHODIMP OnUpdateComposition(ITfCompositionView* pComposition, ITfRange* pRangeNew) override;
    STDMETHODIMP OnEndComposition(ITfCompositionView* pComposition) override;

private:
    void RefreshPreeditUI();

    LONG m_ref = 1;
    IShadowStoreHost* m_host = nullptr;
    PreeditWindow* m_preeditWnd = nullptr;

    ITextStoreACPSink* m_sink = nullptr;
    DWORD m_sinkMask = 0;

    bool m_locked = false;
    DWORD m_lockType = 0;
    DWORD m_pendingLockFlags = 0;

    std::wstring m_text;
    LONG m_selStart = 0;
    LONG m_selEnd = 0;
    LONG m_committedPrefix = 0;
    bool m_inComp = false;
    bool m_clearing = false;
};
