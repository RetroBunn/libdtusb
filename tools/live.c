/*
 * live.c - run the emulated unit in real time, for the bridges (Windows)
 *
 * See live.h. The audio thread owns rendering: it renders 23 ms blocks
 * against the sound card (or the clock), collects the unit's replies with
 * the output sample at which each was sent, and counts how much of the
 * audio has been heard, so that a reply is passed on only once its audio
 * has played.
 */
#include "live.h"
#include "full_speed.h"
#include <mmsystem.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NBUF 6
#define BUFLEN 256 /* 23 ms per buffer at 11025 Hz */
#define IDLE_FRAMES (DTUSB_SAMPLE_RATE * 3 / 10)
#define REPLY_QUEUE 65536

HANDLE live_event;

static live_options opt;
static ULONGLONG start_ms;
static FILE *wav;
static uint32_t wav_samples;

/* cs guards the unit pointer and everything below it */
static CRITICAL_SECTION cs;
static dtusb *unit;
static dtusb_language language;
static HANDLE thread, quit_event, wake;
static volatile LONG flush_audio, reset_req;

/* replies with the output sample at which each was sent */
static struct { unsigned char b; uint64_t pos; } replies[REPLY_QUEUE];
static unsigned reply_head, reply_len;
static uint64_t played; /* samples the sound card has finished */
/* renders are numbered; replies from a render that began before the last
 * stop belong to speech that was stopped, and are dropped */
static uint64_t render_seq, stop_seq;
/* input not yet received by the unit; writes are numbered so that a value
 * measured before a write never replaces the count that includes it */
static size_t input_pending;
static uint64_t write_seq;

/* real-time pacing when nothing plays the audio */
static uint64_t pace_base_samples;
static ULONGLONG pace_base_ms;
static int pace_started;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */

void live_log(const char *fmt, ...)
{
    if (!start_ms) start_ms = GetTickCount64();
    va_list ap;
    ULONGLONG t = GetTickCount64() - start_ms;
    fprintf(stderr, "%5llu.%03llu ", t / 1000, t % 1000);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

const char *live_escape(const unsigned char *p, size_t n, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < n && o + 8 < cap; i++) {
        if (p[i] >= 0x20 && p[i] < 0x7f) out[o++] = (char)p[i];
        else o += (size_t)snprintf(out + o, cap - o, "<%02x>", p[i]);
    }
    if (o + 8 >= cap) { memcpy(out + o, "...", 3); o += 3; }
    out[o] = 0;
    return out;
}

static void wav_header(void)
{
    uint32_t data = wav_samples * 2, v;
    uint16_t w;
    fseek(wav, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, wav); v = 36 + data; fwrite(&v, 4, 1, wav);
    fwrite("WAVEfmt ", 1, 8, wav); v = 16; fwrite(&v, 4, 1, wav);
    w = 1; fwrite(&w, 2, 1, wav); w = 1; fwrite(&w, 2, 1, wav);
    v = DTUSB_SAMPLE_RATE; fwrite(&v, 4, 1, wav); v = DTUSB_SAMPLE_RATE * 2; fwrite(&v, 4, 1, wav);
    w = 2; fwrite(&w, 2, 1, wav); w = 16; fwrite(&w, 2, 1, wav);
    fwrite("data", 1, 4, wav); fwrite(&data, 4, 1, wav);
    fseek(wav, 0, SEEK_END);
}

static dtusb *open_unit(int greeting, dtusb_language lang)
{
    dtusb_options o;
    memset(&o, 0, sizeof o);
    o.flags = (greeting ? 0 : DTUSB_SKIP_GREETING) | (opt.analog ? DTUSB_ANALOG_FILTER : 0);
    o.firmware = opt.firmware;
    o.language = lang;
    o.settings_file = opt.settings;
    return dtusb_open_ex(&o);
}

/* ------------------------------------------------------------------ */
/* Audio thread                                                        */

static void collect_replies(uint64_t pos, uint64_t seq)
{
    unsigned char buf[256];
    size_t n;
    while ((n = dtusb_read(unit, buf, sizeof buf)) > 0) {
        EnterCriticalSection(&cs);
        int stopped = seq <= stop_seq;
        for (size_t i = 0; !stopped && i < n && reply_len < REPLY_QUEUE; i++) {
            unsigned k = (reply_head + reply_len) % REPLY_QUEUE;
            replies[k].b = buf[i];
            replies[k].pos = pos;
            reply_len++;
        }
        LeaveCriticalSection(&cs);
        if (stopped && opt.verbose) {
            char e[1100];
            live_log("(stopped: not sent) unit -> %s", live_escape(buf, n, e, sizeof e));
        }
    }
}

