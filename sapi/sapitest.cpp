/* Tests of the DECtalk USB SAPI engine, without SAPI: the engine is driven
 * through a fake voice token and a fake engine site, as SAPI would drive it,
 * and the sound goes to memory, not the speakers.
 *
 *     sapitest FIRMWARE_FOLDER
 *
 * The fake token and site are adapted from Panthera Speech's SAPI tests
 * (sapi/resident_test.cpp), Copyright (c) 2026 Tamas Geczy, MIT License:
 * see sapi/README.md.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sapi.h>
#include <sapiddk.h>
#include <sperror.h>
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <vector>
#include "engine.h"
#include "unit.h"
#include "voices.h"

using namespace dtusb_sapi;

static int failures;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

class FakeToken : public ISpObjectToken {
    LONG refs;
    std::wstring module, speaker, folder;

public:
    FakeToken(const wchar_t *m, const wchar_t *s, const std::wstring &f) : refs(1), module(m), speaker(s), folder(f) {}
    STDMETHODIMP QueryInterface(REFIID i, void **p) {
        if (i == IID_IUnknown || i == IID_ISpObjectToken || i == IID_ISpDataKey) {
            *p = this;
            AddRef();
            return S_OK;
        }
        *p = 0;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() { return ++refs; }
    STDMETHODIMP_(ULONG) Release() { return --refs; }
    STDMETHODIMP GetStringValue(LPCWSTR name, LPWSTR *value) {
        const std::wstring *v = !name                          ? &speaker
                                : !wcscmp(name, L"DTUSBModule") ? &module
                                : !wcscmp(name, L"DTUSBSpeaker") ? &speaker
                                : !wcscmp(name, L"DataPath")     ? &folder
                                                                 : 0;
        if (!v) return SPERR_NOT_FOUND;
        *value = (LPWSTR)CoTaskMemAlloc((v->size() + 1) * sizeof(wchar_t));
        if (!*value) return E_OUTOFMEMORY;
        wcscpy_s(*value, v->size() + 1, v->c_str());
        return S_OK;
    }
    STDMETHODIMP SetData(LPCWSTR, ULONG, const BYTE *) { return E_NOTIMPL; }
    STDMETHODIMP GetData(LPCWSTR, ULONG *, BYTE *) { return E_NOTIMPL; }
    STDMETHODIMP SetStringValue(LPCWSTR, LPCWSTR) { return E_NOTIMPL; }
    STDMETHODIMP SetDWORD(LPCWSTR, DWORD) { return E_NOTIMPL; }
    STDMETHODIMP GetDWORD(LPCWSTR, DWORD *) { return E_NOTIMPL; }
    STDMETHODIMP OpenKey(LPCWSTR, ISpDataKey **) { return E_NOTIMPL; }
    STDMETHODIMP CreateKey(LPCWSTR, ISpDataKey **) { return E_NOTIMPL; }
    STDMETHODIMP DeleteKey(LPCWSTR) { return E_NOTIMPL; }
    STDMETHODIMP DeleteValue(LPCWSTR) { return E_NOTIMPL; }
    STDMETHODIMP EnumKeys(ULONG, LPWSTR *) { return E_NOTIMPL; }
    STDMETHODIMP EnumValues(ULONG, LPWSTR *) { return E_NOTIMPL; }
    STDMETHODIMP SetId(LPCWSTR, LPCWSTR, BOOL) { return E_NOTIMPL; }
    STDMETHODIMP GetId(LPWSTR *) { return E_NOTIMPL; }
    STDMETHODIMP GetCategory(ISpObjectTokenCategory **) { return E_NOTIMPL; }
    STDMETHODIMP CreateInstance(IUnknown *, DWORD, REFIID, void **) { return E_NOTIMPL; }
    STDMETHODIMP GetStorageFileName(REFCLSID, LPCWSTR, LPCWSTR, ULONG, LPWSTR *) { return E_NOTIMPL; }
    STDMETHODIMP RemoveStorageFileName(REFCLSID, LPCWSTR, BOOL) { return E_NOTIMPL; }
    STDMETHODIMP Remove(const CLSID *) { return E_NOTIMPL; }
    STDMETHODIMP IsUISupported(LPCWSTR, void *, ULONG, IUnknown *, BOOL *) { return E_NOTIMPL; }
    STDMETHODIMP DisplayUI(HWND, LPCWSTR, LPCWSTR, void *, ULONG, IUnknown *) { return E_NOTIMPL; }
    STDMETHODIMP MatchesAttributes(LPCWSTR, BOOL *) { return E_NOTIMPL; }
};

class FakeSite : public ISpTTSEngineSite {
    LONG refs;

public:
    std::vector<BYTE> audio;
    struct Event {
        SPEVENTENUM id;
        std::wstring name;
        ULONGLONG offset;
        WPARAM w;
        LPARAM l;
    };
    std::vector<Event> events;
    ULONGLONG interest = (1ULL << SPEI_TTS_BOOKMARK);
    size_t abortAfter = 0;
    USHORT volume = 100;
    long rate = 0;
    /* ISpVoice::Skip: once skipAfter bytes are written, ask to skip skipAsk
     * sentences; skipped is what the engine said it skipped. */
    size_t skipAfter = 0;
    long skipAsk = 0, skipped = -999;
    bool skipAsked = false;
    FakeSite() : refs(1) {}
    STDMETHODIMP QueryInterface(REFIID, void **p) {
        *p = this;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() { return ++refs; }
    STDMETHODIMP_(ULONG) Release() { return --refs; }
    STDMETHODIMP AddEvents(const SPEVENT *e, ULONG n) {
        for (ULONG i = 0; i < n; i++)
            events.push_back({(SPEVENTENUM)e[i].eEventId,
                              e[i].elParamType == SPET_LPARAM_IS_STRING && e[i].lParam ? (const wchar_t *)e[i].lParam
                                                                                       : L"",
                              e[i].ullAudioStreamOffset, e[i].wParam, e[i].lParam});
        return S_OK;
    }
    STDMETHODIMP GetEventInterest(ULONGLONG *i) {
        *i = interest;
        return S_OK;
    }
    STDMETHODIMP_(DWORD) GetActions() {
        if (abortAfter && audio.size() >= abortAfter) return SPVES_ABORT;
        return (skipAfter && !skipAsked && audio.size() >= skipAfter) ? SPVES_SKIP : 0;
    }
    /* when each write came, and how much sound was written before it */
    struct Arrival {
        LONGLONG when;
        size_t before, bytes;
    };
    std::vector<Arrival> arrivals;
    /* As a sound device: it plays in real time from the first write, holds
     * at most deviceMs of sound, and makes Write wait while it is full, as
     * SAPI's audio output and a screen reader's own player do. It counts
     * the times it ran dry once speech had been heard. */
    unsigned deviceMs = 0;
    int dry = 0;
    double dryMs = 0;
    double deviceEnd = 0; /* when what it holds runs out, in s from the first write */
    bool heard = false;
    LONGLONG firstWhen = 0;
    double now_s() {
        LARGE_INTEGER t, f;
        QueryPerformanceCounter(&t);
        QueryPerformanceFrequency(&f);
        if (!firstWhen) firstWhen = t.QuadPart;
        return (double)(t.QuadPart - firstWhen) / f.QuadPart;
    }
    STDMETHODIMP Write(const void *p, ULONG n, ULONG *w) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (deviceMs) {
            double t = now_s();
            if (!arrivals.empty() && t > deviceEnd && heard) {
                dry++;
                dryMs += (t - deviceEnd) * 1000;
            }
            if (t > deviceEnd) deviceEnd = t;
            /* full: wait until there is room */
            while (deviceEnd - now_s() > deviceMs / 1000.0) Sleep(1);
            deviceEnd += n / (DTUSB_SAMPLE_RATE * 2.0);
            QueryPerformanceCounter(&now);
        }
        arrivals.push_back({now.QuadPart, audio.size(), n});
        audio.insert(audio.end(), (const BYTE *)p, (const BYTE *)p + n);
        const short *a = (const short *)p;
        for (ULONG i = 0; i < n / 2 && !heard; i++) heard = a[i] > 32 || a[i] < -32;
        if (w) *w = n;
        return S_OK;
    }
    STDMETHODIMP GetRate(long *r) {
        *r = rate;
        return S_OK;
    }
    STDMETHODIMP GetVolume(USHORT *v) {
        *v = volume;
        return S_OK;
    }
    STDMETHODIMP GetSkipInfo(SPVSKIPTYPE *t, long *n) {
        *t = SPVST_SENTENCE;
        *n = skipAsk;
        return S_OK;
    }
    STDMETHODIMP CompleteSkip(long n) {
        skipAsked = true;
        skipped = n;
        return S_OK;
    }
    std::vector<Event> only(SPEVENTENUM id) const {
        std::vector<Event> out;
        for (auto &e : events)
            if (e.id == id) out.push_back(e);
        return out;
    }
};

