/*
 * dtusbd.c - drop-in replacement for the DECtalk USB driver DLLs
 *
 * Access Solutions shipped dtusbd.dll (32-bit) and dtusbd64.dll (64-bit) as
 * the programming interface to the DECtalk USB: screen readers and the
 * Access Solutions utility (dtuapp.exe) load them and call USBDT_*
 * functions, which talk to the unit through the dtusb.sys kernel driver.
 *
 * This DLL exports the same functions, but runs an emulated unit with
 * libdtusb and plays its audio on the default sound device. Programs that
 * load dtusbd.dll / dtusbd64.dll can therefore speak with the emulated unit
 * without any hardware or kernel driver. The behaviour of each function
 * follows the original DLLs (the 2011 dtusbd.dll and the 2010
 * dtusbd64.dll); see docs/HARDWARE.md, "EZ-USB and the Windows drivers".
 *
 * Optional settings, section [dtusb] of dtusb.ini. That file is looked for
 * next to this DLL, then in %ProgramData%\libdtusb (the place for a
 * machine-wide install, where screen readers running at the sign-in screen
 * find it too):
 *   firmware=PATH  speech module (.BIN) or folder of modules. Default:
 *                  %DTUSB_FIRMWARE%, else this DLL's folder if it holds
 *                  DTU*.BIN modules, else %ProgramData%\libdtusb.
 *   settings=FILE  file that keeps the unit's flash settings (saved default
 *                  language, user dictionary). Default:
 *                  %LOCALAPPDATA%\libdtusb\dtusb.nv; "none" keeps nothing.
 *   filter=1       output filter on (sounds like a real unit's headphone jack)
 *   greeting=1     speak the power-on announcement when the unit starts
 *   log=FILE       write every call and every reply to FILE
 *   audio=0        no sound; the unit still runs in real time (for tests)
 * Relative paths are relative to the folder dtusb.ini is in.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dtusb.h"
#include "../tools/full_speed.h"

/* bcdDevice of the unit's EZ-USB firmware (DTUEE26.IIC), which is what
 * USBDT_GetFirmwareVersion returns on a real unit */
#define EEPROM_VERSION 0x0206

#define HOST_RING 65536 /* the original DLL's receive ring */
#define DEV_QUEUE 65536 /* replies the unit has sent but nobody has polled */
#define POLL_MAX 16     /* bytes per poll, as the original's bulk read */

#define NBUF 16       /* up to 372 ms of sound queued while the unit speaks */
#define BUFLEN 256    /* 23 ms per buffer at 11025 Hz */
#define QUIET_BUFS 3  /* queued while the unit is quiet, so new speech is not kept waiting */
#define PREROLL_START 3 /* buffers made before the sound device starts on new speech */
#define PREROLL_STEP 2  /* added each time the sound runs dry while the unit speaks */
#define PREROLL_MAX 12  /* must leave room in the queue to go on rendering */
#if PREROLL_MAX >= NBUF
#error "PREROLL_MAX must be less than NBUF"
#endif
#define IDLE_FRAMES (DTUSB_SAMPLE_RATE * 3 / 10)

/* ------------------------------------------------------------------ */
/* State                                                               */

static INIT_ONCE init_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION cs;     /* everything below except the log */
static CRITICAL_SECTION log_cs;

static char dll_dir[MAX_PATH];
static char ini_dir[MAX_PATH];  /* where dtusb.ini was found */
static char firmware_path[MAX_PATH];
static char settings_path[MAX_PATH];
static int opt_filter, opt_greeting, opt_audio;
static FILE *log_file;

static dtusb *unit;             /* the emulated unit; created on first use */
static int unit_failed;
static HANDLE audio_thread, index_thread;
static HANDLE audio_wake, index_wake;
static volatile LONG index_quit;
static volatile LONG flush_audio, reset_req;

static int is_open;             /* the original opens the device when loaded */
static int halted;              /* index polling halted */
static int last_byte = -1;      /* last byte sent by USBDT_WriteByte */
static HWND notify_wnd;
static UINT notify_msg;

/* unit -> host bytes on the device side, with the output sample at which
 * each one was sent, so they reach the host when that audio is heard */
