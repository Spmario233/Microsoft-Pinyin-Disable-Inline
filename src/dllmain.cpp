#include <windows.h>
#include <msctf.h>
#include <olectl.h>
#include <string>
#include "guids.h"
#include "text_service.h"
#include "log.h"

HINSTANCE g_hInst = nullptr;
LONG g_dllRef = 0;

void DllAddRef() { InterlockedIncrement(&g_dllRef); }
void DllRelease() { InterlockedDecrement(&g_dllRef); }

class ClassFactory : public IClassFactory {
    LONG m_ref = 1;
public:
    ClassFactory() { DllAddRef(); }
    ~ClassFactory() { DllRelease(); }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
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
    STDMETHODIMP CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        *ppv = nullptr;
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        auto* svc = new TextService(g_hInst);
        HRESULT hr = svc->QueryInterface(riid, ppv);
        svc->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL fLock) override {
        if (fLock) DllAddRef();
        else DllRelease();
        return S_OK;
    }
};

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        g_hInst = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {
    if (!ppv) return E_INVALIDARG;
    *ppv = nullptr;
    if (!IsEqualCLSID(rclsid, CLSID_MspyNoInline)) return CLASS_E_CLASSNOTAVAILABLE;
    auto* factory = new ClassFactory();
    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllCanUnloadNow() {
    return (g_dllRef == 0) ? S_OK : S_FALSE;
}

static bool RegisterComServer() {
    wchar_t clsidStr[64] = {};
    if (StringFromGUID2(CLSID_MspyNoInline, clsidStr, 64) == 0) return false;

    wchar_t dllPath[MAX_PATH] = {};
    if (GetModuleFileNameW(g_hInst, dllPath, MAX_PATH) == 0) return false;

    std::wstring keyPath = std::wstring(L"CLSID\\") + clsidStr;
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CLASSES_ROOT, keyPath.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) != ERROR_SUCCESS)
        return false;
    RegSetValueExW(hk, nullptr, 0, REG_SZ, (const BYTE*)kTipDesc, (DWORD)((wcslen(kTipDesc) + 1) * sizeof(wchar_t)));

    HKEY hkInproc = nullptr;
    if (RegCreateKeyExW(hk, L"InprocServer32", 0, nullptr, 0, KEY_WRITE, nullptr, &hkInproc, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(hkInproc, nullptr, 0, REG_SZ, (const BYTE*)dllPath, (DWORD)((wcslen(dllPath) + 1) * sizeof(wchar_t)));
        const wchar_t* model = L"Apartment";
        RegSetValueExW(hkInproc, L"ThreadingModel", 0, REG_SZ, (const BYTE*)model, (DWORD)((wcslen(model) + 1) * sizeof(wchar_t)));
        RegCloseKey(hkInproc);
    }
    RegCloseKey(hk);
    return true;
}

static void UnregisterComServer() {
    wchar_t clsidStr[64] = {};
    if (StringFromGUID2(CLSID_MspyNoInline, clsidStr, 64) == 0) return;
    std::wstring keyPath = std::wstring(L"CLSID\\") + clsidStr;
    RegDeleteTreeW(HKEY_CLASSES_ROOT, keyPath.c_str());
}

static const GUID kCategories[] = {
    GUID_TFCAT_TIP_HANDWRITING,
    MY_GUID_TFCAT_TIPCAP_IMMERSIVESUPPORT,
    GUID_TFCAT_TIPCAP_UIELEMENTENABLED,
};

STDAPI DllRegisterServer() {
    if (!RegisterComServer()) return E_FAIL;

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Register TSF categories
    ITfCategoryMgr* catMgr = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_TF_CategoryMgr, nullptr, CLSCTX_INPROC_SERVER, IID_ITfCategoryMgr, (void**)&catMgr)) && catMgr) {
        for (const auto& cat : kCategories) {
            catMgr->RegisterCategory(CLSID_MspyNoInline, cat, CLSID_MspyNoInline);
        }
        catMgr->Release();
    }

    // Register TSF profile for Simplified Chinese (0x0804)
    ITfInputProcessorProfileMgr* profMgr = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_ITfInputProcessorProfileMgr, (void**)&profMgr)) && profMgr) {
        profMgr->RegisterProfile(
            CLSID_MspyNoInline,
            0x0804,
            GUID_MspyNoInlineProfile,
            kTipDesc,
            (ULONG)wcslen(kTipDesc),
            L"", 0, 0,
            nullptr, 0,
            TRUE, // bEnabledByDefault
            0);
        profMgr->Release();
    }

    ITfInputProcessorProfiles* profiles = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_ITfInputProcessorProfiles, (void**)&profiles)) && profiles) {
        profiles->EnableLanguageProfile(CLSID_MspyNoInline, 0x0804, GUID_MspyNoInlineProfile, TRUE);
        profiles->EnableLanguageProfileByDefault(CLSID_MspyNoInline, 0x0804, GUID_MspyNoInlineProfile, TRUE);
        profiles->Release();
    }

    if (SUCCEEDED(hrCo)) CoUninitialize();
    return S_OK;
}

STDAPI DllUnregisterServer() {
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    ITfInputProcessorProfileMgr* profMgr = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_ITfInputProcessorProfileMgr, (void**)&profMgr)) && profMgr) {
        profMgr->UnregisterProfile(CLSID_MspyNoInline, 0x0804, GUID_MspyNoInlineProfile, 0);
        profMgr->Release();
    }

    ITfInputProcessorProfiles* profiles = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_ITfInputProcessorProfiles, (void**)&profiles)) && profiles) {
        profiles->Unregister(CLSID_MspyNoInline);
        profiles->Release();
    }

    ITfCategoryMgr* catMgr = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_TF_CategoryMgr, nullptr, CLSCTX_INPROC_SERVER, IID_ITfCategoryMgr, (void**)&catMgr)) && catMgr) {
        for (const auto& cat : kCategories) {
            catMgr->UnregisterCategory(CLSID_MspyNoInline, cat, CLSID_MspyNoInline);
        }
        catMgr->Release();
    }

    if (SUCCEEDED(hrCo)) CoUninitialize();
    UnregisterComServer();

    wchar_t clsidStr[64] = {};
    if (StringFromGUID2(CLSID_MspyNoInline, clsidStr, 64) > 0) {
        std::wstring tipKey = std::wstring(L"Software\\Microsoft\\CTF\\TIP\\") + clsidStr;
        RegDeleteTreeW(HKEY_CURRENT_USER, tipKey.c_str());
    }
    return S_OK;
}
