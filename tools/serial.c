/*
 * serial.c - the emulated DECtalk USB's serial mode, on a port (Windows)
 *
 * See serial.h. What the unit's 8051 does with the bytes from the port, as
 * its firmware (DTUEE26.IIC) does it; see docs/HARDWARE.md, "Serial mode":
 *   Ctrl-C     stop speech, drop replies not yet sent, reply XON (11) and 01
 *   Ctrl-E     reply 10 'H' 'B' 'L'
 *   XON/XOFF   resume/pause the unit's replies
 *   Ctrl-P     ignore it and the next three bytes
 *   Ctrl-X Ctrl-Y  command mode: each byte is a command for the EZ-USB
 *   a space or period that repeats the byte before it is dropped
 * Everything else goes to the speech processor.
 */
#include "live.h"
#include "serial.h"
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RING 512      /* the 8051's buffer for the unit's replies */
#define SWALLOW_MS 40 /* how long the 8051 waits for each byte after Ctrl-P */

static HANDLE port = INVALID_HANDLE_VALUE, quit_event, ring_event, reader, replier;
static int verbose;
static char port_name[64];
static char error[256];
static int cs_ready;
/* the 8051 reads nothing from the port before this (GetTickCount64) */
static volatile ULONGLONG hold_until;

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

void serial_set_verbose(int on) { verbose = on; }
const char *serial_error(void) { return error; }

/* ------------------------------------------------------------------ */
/* Ports                                                               */

static int compare_ports(const void *a, const void *b)
{
    const char *x = (const char *)a, *y = (const char *)b;
    /* COM2 before COM10: by the letters, then by the number */
    size_t i = 0;
    while (x[i] && y[i] && !isdigit((unsigned char)x[i]) && toupper((unsigned char)x[i]) == toupper((unsigned char)y[i])) i++;
    if (isdigit((unsigned char)x[i]) && isdigit((unsigned char)y[i])) return atoi(x + i) - atoi(y + i);
    return _stricmp(x, y);
}

int serial_ports(char names[][64], int max)
{
    HKEY key;
    int n = 0;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &key)) return 0;
    for (DWORD i = 0; n < max; i++) {
        char dev[256], val[64];
        DWORD dl = sizeof dev, vl = sizeof val - 1, type;
        LONG r = RegEnumValueA(key, i, dev, &dl, NULL, &type, (BYTE *)val, &vl);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r || type != REG_SZ) continue;
        val[vl] = 0;
        snprintf(names[n++], 64, "%s", val);
    }
    RegCloseKey(key);
    qsort(names, (size_t)n, sizeof names[0], compare_ports);
    return n;
}

/* com0com pairs CNCAn with CNCBn. Windows lists both in
 * HKLM\HARDWARE\DEVICEMAP\SERIALCOMM as \Device\com0com1n and
 * \Device\com0com2n, each with its port name. */
int serial_peer(const char *name, char *out, size_t cap)
{
    HKEY key;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &key)) return 0;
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

/* the 8051 as it starts: its modes and buffer afresh */
static void reset_state(void)
{
    ring_clear();
    xoff = 0;
    mode = MODE_NORMAL;
    ctrl_x = 0;
    prev = 0xFF;
    swallow = 0;
}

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

/* reads the port and hands what comes to the 8051's handling */
static DWORD WINAPI reader_main(LPVOID arg)
{
    (void)arg;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    static unsigned char buf[4096];
    int failures = 0;
    while (WaitForSingleObject(quit_event, 0) != WAIT_OBJECT_0) {
        /* the 8051 starting up reads nothing; the port keeps what comes */
        ULONGLONG now = GetTickCount64(), until = hold_until;
        if (now < until) {
            WaitForSingleObject(quit_event, (DWORD)(until - now));
            continue;
        }
        DWORD n = 0;
        ResetEvent(ov.hEvent);
        if (!ReadFile(port, buf, sizeof buf, &n, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) {
                if (++failures == 1) live_log("reading %s failed (error %lu)", port_name, GetLastError());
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
    CloseHandle(ov.hEvent);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Opening and closing                                                 */

static HANDLE open_port(const char *name)
{
    char path[MAX_PATH];
    if (!strncmp(name, "\\\\", 2)) snprintf(path, sizeof path, "%s", name);
    else snprintf(path, sizeof path, "\\\\.\\%s", name);
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
            snprintf(error, sizeof error, "There is no port %s.", name);
        else if (e == ERROR_ACCESS_DENIED)
            snprintf(error, sizeof error, "%s is in use by another program.", name);
        else
            snprintf(error, sizeof error, "%s cannot be opened (error %lu).", name, e);
        return INVALID_HANDLE_VALUE;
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

int serial_open(const char *name)
{
    serial_close();
    if (!cs_ready) {
        InitializeCriticalSection(&cs);
        quit_event = CreateEventA(NULL, TRUE, FALSE, NULL);
        ring_event = CreateEventA(NULL, FALSE, FALSE, NULL);
        cs_ready = 1;
    }
    HANDLE h = open_port(name);
    if (h == INVALID_HANDLE_VALUE) return 0;
    snprintf(port_name, sizeof port_name, "%s", name);
    EnterCriticalSection(&cs);
    reset_state();
    LeaveCriticalSection(&cs);
    port = h;
    ResetEvent(quit_event);
    reader = CreateThread(NULL, 0, reader_main, NULL, 0, NULL);
    replier = CreateThread(NULL, 0, reply_main, NULL, 0, NULL);
    return 1;
}

void serial_close(void)
{
    if (port == INVALID_HANDLE_VALUE) return;
    SetEvent(quit_event);
    HANDLE t[2] = { reader, replier };
    WaitForMultipleObjects(2, t, TRUE, 5000);
    CloseHandle(reader);
    CloseHandle(replier);
    reader = replier = NULL;
    CloseHandle(port);
    port = INVALID_HANDLE_VALUE;
}

/* the 8051's start in serial mode, on a thread of its own */
static DWORD WINAPI power_on_main(LPVOID arg)
{
    Sleep(500);
    if (arg) live_write("R S 232 mode. \x0b", 15);
    return 0;
}

void serial_power_on(int announce)
{
    if (cs_ready) {
        EnterCriticalSection(&cs);
        reset_state();
        LeaveCriticalSection(&cs);
    }
    hold_until = GetTickCount64() + 800;
    HANDLE t = CreateThread(NULL, 0, power_on_main, (LPVOID)(intptr_t)announce, 0, NULL);
    if (t) CloseHandle(t);
}
