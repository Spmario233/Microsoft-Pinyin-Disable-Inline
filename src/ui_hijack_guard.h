#pragma once
#include <windows.h>
#include <msctf.h>

// Callback invoked on the current thread when an app/game explicitly requests
// to hide or take over the IME UI (TSF ITfUIElementSink::BeginUIElement setting *pbShow = FALSE,
// or IMM32 WM_IME_SETCONTEXT stripping ISC_SHOWUIALLCANDIDATEWINDOW).
using ExplicitUiHijackCallback = void(*)(void* ctx);

void SetThreadUiHijackCallback(ExplicitUiHijackCallback cb, void* ctx);
bool IsThreadAppHijackingUi();
void ResetThreadImmUiHijack();

// Installs once-per-process vtable guards on msctf's CThreadMgr ITfSource & ITfUIElementMgr
// that wrap app-registered ITfUIElementSink objects to detect explicit *pbShow = FALSE takeover.
void InstallTsfUiLessGuard(ITfThreadMgr* ptm);

// Allows MspyNoInline itself to advise/unadvise its own internal ITfUIElementSink,
// bypassing our app-sink wrapper hook.
HRESULT AdviseInternalUIElementSink(ITfThreadMgr* ptm, ITfUIElementSink* pSink, DWORD* pdwCookie);
HRESULT UnadviseInternalUIElementSink(ITfThreadMgr* ptm, DWORD dwCookie);

// Thread-local flag telling Hooked_BeginUIElement whether MspyNoInline itself is rendering
// the unified game candidate UI off-thread (so native CandidateWindow.Host should stay hidden).
void SetThreadSuppressNativeCandidateUI(bool suppress);

// Passively observes WM_IME_SETCONTEXT on hwnd & its Default IME window to detect whether
// an IMM32-only game explicitly strips ISC_SHOWUIALLCANDIDATEWINDOW.
void AttachImmHijackObserver(HWND hwnd);
void DetachImmHijackObserver(HWND hwnd);

// Subclasses a confirmed hijacking game HWND to prevent it from drawing its own IMM32 candidate bar.
bool AttachImmUiGuard(HWND hwnd);
void DetachImmUiGuard(HWND hwnd);
