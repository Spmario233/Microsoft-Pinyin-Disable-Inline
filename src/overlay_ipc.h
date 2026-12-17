#pragma once
#include <windows.h>
#include <stdint.h>

static const wchar_t* const kOverlayShmName = L"Local\\MspyNoInlineOverlayShmV1";
static const wchar_t* const kOverlayHostClassName = L"MspyNoInlineOutOfProcOverlayWnd";
static const UINT WM_OVERLAY_SYNC = WM_APP + 301;

struct OverlayShmData {
    volatile LONG seq; // seqlock: odd = write in progress, even = stable
    DWORD ownerPid;
    BOOL visible;
    BOOL gameUnifiedMode;
    INT32 x;
    INT32 y;
    RECT workArea;
    UINT32 dpi;
    INT32 fontSize;
    BOOL dark;
    INT32 caretPos;
    wchar_t preedit[256];
    INT32 candCount;
    INT32 selectedIdx;
    INT32 curPage;
    INT32 totalPages;
    wchar_t cands[10][64];
};