/* A fragment list as SAPI hands it over once it has parsed the markup.
 * Fragments are separated by "|"; "#name" is a bookmark; a fragment may
 * open with {r=N} (rate), {p=N} (pitch), {v=N} (volume), {s} (spell) or
 * {sil=N} (N ms of silence, with no text). Source offsets are counted as if
 * the fragments' text were one string. */
struct Script {
    std::vector<SPVTEXTFRAG> frags;
    std::vector<std::wstring> text;
    explicit Script(const std::wstring &s) {
        size_t at = 0;
        for (;;) {
            size_t bar = s.find(L'|', at);
            text.push_back(s.substr(at, bar == std::wstring::npos ? std::wstring::npos : bar - at));
            if (bar == std::wstring::npos) break;
            at = bar + 1;
        }
        frags.assign(text.size(), SPVTEXTFRAG());
        ULONG src = 0;
        for (size_t i = 0; i < text.size(); i++) {
            SPVTEXTFRAG &f = frags[i];
            memset(&f, 0, sizeof f);
            f.State.eAction = SPVA_Speak;
            f.State.Volume = 100;
            std::wstring &t = text[i];
            while (!t.empty() && t[0] == L'{') {
                size_t close = t.find(L'}');
                std::wstring m = t.substr(1, close - 1);
                t.erase(0, close + 1);
                if (m == L"s") f.State.eAction = SPVA_SpellOut;
                else if (!m.compare(0, 4, L"sil=")) {
                    f.State.eAction = SPVA_Silence;
                    f.State.SilenceMSecs = _wtol(m.c_str() + 4);
                } else if (!m.compare(0, 2, L"r=")) f.State.RateAdj = _wtol(m.c_str() + 2);
                else if (!m.compare(0, 2, L"p=")) f.State.PitchAdj.MiddleAdj = _wtol(m.c_str() + 2);
                else if (!m.compare(0, 2, L"v=")) f.State.Volume = (USHORT)_wtol(m.c_str() + 2);
            }
            if (!t.empty() && t[0] == L'#') {
                f.State.eAction = SPVA_Bookmark;
                t.erase(0, 1);
            }
            f.pTextStart = t.empty() ? 0 : t.c_str();
            f.ulTextLen = (ULONG)t.size();
            f.ulTextSrcOffset = src;
            if (f.State.eAction != SPVA_Bookmark) src += (ULONG)t.size();
            if (i + 1 < text.size()) f.pNext = &frags[i + 1];
        }
    }
};

