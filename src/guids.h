#pragma once
#include <windows.h>
#include <msctf.h>

// {7E9A2F41-5C8B-4D13-9A72-3F81E6B4C029}
static const CLSID CLSID_MspyNoInline =
    { 0x7e9a2f41, 0x5c8b, 0x4d13, { 0x9a, 0x72, 0x3f, 0x81, 0xe6, 0xb4, 0xc0, 0x29 } };

// {A34C8D19-2E7B-4F65-8B14-6D92C5A1E730}
static const GUID GUID_MspyNoInlineProfile =
    { 0xa34c8d19, 0x2e7b, 0x4f65, { 0x8b, 0x14, 0x6d, 0x92, 0xc5, 0xa1, 0xe7, 0x30 } };

// Microsoft Pinyin (ChsIME) CLSID & Profile GUID
static const CLSID CLSID_ChsPinyin =
    { 0x81d4e9c9, 0x1d3b, 0x41bc, { 0x9e, 0x6c, 0x4b, 0x40, 0xbf, 0x79, 0xe3, 0x5e } };

static const GUID GUID_ProfileMspy =
    { 0xfa550b04, 0x5ad7, 0x411f, { 0xa5, 0xac, 0xca, 0x03, 0x8e, 0xc5, 0x15, 0xd7 } };

// Extra TSF Category GUIDs (ensure defined across SDK versions)
#ifndef GUID_TFCAT_TIPCAP_IMMERSIVESUPPORT_DEFINED
static const GUID MY_GUID_TFCAT_TIPCAP_IMMERSIVESUPPORT =
    { 0x046b8c80, 0x1647, 0x40f7, { 0x9b, 0x21, 0xb9, 0x3b, 0x81, 0xaa, 0xbc, 0x1b } };
#endif

static const wchar_t* const kRegSettingsPath = L"Software\\MspyNoInline";
static const wchar_t* const kTipDesc = L"Microsoft Pinyin No-Inline Proxy";
