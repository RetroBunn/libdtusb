/*
 * dtcom - the emulated DECtalk USB on a serial port
 *
 *   dtcom COM9        answer on COM9; the program that speaks opens COM8
 *   dtcom -v COM9     the same, showing the traffic both ways
 *
 * A real DECtalk USB in serial mode is a DECtalk on an RS-232 port (9600
 * baud, 8N1). dtcom stands in for it on one end of a virtual null-modem
 * cable, such as a com0com pair: programs that speak through a DECtalk USB
 * or DECtalk Express on a serial port open the other end. The unit's voice
 * plays on the sound card, and its replies (index marks, version answers)
 * go back over the port when the audio they belong to is heard.
 *
 * Between the port and the speech processor sits the unit's EZ-USB chip,
 * whose 8051 firmware (DTUEE26.IIC) handles some bytes itself in serial
 * mode. dtcom does what that firmware does; see docs/HARDWARE.md, "Serial
 * mode". In short:
 *   Ctrl-C     stop speech, drop replies not yet sent, reply XON (11) and 01
 *   Ctrl-E     reply 10 'H' 'B' 'L'
 *   XON/XOFF   resume/pause the unit's replies
 *   Ctrl-P     ignore it and the next three bytes
 *   Ctrl-X Ctrl-Y  command mode: each byte is a command for the EZ-USB
 *   a space or period that repeats the byte before it is dropped
 * Everything else goes to the speech processor.
 *
 * Windows only.
 */
#include "live.h"
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RING 512 /* the 8051's buffer for the unit's replies */
#define SWALLOW_MS 40 /* how long the 8051 waits for each byte after Ctrl-P */

static HANDLE port, quit_event, ring_event, main_done;
static int verbose;

/* cs guards everything below */
static CRITICAL_SECTION cs;
static unsigned char ring[RING];
static unsigned ring_head, ring_len;
static int xoff;              /* the program sent XOFF */
static enum { MODE_NORMAL, MODE_COMMAND, MODE_PASSTHROUGH } mode = MODE_NORMAL;
static int ctrl_x;            /* Ctrl-X seen; Ctrl-Y next enters command mode */
static int prev = 0xFF;       /* last byte sent on, for the repeat filter */
static int swallow;           /* bytes still to ignore after Ctrl-P */
static ULONGLONG swallow_until;