static struct { unsigned char b; unsigned long long pos; } dev_q[DEV_QUEUE];
static unsigned dev_head, dev_len;
static unsigned long long played; /* samples the sound device has finished */

/* host side: polled bytes waiting for USBDT_ReadByte or the window */
static unsigned char ring[HOST_RING];
static unsigned ring_head, ring_len;

/* ------------------------------------------------------------------ */
/* Logging                                                             */

static void log_line(const char *fmt, ...)
{
    if (!log_file) return;
    EnterCriticalSection(&log_cs);
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(log_file, "%02d:%02d:%02d.%03d [%5lu] ", t.wHour, t.wMinute, t.wSecond,
            t.wMilliseconds, GetCurrentThreadId());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(log_file, fmt, ap);
    va_end(ap);
    fputc('\n', log_file);
    fflush(log_file);
    LeaveCriticalSection(&log_cs);
}

/* printable copy of bytes: control and non-ASCII bytes as <xx> */
static const char *escape(const unsigned char *p, size_t n, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < n && o + 8 < cap; i++) {
        if (p[i] >= 0x20 && p[i] < 0x7f) out[o++] = (char)p[i];
        else o += (size_t)sprintf(out + o, "<%02x>", p[i]);
    }
    if (o + 8 >= cap) { strcpy(out + o, "..."); o += 3; }
    out[o] = 0;
    return out;
}

/* ------------------------------------------------------------------ */
/* Configuration                                                       */

static void resolve(const char *in, char *out)
{
    if (!in[0]) { out[0] = 0; return; }
    int absolute = in[0] == '\\' || in[0] == '/' || (in[0] && in[1] == ':');
    if (absolute) snprintf(out, MAX_PATH, "%s", in);
    else snprintf(out, MAX_PATH, "%s\\%s", ini_dir, in);
}

static int file_exists(const char *path)
{
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

static int has_modules(const char *dir)
{
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    snprintf(pattern, sizeof pattern, "%s\\DTU*.BIN", dir);
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    FindClose(h);
    return 1;
}

static BOOL CALLBACK init_globals(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&cs);
    InitializeCriticalSection(&log_cs);

    HMODULE self = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&init_globals, &self);
    GetModuleFileNameA(self, dll_dir, MAX_PATH);
    char *slash = strrchr(dll_dir, '\\');
    if (slash) *slash = 0;

    /* %ProgramData%\libdtusb: settings and modules for a machine-wide install */
    char shared[MAX_PATH] = "", ini[MAX_PATH], v[MAX_PATH];
    if (GetEnvironmentVariableA("ProgramData", v, sizeof v) && v[0])
        snprintf(shared, sizeof shared, "%s\\libdtusb", v);

    snprintf(ini_dir, sizeof ini_dir, "%s", dll_dir);
    snprintf(ini, sizeof ini, "%s\\dtusb.ini", ini_dir);
    if (!file_exists(ini) && shared[0]) {
        char alt[MAX_PATH];
        snprintf(alt, sizeof alt, "%s\\dtusb.ini", shared);
        if (file_exists(alt)) {
            snprintf(ini_dir, sizeof ini_dir, "%s", shared);
            snprintf(ini, sizeof ini, "%s", alt);
        }
    }

    GetPrivateProfileStringA("dtusb", "log", "", v, sizeof v, ini);
    if (v[0]) {
        char p[MAX_PATH];
        resolve(v, p);
        log_file = fopen(p, "a");
    }

    GetPrivateProfileStringA("dtusb", "firmware", "", v, sizeof v, ini);
    if (v[0]) resolve(v, firmware_path);
    else if (GetEnvironmentVariableA("DTUSB_FIRMWARE", v, sizeof v) && v[0])
        snprintf(firmware_path, sizeof firmware_path, "%s", v);
    else if (has_modules(dll_dir) || !shared[0])
        snprintf(firmware_path, sizeof firmware_path, "%s", dll_dir);
    else
        snprintf(firmware_path, sizeof firmware_path, "%s", shared);

    GetPrivateProfileStringA("dtusb", "settings", "", v, sizeof v, ini);
    if (!_stricmp(v, "none")) {
        settings_path[0] = 0;
    } else if (v[0]) {
        resolve(v, settings_path);
    } else if (GetEnvironmentVariableA("LOCALAPPDATA", v, sizeof v) && v[0]) {
        char dir[MAX_PATH];
        snprintf(dir, sizeof dir, "%s\\libdtusb", v);
        CreateDirectoryA(dir, NULL);
        snprintf(settings_path, sizeof settings_path, "%s\\dtusb.nv", dir);
    }

    opt_filter = GetPrivateProfileIntA("dtusb", "filter", 0, ini) != 0;
    opt_greeting = GetPrivateProfileIntA("dtusb", "greeting", 0, ini) != 0;
    opt_audio = GetPrivateProfileIntA("dtusb", "audio", 1, ini) != 0;

    /* which program loaded it: the first thing to know about a screen reader */
    char exe[MAX_PATH] = "?";
    GetModuleFileNameA(NULL, exe, sizeof exe);
    log_line("libdtusb dtusbd (%d-bit) in %s, loaded by %s (process %lu); settings from %s%s; "
             "firmware %s; flash %s; filter %d; greeting %d",
             (int)(sizeof(void *) * 8), dll_dir, exe, GetCurrentProcessId(), ini,
             file_exists(ini) ? "" : " (none)",
             firmware_path, settings_path[0] ? settings_path : "(none)", opt_filter,
             opt_greeting);
    return TRUE;
}