/* without a sound card, keep to real time by the clock: wait until the
 * audio rendered so far would have finished playing */
static void pace(uint64_t rendered)
{
    ULONGLONG now = GetTickCount64();
    ULONGLONG due = pace_base_ms + (rendered - pace_base_samples) * 1000 / DTUSB_SAMPLE_RATE;
    if (!pace_started || now > due + 200) { /* first audio, or after a quiet spell */
        pace_started = 1;
        pace_base_ms = now;
        pace_base_samples = rendered - BUFLEN;
        due = now + BUFLEN * 1000 / DTUSB_SAMPLE_RATE;
    }
    if (due > now) Sleep((DWORD)(due - now));
}

static void heard(uint64_t upto)
{
    EnterCriticalSection(&cs);
    played = upto;
    LeaveCriticalSection(&cs);
    SetEvent(live_event);
}

static DWORD WINAPI audio_main(LPVOID arg)
{
    (void)arg;
    full_speed();
    static short bufs[NBUF][BUFLEN];
    WAVEHDR hdr[NBUF];
    memset(hdr, 0, sizeof hdr);
    HANDLE done = CreateEventA(NULL, FALSE, FALSE, NULL);
    WAVEFORMATEX fmt;
    memset(&fmt, 0, sizeof fmt);
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 1;
    fmt.nSamplesPerSec = DTUSB_SAMPLE_RATE;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = 2;
    fmt.nAvgBytesPerSec = DTUSB_SAMPLE_RATE * 2;
    HWAVEOUT wo = NULL;
    int want_wave = opt.sound && !wav;
    int have_wave = want_wave &&
                    waveOutOpen(&wo, WAVE_MAPPER, &fmt, (DWORD_PTR)done, 0, CALLBACK_EVENT) == MMSYSERR_NOERROR;
    if (want_wave && !have_wave) live_log("no sound card; the unit runs silently");

    uint64_t rendered = 0, heard_upto = 0;
    int idle = 0; /* frames rendered since the unit went quiet */
    while (WaitForSingleObject(quit_event, 0) != WAIT_OBJECT_0) {
        int queued = 0;
        for (int i = 0; i < NBUF; i++) {
            /* Ctrl-C: cut the audio already queued. Checked before every
             * buffer, so that at most one buffer is rendered between the
             * stop and the cut; the unit holds new text for longer than
             * that (dtusb_stop), so none of it is lost. */
            if (InterlockedExchange(&flush_audio, 0) && have_wave) waveOutReset(wo);
            if (InterlockedExchange(&reset_req, 0)) {
                if (have_wave) waveOutReset(wo);
                EnterCriticalSection(&cs);
                dtusb *old = unit;
                unit = NULL;
                stop_seq = render_seq;
                while (reply_len && replies[(reply_head + reply_len - 1) % REPLY_QUEUE].pos > played) reply_len--;
                LeaveCriticalSection(&cs);
                dtusb_close(old); /* saves its flash settings, which the new start reads */
                dtusb *nu = open_unit(1, DTUSB_LANG_UNKNOWN);
                if (!nu) live_log("the unit did not restart: %s", dtusb_last_error());
                EnterCriticalSection(&cs);
                unit = nu;
                LeaveCriticalSection(&cs);
                idle = 0;
            }
            if (!unit) break;
            if (hdr[i].dwFlags & WHDR_PREPARED) {
                if (!(hdr[i].dwFlags & WHDR_DONE)) { queued++; continue; }
                waveOutUnprepareHeader(wo, &hdr[i], sizeof hdr[i]);
                hdr[i].dwFlags = 0;
                heard(heard_upto += BUFLEN);
            }
            int busy = dtusb_busy(unit);
            if (busy) idle = 0;
            else if (idle >= IDLE_FRAMES) continue;

            EnterCriticalSection(&cs);
            uint64_t seq = ++render_seq;
            LeaveCriticalSection(&cs);
            dtusb_render(unit, bufs[i], BUFLEN);
            rendered += BUFLEN;
            if (!busy) idle += BUFLEN;
            collect_replies(rendered, seq);

            EnterCriticalSection(&cs);
            uint64_t writes = write_seq;
            LeaveCriticalSection(&cs);
            size_t pend = dtusb_input_pending(unit);
            EnterCriticalSection(&cs);
            size_t before = input_pending;
            if (write_seq == writes) input_pending = pend;
            int fell = input_pending < before;
            LeaveCriticalSection(&cs);
            if (fell) SetEvent(live_event);

            if (have_wave) {
                hdr[i].lpData = (LPSTR)bufs[i];
                hdr[i].dwBufferLength = sizeof bufs[i];
                hdr[i].dwFlags = 0;
                waveOutPrepareHeader(wo, &hdr[i], sizeof hdr[i]);
                waveOutWrite(wo, &hdr[i], sizeof hdr[i]);
                queued++;
            } else {
                if (wav) {
                    fwrite(bufs[i], 2, BUFLEN, wav);
                    wav_samples += BUFLEN;
                }
                pace(rendered);
                heard(heard_upto = rendered);
            }
        }
        HANDLE h[3] = { quit_event, wake, done };
        if (queued) WaitForMultipleObjects(3, h, FALSE, 100);
        else if (!unit || idle >= IDLE_FRAMES) WaitForMultipleObjects(2, h, FALSE, 100);
    }
    if (have_wave) {
        waveOutReset(wo);
        for (int i = 0; i < NBUF; i++)
            if (hdr[i].dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(wo, &hdr[i], sizeof hdr[i]);
        waveOutClose(wo);
    }
    CloseHandle(done);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Interface                                                           */

int live_init(const live_options *o)
{
    opt = *o;
    if (!start_ms) start_ms = GetTickCount64();
    InitializeCriticalSection(&cs);
    live_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    quit_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (opt.wav) {
        wav = fopen(opt.wav, "wb");
        if (!wav) return 0;
        wav_header();
    }
    return 1;
}

int live_power(int on)
{
    if (on && !thread) {
        dtusb *d = open_unit(opt.greeting, opt.language);
        if (!d) return 0;
        language = dtusb_get_language(d);
        EnterCriticalSection(&cs);
        unit = d;
        reply_head = reply_len = 0;
        played = render_seq = stop_seq = write_seq = 0;
        input_pending = 0;
        LeaveCriticalSection(&cs);
        flush_audio = reset_req = 0;
        pace_started = 0;
        ResetEvent(quit_event);
        thread = CreateThread(NULL, 0, audio_main, NULL, 0, NULL);
        SetThreadPriority(thread, THREAD_PRIORITY_HIGHEST);
    } else if (!on && thread) {
        SetEvent(quit_event);
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
        thread = NULL;
        EnterCriticalSection(&cs);
        dtusb *d = unit;
        unit = NULL;
        reply_len = 0;
        input_pending = 0;
        LeaveCriticalSection(&cs);
        dtusb_close(d);
    }
    return 1;
}

void live_shutdown(void)
{
    live_power(0);
    if (wav) {
        wav_header();
        fclose(wav);
        wav = NULL;
    }
}

dtusb_language live_language(void) { return language; }

int live_on(void) { return thread != NULL; }

void live_set_filter(int on)
{
    EnterCriticalSection(&cs);
    opt.analog = on;
    if (unit) dtusb_set_output_filter(unit, on);
    LeaveCriticalSection(&cs);
}

void live_set_firmware(const char *path)
{
    static char copy[MAX_PATH];
    snprintf(copy, sizeof copy, "%s", path ? path : "");
    opt.firmware = copy;
}

void live_write(const void *p, size_t n)
{
    if (!n) return;
    EnterCriticalSection(&cs);
    if (unit) {
        dtusb_write(unit, p, n);
        write_seq++;
        input_pending += n;
    }
    LeaveCriticalSection(&cs);
    SetEvent(wake);
}

void live_stop(void)
{
    EnterCriticalSection(&cs);
    if (unit) dtusb_stop(unit);
    stop_seq = render_seq;
    while (reply_len && replies[(reply_head + reply_len - 1) % REPLY_QUEUE].pos > played) reply_len--;
    LeaveCriticalSection(&cs);
    InterlockedExchange(&flush_audio, 1);
    SetEvent(wake);
}

void live_reset(void)
{
    InterlockedExchange(&reset_req, 1);
    SetEvent(wake);
}

size_t live_read(unsigned char *buf, size_t max)
{
    size_t n = 0;
    EnterCriticalSection(&cs);
    while (n < max && reply_len && replies[reply_head].pos <= played) {
        buf[n++] = replies[reply_head].b;
        reply_head = (reply_head + 1) % REPLY_QUEUE;
        reply_len--;
    }
    LeaveCriticalSection(&cs);
    return n;
}

size_t live_input_pending(void)
{
    EnterCriticalSection(&cs);
    size_t n = input_pending;
    LeaveCriticalSection(&cs);
    return n;
}
