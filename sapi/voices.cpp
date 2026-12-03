/* The DECtalk USB's language modules and speakers, and their SAPI voices. */
#include "voices.h"
#include <olectl.h>
#include <shlobj.h>

namespace dtusb_sapi {
/* The engine's COM class: {185FA5DA-107F-42EF-9864-72750629E9C7} */
const CLSID CLSID_DtusbSapi = {0x185fa5da, 0x107f, 0x42ef, {0x98, 0x64, 0x72, 0x75, 0x06, 0x29, 0xe9, 0xc7}};

const Module MODULES[6] = {
    {1, L"useng", L"US English", L"409", L"DTUUSENG.BIN"},
    {2, L"ukeng", L"UK English", L"809", L"DTUUKENG.BIN"},
    {3, L"cspan", L"Castilian Spanish", L"C0A;40A", L"DTUCSPAN.BIN"},
    {4, L"lspan", L"Latin American Spanish", L"580A;80A", L"DTULSPAN.BIN"},
    {5, L"frnch", L"French", L"40C", L"DTUFRNCH.BIN"},
    {6, L"germn", L"German", L"407", L"DTUGERMN.BIN"},
};

/* In DECtalk's traditional order. Val ([:nv]) and Chris ([:nc]) are left
 * out, as in the NVDA add-on: Val is the slot for a custom voice, and Chris
 * seems unfinished. */
const Speaker SPEAKERS[9] = {
    {L"paul", L"Paul", "np", 122, 100, 122, 100, L"Male", L"Adult"},
    {L"betty", L"Betty", "nb", 208, 120, 208, 110, L"Female", L"Adult"},
    {L"harry", L"Harry", "nh", 89, 80, 95, 90, L"Male", L"Adult"},
    {L"frank", L"Frank", "nf", 155, 90, 155, 100, L"Male", L"Senior"},
    {L"dennis", L"Dennis", "nd", 110, 135, 110, 125, L"Male", L"Adult"},
    {L"kit", L"Kit", "nk", 296, 180, 285, 120, L"Neutral", L"Child"},
    {L"ursula", L"Ursula", "nu", 240, 100, 240, 100, L"Female", L"Adult"},
    {L"rita", L"Rita", "nr", 106, 80, 106, 80, L"Female", L"Adult"},
    {L"wendy", L"Wendy", "nw", 200, 175, 200, 175, L"Female", L"Adult"},
};

const Module *find_module(const std::wstring &id) {
    for (const Module &m : MODULES)
        if (!_wcsicmp(m.id, id.c_str())) return &m;
    return 0;
}

const Speaker *find_speaker(const std::wstring &id) {
    for (const Speaker &s : SPEAKERS)
        if (!_wcsicmp(s.id, id.c_str())) return &s;
    return 0;
}

std::wstring default_firmware_folder() {
    PWSTR p = 0;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DONT_VERIFY, 0, &p)) && p) {
        dir = p;
        CoTaskMemFree(p);
    } else {
        wchar_t buf[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(L"ProgramData", buf, MAX_PATH);
        if (n && n < MAX_PATH) dir = buf;
    }
    return dir.empty() ? dir : dir + L"\\libdtusb";
}

bool module_present(const std::wstring &folder, const Module &m) {
    DWORD a = GetFileAttributesW((folder + L"\\" + m.file).c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/* ---- the registry ------------------------------------------------------- */

static const wchar_t TOKENS[] = L"SOFTWARE\\Microsoft\\Speech\\Voices\\Tokens";
/* "libdtusb_": never the same key as another product's voices */
static const wchar_t TOKEN_PREFIX[] = L"libdtusb_";

static std::wstring clsid_string() {
    wchar_t s[64];
    StringFromGUID2(CLSID_DtusbSapi, s, 64);
    return s;
}

static bool set_string(HKEY k, const wchar_t *name, const std::wstring &value) {
    return !RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)value.c_str(), (DWORD)((value.size() + 1) * sizeof(wchar_t)));
}

