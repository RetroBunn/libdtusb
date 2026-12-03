/* The DECtalk USB's language modules and speakers, and their SAPI voices. */
#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace dtusb_sapi {
extern const CLSID CLSID_DtusbSapi;

struct Module {
    int slot;              /* 1-6: libdtusb's dtusb_language, and the flash slot */
    const wchar_t *id;     /* as in the NVDA add-on */
    const wchar_t *name;
    const wchar_t *lcids;  /* the SAPI Language attribute */
    const wchar_t *file;   /* the firmware update package's name for it */
};
extern const Module MODULES[6];

struct Speaker {
    const wchar_t *id;
    const wchar_t *name;
    const char *code;      /* the voice command: "np" for [:np] */
    /* average pitch (Hz) and pitch range (%) in the US English module, and in
     * the other five, which share one table: found on the emulated unit as
     * the [:dv ap pr] values that sound exactly like the speaker */
    int usPitch, usRange, pitch, range;
    const wchar_t *gender, *age;
};
extern const Speaker SPEAKERS[9];

const Module *find_module(const std::wstring &id);
const Speaker *find_speaker(const std::wstring &id);

/* Where the speech modules are, unless a voice says otherwise:
 * %ProgramData%\libdtusb, which the drop-in DLLs read too. */
std::wstring default_firmware_folder();
bool module_present(const std::wstring &folder, const Module &m);

/* The voices in the registry (HKLM, in this process's view: the 32-bit
 * DLL registers the 32-bit voices, the 64-bit one the 64-bit voices). */
HRESULT register_engine(const std::wstring &dll);
void unregister_engine();
/* Register the nine voices of each of `modules` (all six if empty) whose
 * file is in `folder`; with `add` false, remove them instead. Returns how
 * many voices were added or removed. */
int set_voices(const std::vector<const Module *> &modules, const std::wstring &folder, bool add);
/* Whether any DECtalk USB voice is registered (in this view). */
bool any_voices();
}