static dtusb *open_unit(int greeting)
{
    dtusb_options o;
    memset(&o, 0, sizeof o);
    o.flags = (greeting ? 0 : DTUSB_SKIP_GREETING) | (opt_filter ? DTUSB_ANALOG_FILTER : 0);
    o.firmware = firmware_path;
    o.settings_file = settings_path[0] ? settings_path : NULL;
    dtusb *d = dtusb_open_ex(&o);
    if (d) log_line("unit started: %s", dtusb_language_name(dtusb_get_language(d)));
    else log_line("cannot start the unit: %s", dtusb_last_error());
    return d;
}

/* ------------------------------------------------------------------ */
/* Queues (called with cs held)                                        */

static void ring_clear(void) { ring_head = ring_len = 0; }

static int ring_pop(void)
{
    if (!ring_len) return -1;
    int b = ring[ring_head];
    ring_head = (ring_head + 1) % HOST_RING;
    ring_len--;
    return b;
}

/* one poll of the unit, like the original's index thread: up to 16 bytes
 * the unit has sent; 0xFF means "no data" on the USB link and is dropped */
static void poll_unit(void)
{
    for (int n = 0; n < POLL_MAX && dev_len && dev_q[dev_head].pos <= played; n++) {
        unsigned char b = dev_q[dev_head].b;
        dev_head = (dev_head + 1) % DEV_QUEUE;
        dev_len--;
        if (b == 0xFF) continue;
        if (ring_len == HOST_RING) ring_pop();
        ring[(ring_head + ring_len) % HOST_RING] = b;
        ring_len++;
    }
}

/* ------------------------------------------------------------------ */
/* Host -> unit                                                        */

static void send_bytes(const void *p, size_t n)
{
    if (!unit || !n) return;
    dtusb_write(unit, p, n);
    SetEvent(audio_wake);
}

/* a reply from the EZ-USB itself, available at once (cs held) */
static void usb_reply(const unsigned char *p, int n)
{
    for (int i = 0; i < n && dev_len < DEV_QUEUE; i++) {
        unsigned k = (dev_head + dev_len) % DEV_QUEUE;
        dev_q[k].b = p[i];
        dev_q[k].pos = 0;
        dev_len++;
    }
}

/* Commands to the EZ-USB on the "immediate" pipe, as its 8051 firmware
 * (DTUEE26.IIC) handles them. Its serial link to the speech processor is not
 * modelled, so the speed changes have nothing to do here. */
