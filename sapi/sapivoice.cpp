/* The DECtalk USB SAPI engine through Windows' own SAPI: a voice registered
 * for this user only (nothing machine-wide, no administrator rights),
 * speaking into a WAV file rather than the speakers. The registry entries
 * are removed again at the end.
 *
 *     sapivoice DTUSB_SAPI_DLL FIRMWARE_FOLDER
 *
 * Events are not checked here: speaking into a file, SAPI reports none, for
 * any voice (Microsoft's own included). The engine's events, and where they
 * fall in the sound, are checked by sapitest instead.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sapi.h>
#include <cstdio>
#include <string>

static int failures;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

static const wchar_t CLSID_KEY[] = L"Software\\Classes\\CLSID\\{185FA5DA-107F-42EF-9864-72750629E9C7}";
static const wchar_t TEST_KEY[] = L"Software\\libdtusb-sapivoice";
static const wchar_t TOKEN_ID[] = L"HKEY_CURRENT_USER\\Software\\libdtusb-sapivoice\\Voice";

static bool set(HKEY root, const std::wstring &key, const wchar_t *name, const std::wstring &value) {
    HKEY k;
    if (RegCreateKeyExW(root, key.c_str(), 0, 0, 0, KEY_WRITE, 0, &k, 0)) return false;
    LONG r = RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)value.c_str(), (DWORD)((value.size() + 1) * 2));
    RegCloseKey(k);
    return !r;
}

static void cleanup() {
    RegDeleteTreeW(HKEY_CURRENT_USER, CLSID_KEY);
    RegDeleteTreeW(HKEY_CURRENT_USER, TEST_KEY);
}

static ISpStream *open_wav(const std::wstring &path) {
    ISpStream *s = 0;
    if (FAILED(CoCreateInstance(CLSID_SpStream, 0, CLSCTX_ALL, IID_ISpStream, (void **)&s))) return 0;
    WAVEFORMATEX f = {WAVE_FORMAT_PCM, 1, 11025, 22050, 2, 16, 0};
    if (FAILED(s->BindToFile(path.c_str(), SPFM_CREATE_ALWAYS, &SPDFID_WaveFormatEx, &f, 0))) {
        s->Release();
        return 0;
    }
    return s;
}

/* Speak `text` into a new WAV file; its size in bytes, or 0. */
static ULONGLONG speak_to_file(ISpVoice *v, const std::wstring &path, const wchar_t *text, DWORD flags) {
    ISpStream *s = open_wav(path);
    if (!s) return 0;
    HRESULT hr = v->SetOutput(s, TRUE);
    if (SUCCEEDED(hr)) hr = v->Speak(text, flags, 0);
    if (FAILED(hr)) printf("     (0x%08lx)\n", (unsigned long)hr);
    v->SetOutput(0, TRUE);
    s->Close();
    s->Release();
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (FAILED(hr) || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return 0;
    return ((ULONGLONG)a.nFileSizeHigh << 32) | a.nFileSizeLow;
}

int wmain(int argc, wchar_t **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: sapivoice DTUSB_SAPI_DLL FIRMWARE_FOLDER\n");
        return 2;
    }
    wchar_t dll[MAX_PATH], tmp[MAX_PATH];
    GetFullPathNameW(argv[1], MAX_PATH, dll, 0);
    GetTempPathW(MAX_PATH, tmp);
    std::wstring wav = std::wstring(tmp) + L"dtusb_sapivoice.wav";
    /* the engine runs in this process: settings of this test's own (none,
     * so all defaults), never this user's, whose diagnostic log may be on */
    std::wstring scratch = std::wstring(tmp) + L"dtusb_sapivoice_none.toml";
    SetEnvironmentVariableW(L"DTUSB_SAPI_SETTINGS_USER", scratch.c_str());
    SetEnvironmentVariableW(L"DTUSB_SAPI_SETTINGS_MACHINE", scratch.c_str());
    CoInitializeEx(0, COINIT_MULTITHREADED);
    cleanup();

    bool reg = set(HKEY_CURRENT_USER, CLSID_KEY, 0, L"DECtalk USB SAPI test") &&
               set(HKEY_CURRENT_USER, std::wstring(CLSID_KEY) + L"\\InprocServer32", 0, dll) &&
               set(HKEY_CURRENT_USER, std::wstring(CLSID_KEY) + L"\\InprocServer32", L"ThreadingModel", L"Both");
    ISpObjectToken *token = 0;
    HRESULT hr = CoCreateInstance(CLSID_SpObjectToken, 0, CLSCTX_ALL, IID_ISpObjectToken, (void **)&token);
    if (SUCCEEDED(hr)) hr = token->SetId(0, TOKEN_ID, TRUE);
    if (SUCCEEDED(hr)) {
        token->SetStringValue(0, L"DECtalk USB Paul (emulated)");
        token->SetStringValue(L"CLSID", L"{185FA5DA-107F-42EF-9864-72750629E9C7}");
        token->SetStringValue(L"DTUSBModule", L"useng");
        token->SetStringValue(L"DTUSBSpeaker", L"paul");
        token->SetStringValue(L"DataPath", argv[2]);
        /* SAPI reads the voice's language before speaking */
        ISpDataKey *attributes = 0;
        if (SUCCEEDED(token->CreateKey(L"Attributes", &attributes))) {
            attributes->SetStringValue(L"Name", L"DECtalk USB Paul (emulated)");
            attributes->SetStringValue(L"Language", L"409");
            attributes->SetStringValue(L"Gender", L"Male");
            attributes->SetStringValue(L"Age", L"Adult");
            attributes->SetStringValue(L"Vendor", L"libdtusb");
            attributes->Release();
        }
    }
    check(reg && SUCCEEDED(hr), "the engine and a voice are registered for this user");

    ISpVoice *voice = 0;
    if (SUCCEEDED(hr)) hr = CoCreateInstance(CLSID_SpVoice, 0, CLSCTX_ALL, IID_ISpVoice, (void **)&voice);
    if (SUCCEEDED(hr)) hr = voice->SetVoice(token);
    check(SUCCEEDED(hr), "SAPI takes the voice");
    if (SUCCEEDED(hr)) {
        ULONGLONG size = speak_to_file(voice, wav, L"Hello <bookmark mark=\"1\"/> world <bookmark mark=\"2\"/> again.",
                                       SPF_IS_XML);
        check(size > 44 + 22050, "it speaks into a WAV file, with SAPI's XML");

        ULONGLONG f = speak_to_file(voice, wav, L"<rate absspeed=\"10\">One two three four five six.</rate>", SPF_IS_XML);
        ULONGLONG s = speak_to_file(voice, wav, L"<rate absspeed=\"-10\">One two three four five six.</rate>", SPF_IS_XML);
        check(f && s > f * 3, "SAPI's rate markup reaches the unit");

        /* stopped while speaking, then speaking again */
        ISpStream *st = open_wav(wav);
        voice->SetOutput(st, TRUE);
        voice->Speak(L"This is a long sentence that is going to be stopped before it can finish speaking.", SPF_ASYNC, 0);
        Sleep(20);
        DWORD t0 = GetTickCount();
        hr = voice->Speak(0, SPF_PURGEBEFORESPEAK, 0);
        voice->WaitUntilDone(5000);
        DWORD took = GetTickCount() - t0;
        voice->SetOutput(0, TRUE);
        if (st) {
            st->Close();
            st->Release();
        }
        check(SUCCEEDED(hr) && took < 1000, "a purge stops it at once");
        check(speak_to_file(voice, wav, L"Again.", 0) > 44, "and it speaks again after");
        voice->Release();
    }
    if (token) token->Release();
    CoUninitialize();
    cleanup();
    DeleteFileW(wav.c_str());
    printf(failures ? "%d failed\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
