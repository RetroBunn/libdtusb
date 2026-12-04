/* The SAPI 5 engine of the DECtalk USB voices.
 *
 * Adapted from Panthera Speech's SAPI driver (sapi/panthera_sapi.cpp),
 * Copyright (c) 2026 Tamas Geczy, MIT License: see sapi/README.md. How
 * SAPI's fragments are grouped into runs, the bookmarks, the turns between
 * voices, skipping by sentence and the writing come from it. The speech
 * comes from the emulated DECtalk USB (unit.cpp), driven with its own
 * commands, and its index marks place the events.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sapi.h>
#include <sapiddk.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <map>
#include <string>
#include <vector>
#include "engine.h"
#include "unit.h"
#include "voices.h"
#include "settings.h"
#include "diagnostics.h"
#include "text.h"

namespace dtusb_sapi {
long g_objects;

static const size_t CHUNK = 512;  /* samples rendered at a time: 46 ms */
/* Busy and silent for this long, the unit is stuck, and the utterance is
 * abandoned rather than the application kept waiting. */
static const unsigned STUCK_SAMPLES = 30 * DTUSB_SAMPLE_RATE;
/* Sound made before any of an utterance is written: 120 ms to start with,
 * and more, up to half a second, once the engine is seen to fall behind
 * real time (see speak_run). Used with g_turn held. */
static const size_t PREROLL_START = DTUSB_SAMPLE_RATE * 12 / 100, PREROLL_MAX = DTUSB_SAMPLE_RATE / 2;
static size_t g_preroll = PREROLL_START;
/* Sentences given to the unit ahead of the one being spoken (see speak_run). */
size_t g_lookahead = 1;
/* [:rate n] takes 75 to 600 words a minute; 180 is the unit's default. */
static const int MIN_WPM = 75, MAX_WPM = 600, DEFAULT_WPM = 180;

static std::wstring token_string(ISpObjectToken *t, const wchar_t *name) {
    wchar_t *v = 0;
    std::wstring r;
    if (t && SUCCEEDED(t->GetStringValue(name, &v)) && v) {
        r = v;
        CoTaskMemFree(v);
    }
    return r;
}

static int clampi(long v, long lo, long hi) { return (int)(v < lo ? lo : v > hi ? hi : v); }

/* SAPI's rate is logarithmic, -10 to +10, with 0 the engine's default: here
 * 180 words a minute, rising to the unit's top of 600 at +10 and falling to
 * its bottom of 75 at -10. */
static int words_per_minute(long rate) {
    rate = clampi(rate, -10, 10);
    double end = rate >= 0 ? MAX_WPM : MIN_WPM;
    double wpm = DEFAULT_WPM * pow(end / DEFAULT_WPM, fabs((double)rate) / 10.0);
    return clampi(lround(wpm), MIN_WPM, MAX_WPM);
}

/* Index marks, numbered afresh across calls so that a reply from an
 * abandoned utterance can never be taken for one of this one's. Used with
 * g_turn held. The unit's limit is 32767. */
static int next_index() {
    static int last;
    last = last % 30000 + 1;
    return last;
}

/* **Full speed while speaking.** Windows 11 runs work it takes for the
 * background in "efficiency mode": on a hybrid processor, on the efficiency
 * cores at low speed. A screen reader has no window in front, so the thread
 * SAPI speaks on can be treated so, and measured there, the emulator made
 * sound at 2.5 times real time instead of 40, fell behind, and crackled. So
 * the thread asks out of it while it speaks, and afterwards hands the
 * choice back to Windows. SetThreadInformation is looked up, not linked,
 * as Windows 7 lacks it; older Windows ignore the request. */
struct FullSpeed {
    typedef BOOL(WINAPI *SetInfo)(HANDLE, THREAD_INFORMATION_CLASS, LPVOID, DWORD);
    SetInfo set;
    FullSpeed() : set(0) {
        HMODULE k = GetModuleHandleW(L"kernel32.dll");
        if (k) set = (SetInfo)GetProcAddress(k, "SetThreadInformation");
        THREAD_POWER_THROTTLING_STATE s = {THREAD_POWER_THROTTLING_CURRENT_VERSION,
                                           THREAD_POWER_THROTTLING_EXECUTION_SPEED, 0};
        if (set && !set(GetCurrentThread(), ThreadPowerThrottling, &s, sizeof s)) set = 0;
    }
    ~FullSpeed() {
        THREAD_POWER_THROTTLING_STATE s = {THREAD_POWER_THROTTLING_CURRENT_VERSION, 0, 0};
        if (set) set(GetCurrentThread(), ThreadPowerThrottling, &s, sizeof s);
    }
    FullSpeed(const FullSpeed &) = delete;
    FullSpeed &operator=(const FullSpeed &) = delete;
};