HRESULT register_engine(const std::wstring &dll) {
    std::wstring key = L"Software\\Classes\\CLSID\\" + clsid_string();
    HKEY h, k;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, key.c_str(), 0, 0, 0, KEY_WRITE, 0, &h, 0)) return SELFREG_E_CLASS;
    set_string(h, 0, L"DECtalk USB (libdtusb) SAPI 5 engine");
    RegCloseKey(h);
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, (key + L"\\InprocServer32").c_str(), 0, 0, 0, KEY_WRITE, 0, &k, 0))
        return SELFREG_E_CLASS;
    bool ok = set_string(k, 0, dll) && set_string(k, L"ThreadingModel", L"Both");
    RegCloseKey(k);
    return ok ? S_OK : SELFREG_E_CLASS;
}

void unregister_engine() {
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, (L"Software\\Classes\\CLSID\\" + clsid_string()).c_str());
}

static std::wstring token_name(const Module &m, const Speaker &s) {
    return std::wstring(TOKEN_PREFIX) + m.id + L"_" + s.id;
}

/* "DECtalk USB Paul (emulated)", or "DECtalk USB Paul (German, emulated)"
 * outside US English: as the NVDA add-on is listed, and never the name of
 * another DECtalk's SAPI voice */
static std::wstring voice_name(const Module &m, const Speaker &s) {
    std::wstring name = std::wstring(L"DECtalk USB ") + s.name + L" (";
    if (m.slot != 1) name += std::wstring(m.name) + L", ";
    return name + L"emulated)";
}

static bool add_voice(const Module &m, const Speaker &s, const std::wstring &folder) {
    std::wstring key = std::wstring(TOKENS) + L"\\" + token_name(m, s);
    std::wstring name = voice_name(m, s);
    std::wstring lcid = m.lcids;
    size_t semi = lcid.find(L';');
    std::wstring first = semi == std::wstring::npos ? lcid : lcid.substr(0, semi);
    HKEY t, a;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, key.c_str(), 0, 0, 0, KEY_WRITE, 0, &t, 0)) return false;
    bool ok = set_string(t, 0, name) && set_string(t, first.c_str(), name) && set_string(t, L"CLSID", clsid_string()) &&
              set_string(t, L"DataPath", folder) && set_string(t, L"DTUSBModule", m.id) &&
              set_string(t, L"DTUSBSpeaker", s.id);
    RegCloseKey(t);
    if (!ok || RegCreateKeyExW(HKEY_LOCAL_MACHINE, (key + L"\\Attributes").c_str(), 0, 0, 0, KEY_WRITE, 0, &a, 0))
        return false;
    ok = set_string(a, L"Name", name) && set_string(a, L"Gender", s.gender) && set_string(a, L"Age", s.age) &&
         set_string(a, L"Language", lcid) && set_string(a, L"Vendor", L"libdtusb");
    RegCloseKey(a);
    return ok;
}

int set_voices(const std::vector<const Module *> &modules, const std::wstring &folder, bool add) {
    std::vector<const Module *> which = modules;
    if (which.empty())
        for (const Module &m : MODULES) which.push_back(&m);
    int n = 0;
    for (const Module *m : which) {
        if (add && !module_present(folder, *m)) continue;
        for (const Speaker &s : SPEAKERS) {
            if (add) {
                if (add_voice(*m, s, folder)) n++;
            } else {
                std::wstring key = std::wstring(TOKENS) + L"\\" + token_name(*m, s);
                if (!RegDeleteTreeW(HKEY_LOCAL_MACHINE, key.c_str())) n++;
            }
        }
    }
    return n;
}

bool any_voices() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, TOKENS, 0, KEY_READ, &k)) return false;
    bool found = false;
    wchar_t name[256];
    for (DWORD i = 0; !found; i++) {
        DWORD n = 256;
        if (RegEnumKeyExW(k, i, name, &n, 0, 0, 0, 0)) break;
        found = !_wcsnicmp(name, TOKEN_PREFIX, wcslen(TOKEN_PREFIX));
    }
    RegCloseKey(k);
    return found;
}
}