static void usb_command(int c)
{
    static const unsigned char version[3] = { 'v', EEPROM_VERSION & 0xFF, EEPROM_VERSION >> 8 };
    switch (c) {
    case 4: log_line("  EZ-USB: link to 57600 baud (not modelled)"); break;
    case 5: log_line("  EZ-USB: link to 19200 baud (not modelled)"); break;
    case 6: /* flush its buffers and send Ctrl-C */
        if (unit) dtusb_stop(unit);
        InterlockedExchange(&flush_audio, 1);
        SetEvent(audio_wake);
        break;
    case 7: /* flush, then pulse the speech processor's reset line */
        if (unit) dtusb_stop(unit);
        InterlockedExchange(&reset_req, 1);
        SetEvent(audio_wake);
        break;
    case 8: /* boot-monitor mode for the next start, link to 57600 */
        send_bytes("\x01\x02" "B", 3);
        break;
    case 9: /* normal mode for the next start, link to 19200 */
        send_bytes("\x01\x02" "N", 3);
        break;
    case 0x16: /* its own version */
        usb_reply(version, 3);
        break;
    default: log_line("  EZ-USB: unknown command %d (ignored)", c); break;
    }
}

/* ------------------------------------------------------------------ */
/* Audio thread: runs the unit in real time against the sound device   */

static void collect_replies(unsigned long long pos)
{
    unsigned char buf[256];
    size_t n;
    while ((n = dtusb_read(unit, buf, sizeof buf)) > 0) {
        if (log_file) {
            char e[1200];
            log_line("unit -> %s", escape(buf, n, e, sizeof e));
        }
        EnterCriticalSection(&cs);
        for (size_t i = 0; i < n; i++) {
            if (dev_len == DEV_QUEUE) break;
            unsigned k = (dev_head + dev_len) % DEV_QUEUE;
            dev_q[k].b = buf[i];
            dev_q[k].pos = pos;
            dev_len++;
        }
        LeaveCriticalSection(&cs);
    }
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
    int have_wave = opt_audio && waveOutOpen(&wo, WAVE_MAPPER, &fmt, (DWORD_PTR)done, 0,
                                             CALLBACK_EVENT) == MMSYSERR_NOERROR;
    if (!have_wave) log_line("no sound output; the unit runs silently");

    /* Most of the time the unit is rendered many times faster than real time,
     * but as speech starts the firmware is busy analysing the text, and the
     * emulator can need nearly as long as the sound lasts, or longer on a
     * slow PC. So new speech is not played until a few buffers are ready
     * (the device is paused meanwhile), and if the sound still runs dry
     * while the unit speaks, more are held back from then on. */
    enum { QUIET, STARTING, SPEAKING } phase = QUIET;
    int preroll = PREROLL_START;

    unsigned long long rendered = 0;
    int idle = IDLE_FRAMES; /* frames rendered since the unit went quiet */
    for (;;) {
        int flushed = 0;
        if (InterlockedExchange(&flush_audio, 0)) flushed = 1;
        if (flushed && have_wave) {
            waveOutReset(wo);
            waveOutRestart(wo); /* in case it was paused for new speech */
        }
        if (InterlockedExchange(&reset_req, 0)) {
            flushed = 1;
            if (have_wave) {
                waveOutReset(wo);
                waveOutRestart(wo);
            }
            log_line("resetting the unit");
            /* bytes written during the reset are lost, as on a real unit */
            EnterCriticalSection(&cs);
            dtusb *old = unit;
            unit = NULL;
            LeaveCriticalSection(&cs);
            dtusb_close(old); /* saves its flash settings */
            dtusb *nu = open_unit(1); /* and the restarted unit reads them */
            EnterCriticalSection(&cs);
            unit = nu;
            LeaveCriticalSection(&cs);
            idle = 0;
        }
        if (!unit) { WaitForSingleObject(audio_wake, 100); continue; }

        /* take back the buffers the device has finished */
        int queued = 0;
        for (int i = 0; i < NBUF; i++) {
            if (!(hdr[i].dwFlags & WHDR_PREPARED)) continue;
            if (!(hdr[i].dwFlags & WHDR_DONE)) { queued++; continue; }
            waveOutUnprepareHeader(wo, &hdr[i], sizeof hdr[i]);
            hdr[i].dwFlags = 0;
            EnterCriticalSection(&cs);
            played += BUFLEN;
            LeaveCriticalSection(&cs);
        }
        if (flushed) phase = QUIET;

        for (int i = 0; i < NBUF; i++) {
            if (hdr[i].dwFlags & WHDR_PREPARED) continue;
            if (flush_audio || reset_req) break; /* stop at once, below */
            int busy = dtusb_busy(unit);
            if (busy) idle = 0;
            else if (idle >= IDLE_FRAMES) break;
            if (!busy && phase != STARTING && queued >= QUIET_BUFS) break;
            dtusb_render(unit, bufs[i], BUFLEN);
            rendered += BUFLEN;
            if (!busy) idle += BUFLEN;
            collect_replies(rendered);
            if (have_wave) {
                int pending = 0; /* buffers the device has not finished */
                for (int j = 0; j < NBUF; j++)
                    if ((hdr[j].dwFlags & WHDR_PREPARED) && !(hdr[j].dwFlags & WHDR_DONE)) pending++;
                if (busy && phase == SPEAKING && !pending) {
                    /* it finished them all before this one was ready: a gap in the speech */
                    if (preroll < PREROLL_MAX) {
                        preroll += PREROLL_STEP;
                        if (preroll > PREROLL_MAX) preroll = PREROLL_MAX;
                        log_line("the sound ran dry while speaking (this PC is slow for the "
                                 "emulator); from now on %d ms are made before speech plays",
                                 preroll * BUFLEN * 1000 / DTUSB_SAMPLE_RATE);
                    } else {
                        log_line("the sound ran dry while speaking");
                    }
                    phase = QUIET; /* so the device is held until it has enough again */
                }
                if (busy && phase == QUIET) {
                    if (pending < preroll) {
                        waveOutPause(wo); /* until enough of the new speech is ready */
                        phase = STARTING;
                    } else {
                        phase = SPEAKING;
                    }
                }
                hdr[i].lpData = (LPSTR)bufs[i];
                hdr[i].dwBufferLength = sizeof bufs[i];
                hdr[i].dwFlags = 0;
                waveOutPrepareHeader(wo, &hdr[i], sizeof hdr[i]);
                waveOutWrite(wo, &hdr[i], sizeof hdr[i]);
                queued++;
                pending++;
                if (phase == STARTING && (pending >= preroll || pending == NBUF || !busy)) {
                    waveOutRestart(wo);
                    phase = busy ? SPEAKING : QUIET;
                } else if (phase == SPEAKING && !busy) {
                    phase = QUIET;
                }
            } else {
                Sleep(BUFLEN * 1000 / DTUSB_SAMPLE_RATE);
                EnterCriticalSection(&cs);
                played = rendered;
                LeaveCriticalSection(&cs);
            }
        }
        if (queued) {
            HANDLE h[2] = { done, audio_wake };
            WaitForMultipleObjects(2, h, FALSE, 100);
        } else if (idle >= IDLE_FRAMES) {
            WaitForSingleObject(audio_wake, 100);
        }
    }
    return 0; /* not reached: the unit runs until the process ends */
}