static std::wstring g_firmware;

static ISpTTSEngine *engine(const wchar_t *module, const wchar_t *speaker, HRESULT *setResult = 0,
                            const std::wstring *folder = 0) {
    ISpTTSEngine *e = 0;
    if (FAILED(create_engine(IID_ISpTTSEngine, (void **)&e))) return 0;
    ISpObjectWithToken *w = 0;
    e->QueryInterface(IID_ISpObjectWithToken, (void **)&w);
    FakeToken *t = new FakeToken(module, speaker, folder ? *folder : g_firmware);
    HRESULT hr = w->SetObjectToken(t);
    w->Release();
    if (setResult) *setResult = hr;
    if (FAILED(hr)) {
        e->Release();
        return 0;
    }
    return e;
}

static HRESULT say(ISpTTSEngine *e, const wchar_t *script, FakeSite &site) {
    Script s(script);
    return e->Speak(0, GUID_NULL, 0, s.frags.data(), &site);
}

static double seconds(const FakeSite &s) { return s.audio.size() / 2.0 / DTUSB_SAMPLE_RATE; }

/* A sound device that starts playing with the first write and plays in real
 * time: the gaps it would have had to wait through once speech was heard
 * (silence running dry is only a later start). Returns the longest, in ms,
 * and counts them. */