static void usage(void)
{
    fprintf(stderr,
        "usage: dtcom [options] PORT\n"
        "  PORT                 the port to answer on, such as COM9 or CNCB0. The\n"
        "                       program that speaks opens the other end of the pair.\n"
        "  -f, --firmware PATH  speech module image, or a directory of them\n"
        "                       (default: $DTUSB_FIRMWARE, else the current directory\n"
        "                       if it holds DTU*.BIN modules, else the program's)\n"
        "  -l, --language LANG  start in us, uk, cs (Castilian), la (Latin American),\n"
        "                       fr or de; default is the unit's saved default\n"
        "  -s, --settings FILE  keep the unit's flash settings (saved default\n"
        "                       language, user dictionary) in FILE; default\n"
        "                       %%LOCALAPPDATA%%\\libdtusb\\dtusb.nv, \"none\" keeps nothing\n"
        "  -q, --quiet          no power-on announcements\n"
        "  -a, --analog         sound like a real unit's headphone jack (measured)\n"
        "  -o, --output FILE    write the audio to a WAV file instead of playing it\n"
        "  -n, --no-sound       no sound at all (the unit still runs in real time)\n"
        "  -v, --verbose        show the traffic in both directions\n"
        "Stop with Ctrl+C.\n");
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */

static int has_modules(const char *dir)
{
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    snprintf(pattern, sizeof pattern, "%s%sDTU*.BIN", dir, dir[0] ? "\\" : "");
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    FindClose(h);
    return 1;
}

/* as dtsay: $DTUSB_FIRMWARE, else the current directory if it holds
 * modules, else the program's directory */
static const char *default_firmware(void)
{
    static char buf[MAX_PATH];
    if (GetEnvironmentVariableA("DTUSB_FIRMWARE", buf, sizeof buf) && buf[0]) return buf;
    if (has_modules("")) return ".";
    GetModuleFileNameA(NULL, buf, sizeof buf);
    char *slash = strrchr(buf, '\\');
    if (slash) *slash = 0;
    return has_modules(buf) ? buf : ".";
}

/* as the drop-in DLL: %LOCALAPPDATA%\libdtusb\dtusb.nv */
static const char *default_settings(void)
{
    static char path[MAX_PATH + 32];
    char v[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", v, sizeof v);
    if (!n || n >= sizeof v) return NULL;
    snprintf(path, sizeof path, "%s\\libdtusb", v);
    CreateDirectoryA(path, NULL);
    snprintf(path, sizeof path, "%s\\libdtusb\\dtusb.nv", v);
    return path;
}

static dtusb_language parse_language(const char *s)
{
    static const char *const codes[] = { "us", "uk", "cs", "la", "fr", "de" };
    for (int i = 0; i < 6; i++)
        if (!_stricmp(s, codes[i])) return (dtusb_language)(i + 1);
    return DTUSB_LANG_UNKNOWN;
}

/* com0com pairs CNCAn with CNCBn. Windows lists both in
 * HKLM\HARDWARE\DEVICEMAP\SERIALCOMM as \Device\com0com1n and
 * \Device\com0com2n, each with its port name. Finds the name of the other
 * end of the pair `name` is on, if it is a com0com port. */
static int peer_port(const char *name, char *out, size_t cap)
{
    HKEY key;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &key))
        return 0;
    const char *prefix = "\\Device\\com0com";
    size_t plen = strlen(prefix);
    char dev[256], val[256], own[256] = "", peer[256] = "";
    /* CNCAn / CNCBn given directly */
    if (!_strnicmp(name, "CNCA", 4) || !_strnicmp(name, "CNCB", 4))
        snprintf(own, sizeof own, "%s%c%s", prefix, toupper((unsigned char)name[3]) == 'A' ? '1' : '2', name + 4);
    for (DWORD i = 0; !own[0]; i++) {
        DWORD dl = sizeof dev, vl = sizeof val - 1, type;
        LONG r = RegEnumValueA(key, i, dev, &dl, NULL, &type, (BYTE *)val, &vl);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r || type != REG_SZ) continue;
        val[vl] = 0;
        if (!_stricmp(val, name)) snprintf(own, sizeof own, "%s", dev);
    }
    int found = 0;
    if (!_strnicmp(own, prefix, plen) && (own[plen] == '1' || own[plen] == '2')) {
        snprintf(peer, sizeof peer, "%s%c%s", prefix, own[plen] == '1' ? '2' : '1', own + plen + 1);
        for (DWORD i = 0; !found; i++) {
            DWORD dl = sizeof dev, vl = sizeof val - 1, type;
            LONG r = RegEnumValueA(key, i, dev, &dl, NULL, &type, (BYTE *)val, &vl);
            if (r == ERROR_NO_MORE_ITEMS) break;
            if (r || type != REG_SZ) continue;
            val[vl] = 0;
            if (!_stricmp(dev, peer)) { snprintf(out, cap, "%s", val); found = 1; }
        }
        if (!found) { /* no COM name: use its com0com one */
            snprintf(out, cap, "CNC%c%s", own[plen] == '1' ? 'B' : 'A', own + plen + 1);
            found = 1;
        }
    }
    RegCloseKey(key);
    return found;
}

/* ------------------------------------------------------------------ */
/* The 8051's reply buffer (cs held)                                    */

static void ring_push(unsigned char b)
{
    if (ring_len == RING) return;
    ring[(ring_head + ring_len++) % RING] = b;
}

static void ring_clear(void) { ring_head = ring_len = 0; }