/* Index thread, started by USBDT_OpenSynth: polls the unit every 20 ms
 * (or when asked) and posts each byte to the registered window. */
static DWORD WINAPI index_main(LPVOID arg)
{
    (void)arg;
    while (!index_quit) {
        WaitForSingleObject(index_wake, 20);
        if (index_quit) break;
        unsigned char out[POLL_MAX];
        int n = 0;
        HWND w;
        UINT m;
        EnterCriticalSection(&cs);
        if (!halted) {
            poll_unit();
            w = notify_wnd;
            m = notify_msg;
            if (w) {
                int b;
                while (n < POLL_MAX && (b = ring_pop()) >= 0) out[n++] = (unsigned char)b;
            }
        } else {
            w = NULL;
            m = 0;
        }
        LeaveCriticalSection(&cs);
        for (int i = 0; i < n; i++) PostMessageA(w, m, out[i], 0);
        Sleep(5);
    }
    return 0;
}

/* Start the emulated unit (the original opens the device when the DLL is
 * loaded; this does it on the first call instead). */
static int ensure_unit(void)
{
    InitOnceExecuteOnce(&init_once, init_globals, NULL, NULL);
    EnterCriticalSection(&cs);
    if (!unit && !unit_failed) {
        unit = open_unit(opt_greeting);
        if (!unit) {
            unit_failed = 1;
        } else {
            /* keep this DLL loaded while its threads run */
            HMODULE self;
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_PIN,
                               (LPCSTR)&ensure_unit, &self);
            audio_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
            index_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
            audio_thread = CreateThread(NULL, 0, audio_main, NULL, 0, NULL);
            SetThreadPriority(audio_thread, THREAD_PRIORITY_HIGHEST);
            is_open = 1;
        }
    }
    int ok = unit != NULL;
    LeaveCriticalSection(&cs);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Exported functions (names and ordinals in dtusbd.def)               */

