/* The DECtalk USB SAPI 5 voices: the DLL's COM entry points.
 *
 * Adapted from Panthera Speech's SAPI driver (sapi/panthera_sapi.cpp),
 * Copyright (c) 2026 Tamas Geczy, MIT License: see sapi/README.md.
 *
 * Registering:
 *   regsvr32 dtusb_sapi.dll
 *       the engine, and the nine voices of every module in the firmware
 *       folder (%ProgramData%\libdtusb)
 *   regsvr32 /i:"useng,germn" /n dtusb_sapi.dll
 *       the engine, and the voices of the modules named
 *   regsvr32 /u /i:"germn" /n dtusb_sapi.dll
 *       remove the voices of the modules named, and the engine with the last
 *   regsvr32 /u dtusb_sapi.dll
 *       remove every voice and the engine
 * Each goes into the registry view of the DLL's own bitness, so the 32-bit
 * and the 64-bit DLL are each registered with their own regsvr32.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <olectl.h>
#include <new>
#include <string>
#include <vector>
#include "engine.h"
#include "unit.h"
#include "voices.h"

using namespace dtusb_sapi;

static HMODULE g_module;

class Factory : public IClassFactory {
    LONG refs;

public:
    Factory() : refs(1) { InterlockedIncrement(&g_objects); }
    ~Factory() { InterlockedDecrement(&g_objects); }
    STDMETHODIMP QueryInterface(REFIID i, void **p) {
        if (!p) return E_POINTER;
        *p = 0;
        if (i != IID_IUnknown && i != IID_IClassFactory) return E_NOINTERFACE;
        *p = this;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() {
        ULONG n = InterlockedDecrement(&refs);
        if (!n) delete this;
        return n;
    }
    STDMETHODIMP CreateInstance(IUnknown *outer, REFIID i, void **p) {
        if (outer) return CLASS_E_NOAGGREGATION;
        return create_engine(i, p);
    }
    STDMETHODIMP LockServer(BOOL lock) {
        InterlockedExchangeAdd(&g_objects, lock ? 1 : -1);
        return S_OK;
    }
};

/* With no engine left, the units go too (they hold the emulated memory),
 * and the next voice chosen starts its unit again. */
STDAPI DllCanUnloadNow() {
    if (g_objects) return S_FALSE;
    units_close();
    return S_OK;
}

STDAPI DllGetClassObject(REFCLSID c, REFIID i, void **p) {
    if (c != CLSID_DtusbSapi) return CLASS_E_CLASSNOTAVAILABLE;
    Factory *f = new (std::nothrow) Factory;
    if (!f) return E_OUTOFMEMORY;
    HRESULT h = f->QueryInterface(i, p);
    f->Release();
    return h;
}

static std::wstring module_path() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(g_module, path, MAX_PATH);
    return n && n < MAX_PATH ? std::wstring(path, n) : std::wstring();
}

STDAPI DllRegisterServer() {
    std::wstring dll = module_path();
    if (dll.empty()) return SELFREG_E_CLASS;
    HRESULT hr = register_engine(dll);
    if (SUCCEEDED(hr)) set_voices(std::vector<const Module *>(), default_firmware_folder(), true);
    return hr;
}

STDAPI DllUnregisterServer() {
    set_voices(std::vector<const Module *>(), default_firmware_folder(), false);
    unregister_engine();
    return S_OK;
}

/* "useng,germn" (commas or spaces) or "all"; an unknown name fails it all,
 * so a typo is not a silent nothing. */
static bool parse_modules(PCWSTR line, std::vector<const Module *> &out) {
    std::wstring s = line ? line : L"";
    for (size_t i = 0; i <= s.size();) {
        size_t j = s.find_first_of(L", ", i);
        if (j == std::wstring::npos) j = s.size();
        std::wstring id = s.substr(i, j - i);
        i = j + 1;
        if (id.empty() || !_wcsicmp(id.c_str(), L"all")) continue;
        const Module *m = find_module(id);
        if (!m) return false;
        out.push_back(m);
    }
    return true;
}

STDAPI DllInstall(BOOL install, PCWSTR line) {
    std::vector<const Module *> modules;
    if (!parse_modules(line, modules)) return E_INVALIDARG;
    std::wstring folder = default_firmware_folder();
    if (install) {
        std::wstring dll = module_path();
        if (dll.empty()) return SELFREG_E_CLASS;
        HRESULT hr = register_engine(dll);
        if (FAILED(hr)) return hr;
        set_voices(modules, folder, true);
        return S_OK;
    }
    set_voices(modules, folder, false);
    if (!any_voices()) unregister_engine();
    return S_OK;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID) {
    if (why == DLL_PROCESS_ATTACH) {
        g_module = h;
        DisableThreadLibraryCalls(h);
        units_init();
    }
    return TRUE;
}
