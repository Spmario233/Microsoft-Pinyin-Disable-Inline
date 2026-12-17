#pragma once
#include <windows.h>
#include <msctf.h>

// Installs once-per-process vtable guards on msctf's CThreadMgr ITfSource & ITfUIElementMgr
// so games cannot enter TSF UI-less mode to hijack Microsoft Pinyin's UI.
void InstallTsfUiLessGuard(ITfThreadMgr* ptm);

// Allows MspyNoInline itself to advise/unadvise its own internal ITfUIElementSink,
// bypassing our game-sink swallow hook.
HRESULT AdviseInternalUIElementSink(ITfThreadMgr* ptm, ITfUIElementSink* pSink, DWORD* pdwCookie);
HRESULT UnadviseInternalUIElementSink(ITfThreadMgr* ptm, DWORD dwCookie);

// Thread-local flag telling Hooked_BeginUIElement whether MspyNoInline itself is rendering
// the unified game candidate UI off-thread (so native CandidateWindow.Host should stay hidden).
void SetThreadSuppressNativeCandidateUI(bool suppress);

// Subclasses a game HWND (CUAS/transitory with no native caret) to prevent it from stripping
// ISC_SHOWUIALLCANDIDATEWINDOW in WM_IME_SETCONTEXT or drawing its own candidate bar on WM_IME_NOTIFY.
bool AttachImmUiGuard(HWND hwnd);
void DetachImmUiGuard(HWND hwnd);