#define LOG_CALL(...) log_line(__VA_ARGS__)

int __cdecl USBDT_CheckWdmStatus(void)
{
    ensure_unit();
    EnterCriticalSection(&cs);
    int r = is_open;
    LeaveCriticalSection(&cs);
    LOG_CALL("USBDT_CheckWdmStatus() = %d", r);
    return r;
}

int __cdecl USBDT_OpenSynth(void)
{
    if (!ensure_unit()) {
        LOG_CALL("USBDT_OpenSynth() = 0");
        return 0;
    }
    EnterCriticalSection(&cs);
    last_byte = -1;
    ring_clear();
    is_open = 1;
    halted = 1; /* until something is written or ResumeIndexes */
    if (!index_thread) {
        index_quit = 0;
        index_thread = CreateThread(NULL, 0, index_main, NULL, 0, NULL);
        SetThreadPriority(index_thread, THREAD_PRIORITY_BELOW_NORMAL);
    }
    LeaveCriticalSection(&cs);
    LOG_CALL("USBDT_OpenSynth() = 1");
    return 1;
}

int __cdecl USBDT_CloseSynth(void)
{
    LOG_CALL("USBDT_CloseSynth()");
    if (!ensure_unit()) return 0;
    EnterCriticalSection(&cs);
    ring_clear();
    halted = 1;
    last_byte = -1;
    if (is_open) usb_command(6);
    HANDLE t = index_thread;
    index_thread = NULL;
    index_quit = 1;
    notify_wnd = NULL;
    is_open = 0;
    LeaveCriticalSection(&cs);
    if (t) {
        SetEvent(index_wake);
        WaitForSingleObject(t, 5000);
        CloseHandle(t);
    }
    return 1;
}

int __cdecl USBDT_ShutUp(void)
{
    LOG_CALL("USBDT_ShutUp()");
    if (!ensure_unit()) return 0;
    EnterCriticalSection(&cs);
    ring_clear();
    halted = 1;
    last_byte = -1;
    if (is_open) usb_command(6);
    LeaveCriticalSection(&cs);
    return 0;
}

/* Text byte, filtered as the original does: bytes above 0x7E are dropped,
 * and so is a space, period or line feed that repeats the previous byte.
 * Ctrl-C also clears received bytes and halts index polling. */
int __cdecl USBDT_WriteByte(int c)
{
    c &= 0xFF;
    if (!ensure_unit()) return 0;
    EnterCriticalSection(&cs);
    int open = is_open;
    if (open) {
        if (c == 3) {
            halted = 1;
            ring_clear();
            last_byte = -1;
        } else {
            halted = 0;
        }
        int repeat = c == last_byte && (c == '.' || c == ' ' || c == '\n');
        if (c <= 0x7E && !repeat) {
            last_byte = c;
            unsigned char b = (unsigned char)c;
            send_bytes(&b, 1);
        }
    }
    LeaveCriticalSection(&cs);
    if (log_file) {
        unsigned char b = (unsigned char)c;
        char e[16];
        LOG_CALL("USBDT_WriteByte(%s)%s", escape(&b, 1, e, sizeof e), open ? "" : " - not open");
    }
    return open;
}

int __cdecl USBDT_WriteString(const char *s, int len)
{
    if (!ensure_unit()) return 0;
    EnterCriticalSection(&cs);
    int open = is_open;
    if (open) {
        halted = 0;
        last_byte = -1;
        if (s && len > 0) send_bytes(s, (size_t)len);
    }
    LeaveCriticalSection(&cs);
    if (log_file) {
        char e[1200];
        LOG_CALL("USBDT_WriteString(\"%s\", %d)%s",
                 s && len > 0 ? escape((const unsigned char *)s, (size_t)len, e, sizeof e) : "",
                 len, open ? "" : " - not open");
    }
    return open;
}