static double worst_gap(const FakeSite &s, int *count) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const double rate = DTUSB_SAMPLE_RATE * 2.0;
    double end = 0, worst = 0; /* when what was written runs out, in s from the first write */
    bool heard = false;
    int n = 0;
    const short *a = (const short *)s.audio.data();
    for (size_t k = 0; k < s.arrivals.size(); k++) {
        const auto &w = s.arrivals[k];
        double t = (double)(w.when - s.arrivals[0].when) / f.QuadPart;
        if (k && t > end && heard) {
            n++;
            if ((t - end) * 1000 > worst) worst = (t - end) * 1000;
        }
        end = (t > end ? t : end) + w.bytes / rate;
        for (size_t i = w.before / 2; i < (w.before + w.bytes) / 2 && !heard; i++) heard = a[i] > 32 || a[i] < -32;
    }
    if (count) *count = n;
    return worst;
}

static int peak(const FakeSite &s) {
    int p = 0;
    const short *a = (const short *)s.audio.data();
    for (size_t i = 0; i < s.audio.size() / 2; i++) p = max(p, abs((int)a[i]));
    return p;
}

/* the longest run of exact zeros, in ms */
static double longest_zeros(const FakeSite &s) {
    const short *a = (const short *)s.audio.data();
    size_t best = 0, run = 0;
    for (size_t i = 0; i < s.audio.size() / 2; i++) {
        run = a[i] ? 0 : run + 1;
        if (run > best) best = run;
    }
    return best * 1000.0 / DTUSB_SAMPLE_RATE;
}

static void set_setting(const std::wstring &file, const char *line) {
    FILE *f = 0;
    if (!_wfopen_s(&f, file.c_str(), L"w") && f) {
        fprintf(f, "%s\n", line);
        fclose(f);
    }
}