/* Ctrl-C as the 8051 handles it in normal mode: on to the unit, flush, and
 * XON and 01 back to the program. In command mode (command 6), no reply. */
static void stop_speech(int reply)
{
    live_stop();
    ring_clear();
    prev = 0xFF;
    if (reply) {
        ring_push(0x11);
        ring_push(0x01);
    }
    SetEvent(ring_event);
}

/* ------------------------------------------------------------------ */
/* Program -> unit                                                     */

/* a command in command mode (after Ctrl-X Ctrl-Y), as the 8051's switch at
 * 0x06B2 */
static void command(unsigned char b)
{
    switch (b) {
    case 0x04: case 0x05: /* link speed: not modelled */
        if (verbose) live_log("  command %d: link speed (not modelled)", b);
        break;
    case 0x06: stop_speech(0); break;
    case 0x07: /* flush, and pulse the speech processor's reset line */
        ring_clear();
        prev = 0xFF;
        live_reset();
        break;
    case 0x08: ring_clear(); prev = 0xFF; live_write("\x01\x02" "B", 3); break;
    case 0x09: ring_clear(); prev = 0xFF; live_write("\x01\x02" "N", 3); break;
    case 0x0E: /* raw pass-through until the unit sends 'f' */
        mode = MODE_PASSTHROUGH;
        break;
    case 0x0F: mode = MODE_NORMAL; break;
    case 0x16: /* the EZ-USB firmware version, 0x0206 */
        ring_push('v');
        ring_push(0x06);
        ring_push(0x02);
        SetEvent(ring_event);
        break;
    default:
        if (verbose) live_log("  command %02X: none (ignored)", b);
        break;
    }
}

/* bytes from the program that speaks, as the 8051 handles them */
static void from_program(const unsigned char *p, DWORD n)
{
    if (verbose) {
        char e[17000];
        live_log("program -> %s", live_escape(p, n, e, sizeof e));
    }
    unsigned char out[4096];
    size_t o = 0;
    EnterCriticalSection(&cs);
    for (DWORD i = 0; i < n; i++) {
        unsigned char b = p[i];
        if (mode == MODE_PASSTHROUGH) { out[o++] = b; continue; }
        /* anything not on its way to the unit yet goes first, in order */
        if (o) { live_write(out, o); o = 0; }
        if (mode == MODE_COMMAND) { command(b); continue; }
        if (swallow) {
            ULONGLONG now = GetTickCount64();
            if (now <= swallow_until) {
                swallow--;
                swallow_until = now + SWALLOW_MS;
                continue;
            }
            swallow = 0;
        }
        if (b == 0x18) { ctrl_x = 1; continue; }
        if (ctrl_x) {
            ctrl_x = 0;
            if (b == 0x19) { mode = MODE_COMMAND; continue; }
        }
        switch (b) {
        case 0x10:
            swallow = 3;
            swallow_until = GetTickCount64() + SWALLOW_MS;
            break;
        case 0x03: stop_speech(1); break;
        case 0x05:
            ring_push(0x10); ring_push('H'); ring_push('B'); ring_push('L');
            SetEvent(ring_event);
            break;
        case 0x11: case 0x13:
            xoff = b == 0x13;
            SetEvent(ring_event);
            break;
        default:
            if (b == prev && (b == ' ' || b == '.')) break;
            out[o++] = b;
            prev = b;
            break;
        }
        if (o) { live_write(out, o); o = 0; }
    }
    if (o) live_write(out, o);
    LeaveCriticalSection(&cs);
}

/* ------------------------------------------------------------------ */
/* Unit -> program                                                     */

static int write_port(const unsigned char *p, DWORD n, OVERLAPPED *ov)
{
    DWORD done = 0;
    ResetEvent(ov->hEvent);
    if (!WriteFile(port, p, n, &done, ov)) {
        if (GetLastError() != ERROR_IO_PENDING) return 0;
        /* the write timeout set on the port bounds this */
        if (!GetOverlappedResult(port, ov, &done, TRUE)) return 0;
    }
    return done == n;
}