int __cdecl USBDT_RawWriteByte(int c)
{
    if (!ensure_unit()) return 0;
    EnterCriticalSection(&cs);
    int open = is_open;
    if (open) {
        halted = 0;
        unsigned char b = (unsigned char)c;
        send_bytes(&b, 1);
    }
    LeaveCriticalSection(&cs);
    if (log_file) {
        unsigned char b = (unsigned char)c;
        char e[16];
        LOG_CALL("USBDT_RawWriteByte(%s)%s", escape(&b, 1, e, sizeof e), open ? "" : " - not open");
    }
    return open;
}

int __cdecl USBDT_RawWriteByteImmediate(int c)
{
    LOG_CALL("USBDT_RawWriteByteImmediate(%d)", c & 0xFF);
    if (!ensure_unit()) return 0;
    EnterCriticalSection(&cs);
    int open = is_open;
    if (open) usb_command(c & 0xFF);
    LeaveCriticalSection(&cs);
    return open;
}

int __cdecl USBDT_SelectLanguage(int lang)
{
    LOG_CALL("USBDT_SelectLanguage(%d)", lang);
    if (lang < 0 || lang > 5) return 0;
    USBDT_WriteByte(3);
    Sleep(5);
    USBDT_WriteByte(1);
    USBDT_WriteByte('l');
    USBDT_WriteByte('0' + lang);
    return 1;
}

int __cdecl USBDT_PauseSpeech(void)
{
    LOG_CALL("USBDT_PauseSpeech()");
    return USBDT_RawWriteByte(0x0E);
}

int __cdecl USBDT_ResumeSpeech(void)
{
    LOG_CALL("USBDT_ResumeSpeech()");
    return USBDT_RawWriteByte(0x0F);
}

int __cdecl USBDT_ReadByte(void)
{
    if (!ensure_unit()) return -1;
    EnterCriticalSection(&cs);
    int r = -1;
    if (is_open) {
        SetEvent(index_wake);
        r = ring_pop();
    }
    LeaveCriticalSection(&cs);
    if (r >= 0 && log_file) {
        unsigned char b = (unsigned char)r;
        char e[16];
        LOG_CALL("USBDT_ReadByte() = %s", escape(&b, 1, e, sizeof e));
    }
    return r;
}

int __cdecl USBDT_DisableReadByte(void)
{
    LOG_CALL("USBDT_DisableReadByte()");
    return 0;
}

int __cdecl USBDT_HaltIndexes(int clear)
{
    LOG_CALL("USBDT_HaltIndexes(%d)", clear);
    ensure_unit();
    EnterCriticalSection(&cs);
    halted = 1;
    if (clear) ring_clear();
    LeaveCriticalSection(&cs);
    return 0;
}

int __cdecl USBDT_ResumeIndexes(int clear)
{
    LOG_CALL("USBDT_ResumeIndexes(%d)", clear);
    ensure_unit();
    EnterCriticalSection(&cs);
    if (clear) ring_clear();
    halted = 0;
    LeaveCriticalSection(&cs);
    return 0;
}

int __cdecl USBDT_RegisterWindowIndexes(HWND wnd, UINT msg)
{
    LOG_CALL("USBDT_RegisterWindowIndexes(%p, 0x%x)", (void *)wnd, msg);
    ensure_unit();
    EnterCriticalSection(&cs);
    notify_wnd = wnd;
    notify_msg = msg;
    LeaveCriticalSection(&cs);
    return 1;
}

int __cdecl USBDT_ForceIndexRead(void)
{
    if (ensure_unit()) SetEvent(index_wake);
    return 1;
}

int __cdecl USBDT_GetFirmwareVersion(void)
{
    ensure_unit();
    EnterCriticalSection(&cs);
    int r = is_open ? EEPROM_VERSION : -1;
    LeaveCriticalSection(&cs);
    LOG_CALL("USBDT_GetFirmwareVersion() = 0x%x", r);
    return r;
}

int __cdecl USBDT_ReadyCheck(void)
{
    ensure_unit();
    EnterCriticalSection(&cs);
    int r = is_open;
    LeaveCriticalSection(&cs);
    LOG_CALL("USBDT_ReadyCheck() = %d", r);
    return r;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(inst);
    return TRUE;
}