int wmain(int argc, wchar_t **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: sapitest FIRMWARE_FOLDER\n");
        return 2;
    }
    g_firmware = argv[1];
    /* settings of this test's own, not the user's */
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring userSettings = std::wstring(tmp) + L"dtusb_sapitest_user.toml";
    std::wstring machineSettings = std::wstring(tmp) + L"dtusb_sapitest_machine.toml";
    DeleteFileW(userSettings.c_str());
    DeleteFileW(machineSettings.c_str());
    SetEnvironmentVariableW(L"DTUSB_SAPI_SETTINGS_USER", userSettings.c_str());
    SetEnvironmentVariableW(L"DTUSB_SAPI_SETTINGS_MACHINE", machineSettings.c_str());
    CoInitializeEx(0, COINIT_MULTITHREADED);
    units_init();
    {
        /* Run as Windows may run a screen reader, which works in the
         * background: in "efficiency mode", on a hybrid processor's slow
         * cores at low speed. The engine asks for full speed while it
         * speaks; without that, this test falls behind and fails. */
        PROCESS_POWER_THROTTLING_STATE p = {PROCESS_POWER_THROTTLING_CURRENT_VERSION,
                                            PROCESS_POWER_THROTTLING_EXECUTION_SPEED,
                                            PROCESS_POWER_THROTTLING_EXECUTION_SPEED};
        BOOL ok = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &p, sizeof p);
        printf("     (efficiency mode: %s)\n", ok ? "on, as for a screen reader in the background" : "not available here");
    }

    ISpTTSEngine *paul = engine(L"useng", L"paul");
    check(paul != 0, "a US English voice takes its token");
    if (!paul) return 1;

    {
        FakeSite s;
        DWORD t0 = GetTickCount();
        HRESULT hr = say(paul, L"Hello, this is the emulated DECtalk USB.", s);
        DWORD first = GetTickCount() - t0;
        FakeSite s2;
        t0 = GetTickCount();
        say(paul, L"Hello, this is the emulated DECtalk USB.", s2);
        DWORD second = GetTickCount() - t0;
        printf("     (%.2f s of speech; %lu ms the first time, with the unit starting, %lu ms after)\n", seconds(s),
               (unsigned long)first, (unsigned long)second);
        check(hr == S_OK && seconds(s) > 1.0 && peak(s) > 3000, "it speaks a sentence");
        check(s.audio.size() == s2.audio.size(), "and the same again, sample for sample in length");
        const short *a = (const short *)s.audio.data();
        size_t n = s.audio.size() / 2, tail = 0;
        while (tail < n && !a[n - 1 - tail]) tail++;
        check(tail >= DTUSB_SAMPLE_RATE / 20, "ending in at least 50 ms of silence");
    }
    {
        /* JAWS: a word per fragment, a bookmark between every pair */
        FakeSite s;
        HRESULT hr = say(paul, L"Hello|#1|world|#2|again", s);
        auto m = s.only(SPEI_TTS_BOOKMARK);
        check(hr == S_OK && m.size() == 2 && m[0].name == L"1" && m[1].name == L"2" && m[0].w == 1 && m[1].w == 2,
              "bookmarks between words come back, in order");
        check(m.size() == 2 && m[0].offset > 0 && m[0].offset < m[1].offset && m[1].offset < s.audio.size() &&
                  m[0].offset % 2 == 0,
              "each at its place in the sound");
        printf("     (marks at %.2f s and %.2f s of %.2f s)\n", m.size() > 0 ? m[0].offset / 22050.0 : 0,
               m.size() > 1 ? m[1].offset / 22050.0 : 0, seconds(s));
    }
    {
        FakeSite s;
        HRESULT hr = say(paul, L"#7", s);
        check(hr == S_OK && s.only(SPEI_TTS_BOOKMARK).size() == 1 && s.audio.empty(),
              "a bookmark with nothing to say is answered, without sound");
    }
    {
        FakeSite s;
        s.interest |= (1ULL << SPEI_WORD_BOUNDARY) | (1ULL << SPEI_SENTENCE_BOUNDARY);
        HRESULT hr = say(paul, L"The quick brown fox. It jumps!", s);
        auto w = s.only(SPEI_WORD_BOUNDARY);
        bool places = w.size() == 6 && w[0].l == 0 && w[0].w == 3 && w[1].l == 4 && w[1].w == 5 && w[2].l == 10 &&
                      w[3].l == 16 && w[3].w == 3 && w[4].l == 21 && w[4].w == 2 && w[5].l == 24 && w[5].w == 5;
        bool rising = true;
        for (size_t i = 1; i < w.size(); i++) rising = rising && w[i].offset > w[i - 1].offset;
        check(hr == S_OK && places, "word events name each word's place and length in the text");
        check(rising && !w.empty() && w.back().offset < s.audio.size(), "and come in order, as each is spoken");
        auto t = s.only(SPEI_SENTENCE_BOUNDARY);
        check(t.size() == 2 && t[0].l == 0 && t[0].w == 21 && t[1].l == 21 && t[1].w == 9 && t[1].offset > t[0].offset,
              "sentence events too");
    }
    {
        FakeSite s;
        s.skipAfter = DTUSB_SAMPLE_RATE / 2 * 2;
        s.skipAsk = 1;
        FakeSite whole;
        say(paul, L"This is the first sentence, and it is long. Second one. Third one.", whole);
        HRESULT hr = say(paul, L"This is the first sentence, and it is long. Second one. Third one.", s);
        check(hr == S_OK && s.skipped == 1 && s.audio.size() < whole.audio.size() * 3 / 4,
              "a skip of one sentence goes on from the next");
    }
    {
        FakeSite fast, slow;
        say(paul, L"{r=10}One two three four five six seven eight.", fast);
        say(paul, L"{r=-10}One two three four five six seven eight.", slow);
        printf("     (%.2f s at +10, %.2f s at -10)\n", seconds(fast), seconds(slow));
        check(seconds(slow) > seconds(fast) * 3, "rate +10 is faster than -10, by the unit's 75 to 600 words a minute");
        FakeSite app;
        app.rate = 10;
        say(paul, L"One two three four five six seven eight.", app);
        check(app.audio.size() == fast.audio.size(), "the application's rate counts as the markup's does");
    }
    {
        FakeSite loud, quiet, markup;
        quiet.volume = 50;
        say(paul, L"Volume.", loud);
        say(paul, L"Volume.", quiet);
        say(paul, L"{v=50}Volume.", markup);
        double ratio = (double)peak(quiet) / peak(loud);
        printf("     (peaks: %d at 100, %d at 50, %d with {v=50})\n", peak(loud), peak(quiet), peak(markup));
        double ratio2 = (double)peak(markup) / peak(loud);
        check(ratio > 0.45 && ratio < 0.55 && ratio2 > 0.45 && ratio2 < 0.55,
              "volume 50 is half the amplitude, from the application or the markup");
    }
    {
        FakeSite word, spelled;
        say(paul, L"photograph", word);
        say(paul, L"{s}photograph", spelled);
        printf("     (%.2f s spoken, %.2f s spelled)\n", seconds(word), seconds(spelled));
        check(seconds(spelled) > seconds(word) * 2, "spelled text is read letter by letter");
    }
    {
        FakeSite s;
        HRESULT hr = say(paul, L"Before|{sil=500}|after", s);
        check(hr == S_OK && longest_zeros(s) >= 500, "a silence is that much silence");
    }
    {
        FakeSite fresh;
        say(paul, L"Yes.", fresh);
        FakeSite cut;
        cut.abortAfter = DTUSB_SAMPLE_RATE / 2 * 2;
        DWORD t0 = GetTickCount();
        HRESULT hr = say(paul, L"This sentence is going to be cut off long before it ends, by an interruption.", cut);
        DWORD took = GetTickCount() - t0;
        check(hr == S_OK && seconds(cut) < 0.7 && took < 1000, "an interruption stops it at once");
        FakeSite after;
        say(paul, L"Yes.", after);
        check(after.audio.size() == fresh.audio.size(), "and nothing of it is left for the next utterance");
    }
    {
        FakeSite off, on;
        say(paul, L"[:rate 600]One two three four five six seven eight.", off);
        set_setting(userSettings, "AcceptCommands = 1");
        say(paul, L"[:rate 600]One two three four five six seven eight.", on);
        set_setting(userSettings, "");
        printf("     (%.2f s with commands ignored, %.2f s with them accepted)\n", seconds(off), seconds(on));
        check(seconds(on) < seconds(off) * 0.6, "embedded commands work only when the setting accepts them");
        FakeSite back;
        say(paul, L"Yes.", back);
        FakeSite plain;
        say(paul, L"Yes.", plain);
        check(back.audio.size() == plain.audio.size(), "and the next utterance is back to normal");
    }
    {
        /* A unit just started says a thing the same way every time, so here
         * the classic voices can be told apart exactly: on, which is the
         * default, twice, then off. */
        FakeSite on, again, off;
        units_close();
        say(paul, L"One two three.", on);
        units_close();
        say(paul, L"One two three.", again);
        set_setting(userSettings, "ClassicVoices = 0");
        units_close();
        say(paul, L"One two three.", off);
        set_setting(userSettings, "");
        units_close();
        check(on.audio.size() > 0 && on.audio == again.audio, "a unit just started says the same thing the same way");
        check(off.audio.size() > 0 && off.audio != on.audio, "and ClassicVoices = 0 gives another voice");
    }
    {
        ISpTTSEngine *betty = engine(L"useng", L"betty");
        FakeSite b, p;
        say(betty, L"Hello.", b);
        say(paul, L"Hello.", p);
        check(betty && b.audio.size() && b.audio != p.audio, "Betty is not Paul");
        if (betty) betty->Release();
    }
    {
        wchar_t empty[MAX_PATH];
        GetTempPathW(MAX_PATH, empty);
        std::wstring nowhere = std::wstring(empty) + L"dtusb_sapitest_no_firmware";
        CreateDirectoryW(nowhere.c_str(), 0);
        HRESULT hr = S_OK;
        ISpTTSEngine *none = engine(L"useng", L"paul", &hr, &nowhere);
        check(!none && hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND), "a voice whose module is missing is refused");
        RemoveDirectoryW(nowhere.c_str());
    }
    if (module_present(g_firmware, MODULES[5])) {
        ISpTTSEngine *german = engine(L"germn", L"paul");
        FakeSite s;
        HRESULT hr = german ? say(german, L"Guten Tag. Wie geht es Ihnen?", s) : E_FAIL;
        check(hr == S_OK && seconds(s) > 1.0, "a German voice speaks German");
        if (german) german->Release();
    } else {
        printf("skip (no DTUGERMN.BIN)\n");
    }

    {
        /* what a screen reader sends: short items, a sentence, numbers */
        static const wchar_t *const items[] = {
            L"Desktop list", L"Recycle Bin, 1 of 12", L"File Explorer button",
            L"The quick brown fox jumps over the lazy dog, while the farmer watches from the porch.",
            L"On 12/03/2026 at 4:57 PM, 1,234,567 people paid $89.95 each.",
            L"Edit, multi line, blank", L"Start button",
        };
        int total = 0, last = 0;
        double worst = 0;
        for (int round = 0; round < 3; round++)
            for (const wchar_t *text : items) {
                FakeSite s;
                say(paul, text, s);
                int n = 0;
                double w = worst_gap(s, &n);
                total += n;
                if (round == 2) last += n;
                if (w > worst) worst = w;
                if (n) printf("     (%d gaps, up to %.0f ms: \"%ls\")\n", n, w, text);
            }
        printf("     (%d gaps in speech in 21 utterances, up to %.0f ms)\n", total, worst);
        check(last == 0, "a device playing from the first sound written never runs dry, once the engine has its measure");
    }
    {
        /* a paragraph, as a screen reader's Say All hands over */
        static const wchar_t para[] =
            L"The DECtalk USB was a small external speech synthesizer, made by Access Solutions, that "
            L"plugged into a computer's USB port and spoke with the voice of DECtalk. Blind and visually "
            L"impaired people used it with their screen readers for many years, at home, at school and at "
            L"work. On 12/03/2026, a project called libdtusb made it possible to run its own firmware on an "
            L"ordinary PC, so that the voice is not lost when the last units stop working. It costs nothing, "
            L"and anyone can use it with JAWS, NVDA or any program that speaks through SAPI 5.";
        /* how soon the sound made is 3 s ahead of a device playing it from
         * the first write: the margin against a busy or slow PC */
        auto ahead = [](const FakeSite &s) {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            for (auto &a : s.arrivals) {
                double t = (double)(a.when - s.arrivals[0].when) / f.QuadPart;
                if ((a.before + a.bytes) / 22050.0 - t >= 3.0) return t;
            }
            return 99.0;
        };
        /* the same text, the whole of it at once and a sentence at a time:
         * not sample for sample, as the unit's noise source runs on from
         * one utterance to the next, but as long, so no pause is added */
        auto both = [&](const wchar_t *text, FakeSite &whole, FakeSite &fed) {
            size_t keep = g_lookahead;
            g_lookahead = 1000;
            say(paul, text, whole);
            g_lookahead = keep;
            say(paul, text, fed);
        };
        FakeSite whole, fed;
        both(para, whole, fed);
        int n = 0;
        double w = worst_gap(fed, &n);
        printf("     (paragraph: 3 s ahead after %.2f s at once, %.2f s a sentence at a time;"
               " %.3f s and %.3f s of sound; %d gaps, up to %.0f ms)\n",
               ahead(whole), ahead(fed), seconds(whole), seconds(fed), n, w);
        check(ahead(fed) < ahead(whole) * 0.75,
              "a paragraph given a sentence at a time gets well ahead of real time sooner");
        check(fabs(seconds(fed) - seconds(whole)) < 0.05, "and is as long: no pause is added between sentences");
        check(n == 0, "and a device playing it never runs dry");
        {
            /* the same, with a device that holds half a second and makes the
             * engine wait while it is full: about 40 s, played in real time */
            FakeSite dev;
            dev.deviceMs = 500;
            say(paul, para, dev);
            printf("     (paragraph through a device holding 0.5 s: ran dry %d times, %.0f ms in all)\n", dev.dry, dev.dryMs);
            check(dev.dry == 0, "and a device that holds half a second and makes it wait never runs dry");
        }
        /* a short sentence before a long one leaves the least time to get
         * the long one ready */
        static const wchar_t mixed[] =
            L"Yes. The DECtalk USB was a small external speech synthesizer, made by Access Solutions, that "
            L"plugged into a computer's USB port and spoke with the voice of DECtalk. No. Blind and visually "
            L"impaired people used it with their screen readers for many years, at home, at school and at work.";
        FakeSite whole2, fed2;
        both(mixed, whole2, fed2);
        printf("     (short and long sentences: %.3f s at once, %.3f s a sentence at a time)\n", seconds(whole2),
               seconds(fed2));
        check(fabs(seconds(fed2) - seconds(whole2)) < 0.05, "even after a short sentence");
    }

    paul->Release();
    units_close();
    DeleteFileW(userSettings.c_str());
    DeleteFileW(machineSettings.c_str());
    printf(failures ? "%d failed\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