/* moves replies whose audio has been heard into the 8051's buffer, and
 * sends that on unless the program has sent XOFF */
static DWORD WINAPI reply_main(LPVOID arg)
{
    (void)arg;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE h[3] = { quit_event, live_event, ring_event };
    while (WaitForMultipleObjects(3, h, FALSE, 50) != WAIT_OBJECT_0) {
        unsigned char out[RING], in[RING];
        DWORD n = 0;
        EnterCriticalSection(&cs);
        size_t got = live_read(in, ring_len < RING - 1 ? RING - 1 - ring_len : 0);
        for (size_t i = 0; i < got; i++) ring_push(in[i]);
        if (!xoff) {
            while (ring_len) {
                unsigned char b = ring[ring_head];
                ring_head = (ring_head + 1) % RING;
                ring_len--;
                out[n++] = b;
                /* the pass-through ends with the unit's 'f' */
                if (mode == MODE_PASSTHROUGH && b == 'f') mode = MODE_COMMAND;
            }
        }
        LeaveCriticalSection(&cs);
        if (!n) continue;
        if (verbose) {
            char e[2100];
            live_log("unit -> %s", live_escape(out, n, e, sizeof e));
        }
        if (!write_port(out, n, &ov) && verbose) live_log("(the program did not take the reply)");
    }
    CloseHandle(ov.hEvent);
    return 0;
}

/* ------------------------------------------------------------------ */
/* The port                                                            */

static HANDLE open_port(const char *name)
{
    char path[MAX_PATH];
    if (!strncmp(name, "\\\\", 2)) snprintf(path, sizeof path, "%s", name);
    else snprintf(path, sizeof path, "\\\\.\\%s", name);
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
            fprintf(stderr, "dtcom: there is no port %s\n", name);
        else if (e == ERROR_ACCESS_DENIED)
            fprintf(stderr, "dtcom: %s is in use by another program\n", name);
        else
            fprintf(stderr, "dtcom: cannot open %s (error %lu)\n", name, e);
        return NULL;
    }
    /* the unit's serial port: 9600 baud, 8N1. It holds RTS and DTR on; its
     * own flow control is XON/XOFF from the program, handled above. (A
     * com0com pair passes data at any speed unless told to emulate the
     * baud rate.) */
    DCB dcb;
    memset(&dcb, 0, sizeof dcb);
    dcb.DCBlength = sizeof dcb;
    GetCommState(h, &dcb);
    dcb.BaudRate = CBR_9600;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fNull = FALSE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    dcb.fAbortOnError = FALSE;
    SetCommState(h, &dcb);
    /* reads return as soon as anything arrives (or after a second);
     * a reply nobody reads is given up after half a second */
    COMMTIMEOUTS t;
    memset(&t, 0, sizeof t);
    t.ReadIntervalTimeout = MAXDWORD;
    t.ReadTotalTimeoutMultiplier = MAXDWORD;
    t.ReadTotalTimeoutConstant = 1000;
    t.WriteTotalTimeoutConstant = 500;
    SetCommTimeouts(h, &t);
    PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR);
    return h;
}

static BOOL WINAPI on_console(DWORD type)
{
    SetEvent(quit_event);
    /* closing the window ends the process when this returns: finish first */
    if (type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT || type == CTRL_SHUTDOWN_EVENT)
        WaitForSingleObject(main_done, 4000);
    return TRUE;
}