struct TurnHeld {
    explicit TurnHeld(HANDLE value) : h(value) {}
    ~TurnHeld() { ReleaseMutex(h); }
    TurnHeld(const TurnHeld &) = delete;
    TurnHeld &operator=(const TurnHeld &) = delete;

private:
    HANDLE h;
};

class Engine : public ISpTTSEngine, public ISpObjectWithToken {
    LONG refs;
    ISpObjectToken *token;
    const Module *module;
    const Speaker *speaker;
    std::wstring firmware;

public:
    Engine() : refs(1), token(0), module(0), speaker(0) { InterlockedIncrement(&g_objects); }
    ~Engine() {
        if (token) token->Release();
        InterlockedDecrement(&g_objects);
    }
    STDMETHODIMP QueryInterface(REFIID i, void **p) {
        if (!p) return E_POINTER;
        *p = 0;
        if (i == IID_IUnknown || i == IID_ISpTTSEngine) *p = (ISpTTSEngine *)this;
        else if (i == IID_ISpObjectWithToken) *p = (ISpObjectWithToken *)this;
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() {
        ULONG n = InterlockedDecrement(&refs);
        if (!n) delete this;
        return n;
    }

    /* A voice whose module is not there must fail here, not go quiet later.
     * A screen reader told "no" falls back to a voice that can speak;
     * silence is the one failure it cannot recover from. */
    STDMETHODIMP SetObjectToken(ISpObjectToken *t) {
        if (!t) return E_INVALIDARG;
        if (token) return E_UNEXPECTED;
        const Module *m = find_module(token_string(t, L"DTUSBModule"));
        const Speaker *s = find_speaker(token_string(t, L"DTUSBSpeaker"));
        if (!m || !s) return E_INVALIDARG;
        std::wstring folder = token_string(t, L"DataPath");
        if (folder.empty()) folder = default_firmware_folder();
        if (!module_present(folder, *m)) {
            logline(L"voice refused: no %s in %.200s", m->file, folder.c_str());
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        }
        token = t;
        t->AddRef();
        module = m;
        speaker = s;
        firmware = folder;
        return S_OK;
    }
    STDMETHODIMP GetObjectToken(ISpObjectToken **t) {
        if (!t) return E_POINTER;
        *t = token;
        if (token) token->AddRef();
        return token ? S_OK : S_FALSE;
    }
    STDMETHODIMP GetOutputFormat(const GUID *, const WAVEFORMATEX *, GUID *id, WAVEFORMATEX **wf) {
        if (!id || !wf) return E_POINTER;
        *id = SPDFID_WaveFormatEx;
        WAVEFORMATEX f = {WAVE_FORMAT_PCM, 1, DTUSB_SAMPLE_RATE, DTUSB_SAMPLE_RATE * 2, 2, 16, 0};
        *wf = (WAVEFORMATEX *)CoTaskMemAlloc(sizeof f);
        if (!*wf) return E_OUTOFMEMORY;
        **wf = f;
        return S_OK;
    }
    STDMETHODIMP Speak(DWORD, REFGUID, const WAVEFORMATEX *, const SPVTEXTFRAG *frags, ISpTTSEngineSite *site) {
        /* A COM method must never let an exception out: SAPI has no handler
         * for one, and the application dies of it. */
        try {
            return speakInner(frags, site);
        } catch (...) {
            return E_FAIL;
        }
    }

private:
    struct Mark {
        std::wstring name;
        size_t pos;
    };
    /* where a stretch of a run's text came from in the application's */
    struct Seg {
        size_t at;
        ULONG src;
        size_t len;
    };
    /* A run is the longest stretch of fragments that agree on rate, pitch,
     * volume and spelling: one utterance of the unit. Plain text is one run;
     * a change of state is where the application asked for one. */
    struct Run {
        long rateAdj, pitchAdj;
        ULONG volume;
        bool spell;
        ULONG silenceMs;
        std::wstring text;
        std::vector<Mark> marks;
        std::vector<Seg> segs;
        std::vector<size_t> starts; /* where its sentences start */
        size_t firstSentence = 0;   /* the number of its first in the whole call */
        bool same(const SPVSTATE &s, bool sp) const {
            return !silenceMs && spell == sp && rateAdj == s.RateAdj && pitchAdj == s.PitchAdj.MiddleAdj &&
                   volume == s.Volume;
        }
        ULONG source(size_t pos) const {
            for (const Seg &g : segs)
                if (pos >= g.at && pos < g.at + g.len) return g.src + (ULONG)(pos - g.at);
            return segs.empty() ? 0 : segs.back().src + (ULONG)segs.back().len;
        }
        size_t sentence_end(size_t k) const { return k + 1 < starts.size() ? starts[k + 1] : text.size(); }
    };

    HRESULT speakInner(const SPVTEXTFRAG *frags, ISpTTSEngineSite *site) {
        if (!token || !site) return E_UNEXPECTED;
        /* JAWS sends each word as its own fragment with a bookmark between
         * every pair, and a bookmark fragment's text is its name. Only text
         * meant to be heard goes in, with a space restored at the seam when
         * neither side brought one. The bookmarks are the pacing contract for
         * clients that index: one that never arrives is an utterance the
         * client eventually gives up on as stuck. */
        std::vector<Run> runs;
        std::vector<Mark> pending;
        int cur = -1;
        auto open_run = [&](const SPVSTATE &s, bool sp, ULONG silence) {
            Run r;
            r.rateAdj = s.RateAdj;
            r.pitchAdj = s.PitchAdj.MiddleAdj;
            r.volume = s.Volume;
            r.spell = sp;
            r.silenceMs = silence;
            r.marks.swap(pending); /* marks waiting for a start */
            for (auto &m : r.marks) m.pos = 0;
            runs.push_back(r);
            cur = (int)runs.size() - 1;
        };
        for (auto f = frags; f; f = f->pNext) {
            const SPVSTATE &st = f->State;
            if (st.eAction == SPVA_Bookmark) {
                if (f->pTextStart && f->ulTextLen) {
                    Mark m;
                    m.name.assign(f->pTextStart, f->ulTextLen);
                    if (cur < 0) {
                        m.pos = 0;
                        pending.push_back(m);
                    } else {
                        Run &r = runs[cur];
                        m.pos = r.silenceMs ? (size_t)-1 : r.text.size(); /* after a silence, after it */
                        r.marks.push_back(m);
                    }
                }
                continue;
            }
            if (st.eAction == SPVA_Silence) {
                open_run(st, false, st.SilenceMSecs ? st.SilenceMSecs : 1);
                continue;
            }
            switch (st.eAction) {
            case SPVA_Speak:
            case SPVA_SpellOut:
            case SPVA_Pronounce:
                break;
            default:
                continue;
            }
            if (!f->pTextStart || !f->ulTextLen) continue;
            bool spell = st.eAction == SPVA_SpellOut;
            if (cur < 0 || !runs[cur].same(st, spell)) open_run(st, spell, 0);
            Run &r = runs[cur];
            if (!r.text.empty() && !iswspace(r.text.back()) && !iswspace(f->pTextStart[0])) r.text.push_back(L' ');
            r.segs.push_back({r.text.size(), f->ulTextSrcOffset, f->ulTextLen});
            r.text.append(f->pTextStart, f->ulTextLen);
        }
        /* Bookmarks are answered even when there is nothing to say. */
        if (runs.empty() && pending.empty()) return S_OK;

        bool commands = setting_dword(L"AcceptCommands", 0) != 0;
        bool filter = setting_dword(L"OutputFilter", 0) != 0;
        /* DECtalk's classic intonation and phrasing, [:mode reading on],
         * which is how the unit starts; off uses the engine's newer rules,
         * with stronger pitch accents. The voices are the same. Sent before
         * every utterance, so a command in the text cannot carry it over. */
        bool classic = setting_dword(L"ClassicVoices", 1) != 0;
        DWORD inflection = setting_dword(L"Inflection", 50);
        if (inflection > 100) inflection = 100;
        ULONGLONG interest = 0;
        site->GetEventInterest(&interest);
        bool wantWords = (interest & (1ULL << SPEI_WORD_BOUNDARY)) != 0;
        bool wantSentences = (interest & (1ULL << SPEI_SENTENCE_BOUNDARY)) != 0;
        long hostRate = 0;
        site->GetRate(&hostRate);

        /* Two voices take turns; they never talk over each other. The one
         * waiting may give up its place: an application that cancels it while
         * it waits is answered then, not when the voice ahead finishes. */
        for (;;) {
            DWORD got = WaitForSingleObject(g_turn, 5);
            if (got == WAIT_OBJECT_0 || got == WAIT_ABANDONED) break;
            if (got != WAIT_TIMEOUT) return E_FAIL;
            if (site->GetActions() & SPVES_ABORT) return S_OK;
        }
        TurnHeld lock(g_turn);
        FullSpeed fullSpeed;
        DWORD started = GetTickCount();

        bool speaks = false;
        for (auto &r : runs)
            if (!r.silenceMs && !r.text.empty()) speaks = true;
        Unit *u = 0;
        bool ok = true, aborted = false, skipping = false;
        if (speaks) {
            u = unit_get(firmware, module->slot, filter);
            if (!u) ok = false;
            else if (dtusb_busy(u->d)) unit_settle(u, true); /* whatever an earlier call left */
        }

        ULONGLONG total = 0;
        LARGE_INTEGER qpf;
        QueryPerformanceFrequency(&qpf);
        double writeWait = 0; /* seconds spent in SAPI's Write, for the log */
        auto add_event = [&](SPEVENTENUM id, ULONGLONG at, WPARAM w, LPARAM l, SPEVENTLPARAMTYPE type) {
            SPEVENT ev;
            memset(&ev, 0, sizeof ev);
            ev.eEventId = id;
            ev.elParamType = type;
            ev.ullAudioStreamOffset = at;
            ev.wParam = w;
            ev.lParam = l;
            site->AddEvents(&ev, 1);
        };
        auto fire = [&](const Mark &m, ULONGLONG at) {
            add_event(SPEI_TTS_BOOKMARK, at, (WPARAM)_wtol(m.name.c_str()), (LPARAM)m.name.c_str(),
                      SPET_LPARAM_IS_STRING);
        };
        /* Everything is taken in full. Write may take part of a block, or
         * nothing at all while the audio device's buffer is full (Windows 7's
         * SAPI does exactly that), and what it did not take is offered again
         * after a short wait, the abort flag checked between tries. */
        auto write_out = [&](const BYTE *p, ULONG n, bool mayskip) -> bool {
            while (n) {
                DWORD act = site->GetActions();
                if (act & SPVES_ABORT) {
                    aborted = true;
                    return true;
                }
                if (mayskip && (act & SPVES_SKIP)) {
                    skipping = true;
                    return true;
                }
                ULONG took = 0;
                LARGE_INTEGER w0, w1;
                QueryPerformanceCounter(&w0);
                HRESULT whr = site->Write(p, n, &took);
                QueryPerformanceCounter(&w1);
                writeWait += (double)(w1.QuadPart - w0.QuadPart) / qpf.QuadPart;
                if (FAILED(whr)) return false;
                if (took > n) took = n;
                if (!took) {
                    Sleep(5);
                    continue;
                }
                p += took;
                n -= took;
                total += took;
            }
            return true;
        };

        /* A sentence starts with each run, and after a full stop, question
         * mark or exclamation mark followed by a space: what a skip request
         * counts in, and what sentence events report. */
        size_t sentences = 0;
        for (auto &r : runs) {
            if (r.silenceMs) continue;
            r.firstSentence = sentences++;
            r.starts.assign(1, 0);
            if (r.spell) continue;
            for (size_t i = 0; i + 1 < r.text.size(); i++) {
                wchar_t c = r.text[i];
                if ((c == L'.' || c == L'?' || c == L'!') && iswspace(r.text[i + 1])) {
                    size_t j = i + 1;
                    while (j < r.text.size() && iswspace(r.text[j])) j++;
                    if (j < r.text.size()) {
                        r.starts.push_back(j);
                        sentences++;
                    }
                    i = j - 1;
                }
            }
        }
        auto blank = [](const std::wstring &s, size_t from, size_t to) {
            for (size_t i = from; i < to && i < s.size(); i++)
                if (!iswspace(s[i])) return false;
            return true;
        };
        size_t sentence = 0; /* the one being spoken */
        auto fire_sentence = [&](const Run &r, size_t k, ULONGLONG at) {
            if (!wantSentences) return;
            size_t a = r.starts[k], b = r.sentence_end(k);
            add_event(SPEI_SENTENCE_BOUNDARY, at, (WPARAM)(b - a), (LPARAM)r.source(a), SPET_LPARAM_IS_UNDEFINED);
        };

        /* One run, from `from` in its text: true to go on, false when a skip
         * request has to be answered first. */
        auto speak_run = [&](size_t ri, size_t from) -> bool {
            Run &r = runs[ri];
            if (r.silenceMs) {
                for (auto &m : r.marks)
                    if (m.pos != (size_t)-1) fire(m, total);
                std::vector<BYTE> zero((size_t)r.silenceMs * DTUSB_SAMPLE_RATE / 1000 * 2);
                if (!write_out(zero.data(), (ULONG)zero.size(), true)) ok = false;
                if (aborted) return true;
                if (skipping) return false;
                for (auto &m : r.marks)
                    if (m.pos == (size_t)-1) fire(m, total);
                return true;
            }
            const std::wstring &body = r.text;
            size_t k0 = 0;
            for (size_t k = 1; k < r.starts.size(); k++)
                if (r.starts[k] <= from) k0 = k;
            sentence = r.firstSentence + k0;
            /* -1: passed over by a skip, 0: before anything said,
             *  1: between words, 2: after it all */
            std::vector<int> where(r.marks.size());
            for (size_t i = 0; i < r.marks.size(); i++)
                where[i] = r.marks[i].pos < from ? -1
                           : blank(body, from, r.marks[i].pos) ? 0
                           : blank(body, r.marks[i].pos, body.size()) ? 2
                                                                     : 1;
            std::vector<bool> fired(r.marks.size(), false);
            for (size_t i = 0; i < r.marks.size(); i++)
                if (where[i] == 0) {
                    fire(r.marks[i], total);
                    fired[i] = true;
                }
            if (blank(body, from, body.size())) {
                for (size_t i = 0; i < r.marks.size(); i++)
                    if (!fired[i] && where[i] != -1) fire(r.marks[i], total);
                return true;
            }

            /* An index mark wherever something has to be known: a bookmark
             * between words, a sentence starting, and, when the application
             * asks for them, each word. */
            struct Place {
                std::vector<size_t> marks;
                long sentence = -1;
                long word = -1;
            };
            std::map<size_t, Place> places;
            for (size_t i = 0; i < r.marks.size(); i++)
                if (where[i] == 1) places[r.marks[i].pos].marks.push_back(i);
            for (size_t k = k0 + 1; k < r.starts.size(); k++) places[r.starts[k]].sentence = (long)k;
            std::vector<Span> words;
            if (wantWords && !r.spell) words = word_spans(body, from, body.size());
            for (size_t w = 0; w < words.size(); w++) places[words[w].token].word = (long)w;
            std::vector<const Place *> order;
            std::map<int, size_t> seqOf;
            std::vector<Insert> inserts;
            for (auto &p : places) {
                int id = next_index();
                seqOf[id] = order.size();
                order.push_back(&p.second);
                char cmd[32];
                sprintf_s(cmd, sizeof cmd, "[:index mark %d]", id);
                inserts.push_back({p.first, cmd});
            }
            /* The speaker's own voice, then this run's pitch and rate.
             * SAPI asks for the two to combine: the application's rate is the
             * base and the markup moves it, inside -10..+10, and the volume
             * markup is a share of the application's volume. A pitch step is
             * a tenth of an octave, so the ends land an octave out, as the
             * NVDA add-on's pitch slider does; the Inflection setting scales
             * the pitch range as its inflection slider does. */
            bool us = module->slot == 1;
            int ap0 = us ? speaker->usPitch : speaker->pitch, pr0 = us ? speaker->usRange : speaker->range;
            int ap = clampi(lround(ap0 * pow(2.0, clampi(r.pitchAdj, -10, 10) / 10.0)), 50, 350);
            int pr = clampi(lround(pr0 * (double)inflection / 50.0), 0, 250);
            int wpm = words_per_minute(hostRate + r.rateAdj);
            char prefix[200];
            sprintf_s(prefix, sizeof prefix,
                      "[:phoneme arpabet speak on][:mode spell off][:mode reading %s][:%s][:dv ap %d pr %d][:rate %d]"
                      "[:vol att 140]",
                      classic ? "on" : "off", speaker->code, ap, pr, wpm);

            /* **The text goes to the unit a sentence at a time, one ahead of
             * the sentence being spoken, not all at once.** Given a whole
             * paragraph, the firmware analyses all of it as speech starts,
             * and for a second or two the emulator makes sound barely faster
             * than real time; on a busy or slow PC, slower, and the start of
             * every long chunk stutters. Fed this way, it analyses each
             * sentence while the one before it is spoken. Measured on a
             * paragraph: 4.2 s of sound made in the first second instead of
             * 1.4, and the same length in all. With none ahead, the unit runs
             * out of text between sentences, and pauses. Each piece ends at
             * a sentence start, whose index mark is how the engine knows to
             * send the next. */
            std::vector<size_t> cuts(1, from);
            for (size_t k = k0 + 1; k < r.starts.size(); k++) cuts.push_back(r.starts[k]);
            cuts.push_back(body.size());
            size_t pieces = cuts.size() - 1, fed = 0;
            auto feed = [&](size_t upto) {
                for (; fed < upto && fed < pieces; fed++) {
                    std::string out;
                    if (!fed) {
                        out = prefix;
                        if (r.spell) out += "[:mode spell on]";
                    }
                    out += dectalk_text(body, cuts[fed], cuts[fed + 1], commands && !r.spell, inserts);
                    if (fed + 1 == pieces) {
                        if (r.spell) out += "[:mode spell off]";
                        out += '\x0b'; /* Ctrl-K: speak it now */
                    }
                    dtusb_write(u->d, out.data(), out.size());
                }
            };

            size_t firedUpTo = 0;
            auto reach = [&](size_t seq, ULONGLONG at) {
                for (; firedUpTo <= seq && firedUpTo < order.size(); firedUpTo++) {
                    const Place &p = *order[firedUpTo];
                    for (size_t i : p.marks) {
                        fire(r.marks[i], at);
                        fired[i] = true;
                    }
                    if (p.sentence >= 0) {
                        sentence = r.firstSentence + (size_t)p.sentence;
                        fire_sentence(r, (size_t)p.sentence, at);
                        feed((size_t)p.sentence - k0 + 1 + g_lookahead);
                    }
                    if (p.word >= 0) {
                        const Span &w = words[(size_t)p.word];
                        add_event(SPEI_WORD_BOUNDARY, at, (WPARAM)w.len, (LPARAM)r.source(w.pos),
                                  SPET_LPARAM_IS_UNDEFINED);
                    }
                }
            };

            if (wantSentences) fire_sentence(r, k0, total);

            /* for the diagnostic log: how this run went against the clock */
            LARGE_INTEGER runStart;
            QueryPerformanceCounter(&runStart);
            double renderTime = 0, slowest = 0, waitBefore = writeWait, firstWrite = -1;
            unsigned slowBlocks = 0;
            feed(1 + g_lookahead);
            uint64_t sampleBase = dtusb_sample_position(u->d);
            ULONGLONG streamBase = total, last = total;
            std::vector<int16_t> pcm(CHUNK);
            unsigned silentBusy = 0;
            /* As speech starts, the firmware is busy analysing the text, and
             * the emulator makes sound only a little faster than real time,
             * or slower, on a PC that is slow or has just woken its
             * processor. A device that starts playing with the first sound
             * then runs dry, and the start of the utterance stutters. So the
             * start is held back until g_preroll samples are made (most of
             * them the unit's own leading silence) or the run is over. */
            std::vector<int16_t> held;
            bool flowing = false;
            LARGE_INTEGER freq, t0;
            QueryPerformanceFrequency(&freq);
            t0.QuadPart = 0;
            double queued = 0, behind = 0; /* seconds: written since it flowed; how far behind in all */
            for (;;) {
                DWORD act = site->GetActions();
                if (act & SPVES_ABORT) {
                    aborted = true;
                    break;
                }
                if (act & SPVES_SKIP) {
                    skipping = true;
                    break;
                }
                u->reached.clear();
                LARGE_INTEGER r0, r1;
                QueryPerformanceCounter(&r0);
                dtusb_render(u->d, pcm.data(), CHUNK);
                QueryPerformanceCounter(&r1);
                double took = (double)(r1.QuadPart - r0.QuadPart) / qpf.QuadPart;
                renderTime += took;
                if (took > slowest) slowest = took;
                if (took > (double)CHUNK / DTUSB_SAMPLE_RATE) slowBlocks++;
                bool busy = dtusb_busy(u->d) != 0;
                for (auto &x : u->reached) {
                    auto s = seqOf.find(x.first);
                    if (s == seqOf.end() || x.second < sampleBase) continue;
                    ULONGLONG at = streamBase + (x.second - sampleBase) * 2;
                    if (at < last) at = last;
                    reach(s->second, at);
                    last = at;
                }
                /* SAPI owns the application's volume: applied to the sound,
                 * read per chunk so a change during a paragraph is heard at
                 * once, and the run's volume markup is a share of it. */
                USHORT volume = 100;
                if (FAILED(site->GetVolume(&volume))) {
                    ok = false;
                    break;
                }
                unsigned gain = (unsigned)(volume > 100 ? 100 : volume) * (r.volume > 100 ? 100 : r.volume);
                bool silent = true;
                for (size_t i = 0; i < CHUNK; i++) {
                    if (gain != 10000) pcm[i] = (int16_t)((long long)pcm[i] * gain / 10000);
                    if (pcm[i] > 32 || pcm[i] < -32) silent = false;
                }
                if (!flowing) {
                    held.insert(held.end(), pcm.begin(), pcm.end());
                    if (!busy || held.size() >= g_preroll) {
                        QueryPerformanceCounter(&t0);
                        firstWrite = (double)(t0.QuadPart - runStart.QuadPart) / qpf.QuadPart;
                        if (!write_out((const BYTE *)held.data(), (ULONG)(held.size() * 2), true)) {
                            ok = false;
                            break;
                        }
                        queued = (double)held.size() / DTUSB_SAMPLE_RATE;
                        held.clear();
                        flowing = true;
                    }
                } else {
                    /* A device playing from the first write would have run
                     * out here if the sound written so far is over. */
                    LARGE_INTEGER now;
                    QueryPerformanceCounter(&now);
                    double t = (double)(now.QuadPart - t0.QuadPart) / freq.QuadPart;
                    if (t > queued) {
                        behind += t - queued; /* every gap delays the rest: they add up */
                        queued = t;
                    }
                    if (!write_out((const BYTE *)pcm.data(), (ULONG)(CHUNK * 2), true)) {
                        ok = false;
                        break;
                    }
                    queued += (double)CHUNK / DTUSB_SAMPLE_RATE;
                }
                if (aborted || skipping) break;
                if (!busy) {
                    /* Out of text with some still to send: a sentence's mark
                     * was missed. Send on rather than lose the rest. */
                    if (fed < pieces) {
                        feed(fed + 1 + g_lookahead);
                        continue;
                    }
                    break;
                }
                silentBusy = silent ? silentBusy + (unsigned)CHUNK : 0;
                if (silentBusy > STUCK_SAMPLES) {
                    logline(L"the unit stayed busy without a sound; utterance abandoned");
                    ok = false;
                    break;
                }
            }
            if (diagLevel()) {
                LARGE_INTEGER end;
                QueryPerformanceCounter(&end);
                logline(L"run: %u characters in %u sentences%s: %.2f s of sound made in %.0f ms (rendering %.0f ms; "
                        L"%u blocks slower than real time, the slowest %.0f ms for %.0f ms); first sound handed over "
                        L"after %.0f ms; behind real time %.0f ms in all; waited on SAPI's Write %.0f ms",
                        (unsigned)(body.size() - from), (unsigned)pieces,
                        aborted ? L" (interrupted)" : skipping ? L" (skipped)" : L"",
                        (double)(dtusb_sample_position(u->d) - sampleBase) / DTUSB_SAMPLE_RATE,
                        (double)(end.QuadPart - runStart.QuadPart) / qpf.QuadPart * 1000, renderTime * 1000,
                        slowBlocks, slowest * 1000, (double)CHUNK * 1000 / DTUSB_SAMPLE_RATE, firstWrite * 1000,
                        behind * 1000, (writeWait - waitBefore) * 1000);
            }
            if (aborted || skipping || !ok) {
                unit_settle(u, true);
                return !skipping;
            }
            /* Fell behind real time even so: hold back more from now on. */
            if (behind > 0.002 && g_preroll < PREROLL_MAX) {
                g_preroll += (size_t)((behind + 0.05) * DTUSB_SAMPLE_RATE);
                if (g_preroll > PREROLL_MAX) g_preroll = PREROLL_MAX;
                logline(L"fell %.0f ms behind real time; from now on %u ms are made before speech is written",
                        behind * 1000, (unsigned)(g_preroll * 1000 / DTUSB_SAMPLE_RATE));
            }
            /* Index marks the unit did not report go out now, in order. */
            if (!order.empty()) reach(order.size() - 1, total);
            for (size_t i = 0; i < r.marks.size(); i++)
                if (!fired[i] && where[i] != -1) fire(r.marks[i], total);
            return true;
        };

        for (auto &m : pending) fire(m, 0); /* marks and nothing else */
        size_t ri = 0, from = 0;
        bool stopped = false; /* a skip that ran out of text */
        while (ri < runs.size() && ok && !aborted) {
            if (speak_run(ri, from)) {
                ri++;
                from = 0;
                continue;
            }
            /* A skip request (ISpVoice::Skip): how many sentences, from the
             * one being spoken, and in which direction; 0 is the start of this
             * one. The number that could be skipped is reported, and speech
             * goes on from there if it was the number asked for, or, when the
             * text has fewer sentences than that, ends. */
            skipping = false;
            SPVSKIPTYPE type = SPVST_SENTENCE;
            long n = 0;
            if (FAILED(site->GetSkipInfo(&type, &n)) || type != SPVST_SENTENCE) {
                site->CompleteSkip(0);
                stopped = true;
                break;
            }
            long target = (long)sentence + n;
            if (target < 0 || target >= (long)sentences) {
                site->CompleteSkip(target < 0 ? -(long)sentence : (long)sentences - 1 - (long)sentence);
                stopped = true;
                break;
            }
            site->CompleteSkip(n);
            for (size_t j = 0; j < runs.size(); j++) {
                Run &q = runs[j];
                if (q.silenceMs) continue;
                if ((size_t)target >= q.firstSentence && (size_t)target < q.firstSentence + q.starts.size()) {
                    ri = j;
                    from = q.starts[(size_t)target - q.firstSentence];
                    break;
                }
            }
        }
        if (!aborted && !stopped) {
            /* A run that failed still answers the marks after it: an index
             * that never arrives is a stuck utterance to the client. */
            for (size_t j = ri; j < runs.size(); j++)
                for (auto &m : runs[j].marks) fire(m, total);
        }
        /* And a tail: some applications stop the sound device the moment
         * Speak returns, before it has drained. 50 ms of silence is what they
         * cut instead. */
        if (!aborted && total && ok) {
            static const BYTE pad[DTUSB_SAMPLE_RATE / 20 * 2] = {0};
            if (!write_out(pad, sizeof pad, false)) ok = false;
        }
        size_t chars = 0, marks = pending.size();
        for (auto &r : runs) {
            chars += r.text.size();
            marks += r.marks.size();
        }
        if (diagLevel() >= 2)
            logline(L"speak: %s, runs=%u chars=%u marks=%u bytes=%llu ms=%lu ok=%d aborted=%d text=\"%.40s\"",
                    token_string(token, 0).c_str(), (unsigned)runs.size(), (unsigned)chars, (unsigned)marks, total,
                    (unsigned long)(GetTickCount() - started), ok ? 1 : 0, aborted ? 1 : 0,
                    runs.empty() ? L"" : runs[0].text.c_str());
        else
            logline(L"speak: %s, runs=%u chars=%u marks=%u bytes=%llu ms=%lu ok=%d aborted=%d",
                    token_string(token, 0).c_str(), (unsigned)runs.size(), (unsigned)chars, (unsigned)marks, total,
                    (unsigned long)(GetTickCount() - started), ok ? 1 : 0, aborted ? 1 : 0);
        return aborted || ok ? S_OK : E_FAIL;
    }
};

HRESULT create_engine(REFIID iid, void **out) {
    Engine *e = new (std::nothrow) Engine;
    if (!e) return E_OUTOFMEMORY;
    HRESULT hr = e->QueryInterface(iid, out);
    e->Release();
    return hr;
}
}