int main(int argc, char **argv)
{
    live_options lo;
    memset(&lo, 0, sizeof lo);
    lo.greeting = 1;
    lo.sound = 1;
    const char *name = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if ((!strcmp(a, "-f") || !strcmp(a, "--firmware")) && i + 1 < argc) lo.firmware = argv[++i];
        else if ((!strcmp(a, "-s") || !strcmp(a, "--settings")) && i + 1 < argc) lo.settings = argv[++i];
        else if ((!strcmp(a, "-o") || !strcmp(a, "--output")) && i + 1 < argc) lo.wav = argv[++i];
        else if ((!strcmp(a, "-l") || !strcmp(a, "--language")) && i + 1 < argc) {
            lo.language = parse_language(argv[++i]);
            if (!lo.language) { fprintf(stderr, "dtcom: unknown language %s (use us, uk, cs, la, fr, de)\n", argv[i]); return 2; }
        }
        else if (!strcmp(a, "-q") || !strcmp(a, "--quiet")) lo.greeting = 0;
        else if (!strcmp(a, "-a") || !strcmp(a, "--analog")) lo.analog = 1;
        else if (!strcmp(a, "-n") || !strcmp(a, "--no-sound")) lo.sound = 0;
        else if (!strcmp(a, "-v") || !strcmp(a, "--verbose")) verbose = lo.verbose = 1;
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return 0; }
        else if (a[0] == '-' && a[1]) { fprintf(stderr, "dtcom: unknown option %s\n", a); usage(); return 2; }
        else if (!name) name = a;
        else { fprintf(stderr, "dtcom: only one port, please\n"); return 2; }
    }
    if (!name) { usage(); return 2; }
    if (!lo.firmware) lo.firmware = default_firmware();
    if (!lo.settings) lo.settings = default_settings();
    else if (!_stricmp(lo.settings, "none")) lo.settings = NULL;

    if (!live_init(&lo)) { perror(lo.wav); return 1; }
    port = open_port(name);
    if (!port) return 1;
    if (!live_power(1)) {
        fprintf(stderr, "dtcom: %s\n", dtusb_last_error());
        CloseHandle(port);
        return 1;
    }

    char peer[256];
    fprintf(stderr, "dtcom: DECtalk USB (%s) on %s", dtusb_language_name(live_language()), name);
    if (peer_port(name, peer, sizeof peer)) fprintf(stderr, "; the program that speaks should use %s", peer);
    fprintf(stderr, ". Ctrl+C stops.\n");
    if (verbose)
        fprintf(stderr, "dtcom: firmware %s; flash settings %s\n", lo.firmware, lo.settings ? lo.settings : "(none)");

    InitializeCriticalSection(&cs);
    quit_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    ring_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    main_done = CreateEventA(NULL, TRUE, FALSE, NULL);
    SetConsoleCtrlHandler(on_console, TRUE);
    HANDLE replier = CreateThread(NULL, 0, reply_main, NULL, 0, NULL);

    /* In serial mode the 8051 announces the mode half a second after it
     * starts, and does not read the port for 0.3 s after that. */
    if (lo.greeting && WaitForSingleObject(quit_event, 500) != WAIT_OBJECT_0) {
        live_write("R S 232 mode. \x0b", 15);
        WaitForSingleObject(quit_event, 300);
    }

    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    static unsigned char buf[4096];
    int failures = 0;
    while (WaitForSingleObject(quit_event, 0) != WAIT_OBJECT_0) {
        DWORD n = 0;
        ResetEvent(ov.hEvent);
        if (!ReadFile(port, buf, sizeof buf, &n, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) {
                if (++failures == 1) fprintf(stderr, "dtcom: reading %s failed (error %lu)\n", name, GetLastError());
                WaitForSingleObject(quit_event, 200);
                continue;
            }
            HANDLE h[2] = { ov.hEvent, quit_event };
            if (WaitForMultipleObjects(2, h, FALSE, INFINITE) != WAIT_OBJECT_0) {
                CancelIo(port);
                GetOverlappedResult(port, &ov, &n, TRUE);
                break;
            }
            if (!GetOverlappedResult(port, &ov, &n, FALSE)) continue;
        }
        failures = 0;
        if (n) from_program(buf, n);
    }

    WaitForSingleObject(replier, 5000);
    live_shutdown(); /* saves the flash settings */
    CloseHandle(port);
    fprintf(stderr, "dtcom: stopped\n");
    SetEvent(main_done);
    return 0;
}
