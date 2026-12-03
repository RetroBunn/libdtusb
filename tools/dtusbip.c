/*
 * dtusbip - the emulated DECtalk USB as a USB device, over USB/IP
 *
 *   dtusbip           serve it on 127.0.0.1, USB/IP port 3240
 *   dtusbip -v        the same, showing every transfer
 *
 * then, with a USB/IP client such as usbip-win2:
 *
 *   usbip attach -r 127.0.0.1 -b 1-1
 *
 * Windows then sees a DECtalk USB plugged in, and Access Solutions' own
 * driver (dtusb.sys) and DLLs (dtusbd.dll, dtusbd64.dll) drive it as they
 * would the real unit. The real unit is switched on and off with its
 * volume wheel (turned all the way down, it clicks off), not by plugging
 * it in. So here the unit is switched on when dtusbip starts and off when
 * it stops; attaching and detaching only plug it in and out, and it keeps
 * running in between.
 *
 * The device behaves as the unit's EZ-USB chip does with its firmware
 * (DTUEE26.IIC): the same descriptors, the frameworks code's answers to
 * control requests, and on the endpoints what TD_Poll does in USB mode
 * (see docs/HARDWARE.md, "USB mode"):
 *   EP2 OUT  text for the speech processor; the next 64-byte packet is
 *            taken once the previous one has gone down the 19200-baud link
 *   EP4 OUT  commands for the EZ-USB: 4 5 6 7 8 9 16
 *   EP6 OUT  a request: 03 for up to 16 bytes the unit has sent, 02 for a
 *            port pin; each arms one EP6 IN packet
 *   EP6 IN   that packet
 *   EP4 IN   in the descriptor, but never enabled: never answers
 *
 * Windows only.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include "live.h"
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define USBIP_VERSION 0x0111
#define OP_REQ_DEVLIST 0x8005
#define OP_REP_DEVLIST 0x0005
#define OP_REQ_IMPORT 0x8003
#define OP_REP_IMPORT 0x0003
#define CMD_SUBMIT 1
#define CMD_UNLINK 2
#define RET_SUBMIT 3
#define RET_UNLINK 4
#define DIR_OUT 0
#define DIR_IN 1
#define E_PIPE 32       /* stall */
#define E_OVERFLOW 75   /* babble */
#define E_CONNRESET 104 /* unlinked */

#define BUSID "1-1"
#define RING 512   /* the 8051's buffer for the unit's replies */
#define PACKET 64  /* wMaxPacketSize of every endpoint */
/* bytes the 19200-baud link sends in the time of one buffer of sound (256
 * samples, 23 ms): the emulated unit only shows how far its link has got
 * after each buffer it renders */
#define LINK_SLACK 44

/* ------------------------------------------------------------------ */
/* Descriptors, as in DTUEE26.IIC                                      */

static const unsigned char device_desc[18] = {
    0x12, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x40, /* USB 1.00, class in interface, EP0 64 */
    0xD0, 0x0D, 0x01, 0x20, 0x06, 0x02,             /* VID 0DD0, PID 2001, bcdDevice 0206 */
    0x01, 0x02, 0x00, 0x01                          /* strings 1, 2, no serial; 1 configuration */
};

static const unsigned char config_desc[53] = {
    0x09, 0x02, 0x35, 0x00, 0x01, 0x01, 0x00, 0xA0, 0xC8, /* bus powered, remote wakeup, 400 mA */
    0x09, 0x04, 0x00, 0x00, 0x05, 0xFF, 0x00, 0x00, 0x00, /* interface 0: 5 endpoints, vendor class */
    0x07, 0x05, 0x02, 0x03, 0x40, 0x00, 0x01,             /* EP2 OUT, interrupt, 64, 1 ms */
    0x07, 0x05, 0x04, 0x03, 0x40, 0x00, 0x01,             /* EP4 OUT */
    0x07, 0x05, 0x06, 0x03, 0x40, 0x00, 0x01,             /* EP6 OUT */
    0x07, 0x05, 0x86, 0x03, 0x40, 0x00, 0x01,             /* EP6 IN */
    0x07, 0x05, 0x84, 0x03, 0x40, 0x00, 0x01,             /* EP4 IN */
};

static const char *const strings[] = { NULL, "Access Solutions", "DECtalk USB" };

/* ------------------------------------------------------------------ */
/* State                                                               */

typedef struct urb {
    struct urb *next;
    uint32_t seqnum, ep, dir, length, npackets;
    unsigned char setup[8];
    unsigned char *data; /* OUT data */
    uint32_t done;       /* OUT bytes taken so far */
} urb;

static int verbose;
static HANDLE quit_event;
static SOCKET listener = INVALID_SOCKET;

/* dev guards everything below */
static CRITICAL_SECTION dev;
static SOCKET client = INVALID_SOCKET; /* the attached client, if any */
static urb *ep2_q, *ep6out_q, *ep6in_q, *idle_q;
static unsigned char in6[2][16];       /* EP6 IN, double-buffered (USBPAIR) */
static int in6_len[2], in6_count;
static unsigned char last_req;         /* OUT6BUF[0] as last written */
static unsigned char ring[RING];
static unsigned ring_head, ring_len;
static unsigned char configuration, alt_setting;
static int remote_wakeup;
static int halted[16][2];

static void usage(void)
{
    fprintf(stderr,
        "usage: dtusbip [options]\n"
        "Serves the emulated DECtalk USB over USB/IP. Attach it with a USB/IP client:\n"
        "  usbip attach -r 127.0.0.1 -b " BUSID "\n"
        "  -f, --firmware PATH  speech module image, or a directory of them\n"
        "                       (default: $DTUSB_FIRMWARE, else the current directory\n"
        "                       if it holds DTU*.BIN modules, else the program's)\n"
        "  -s, --settings FILE  keep the unit's flash settings (saved default\n"
        "                       language, user dictionary) in FILE; default\n"
        "                       %%LOCALAPPDATA%%\\libdtusb\\dtusb.nv, \"none\" keeps nothing\n"
        "  -l, --language LANG  start in us, uk, cs, la, fr or de instead of the\n"
        "                       unit's saved default\n"
        "  -q, --quiet          no \"DECtalk U S B ready\" when the unit is switched on\n"
        "                       (when dtusbip starts)\n"
        "  -a, --analog         sound like a real unit's headphone jack (measured)\n"
        "  -o, --output FILE    write the audio to a WAV file instead of playing it\n"
        "  -n, --no-sound       no sound at all (the unit still runs in real time)\n"
        "  -p, --port N         TCP port (default 3240, the USB/IP port)\n"
        "      --listen ADDR    address to listen on (default 127.0.0.1, this\n"
        "                       computer only)\n"
        "  -v, --verbose        show every transfer\n"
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

static void put32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v;
}
static void put16(unsigned char *p, unsigned v) { p[0] = (unsigned char)(v >> 8); p[1] = (unsigned char)v; }
static uint32_t get32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int recv_all(SOCKET s, void *buf, int n)
{
    char *p = (char *)buf;
    while (n > 0) {
        int r = recv(s, p, n, 0);
        if (r <= 0) return 0;
        p += r;
        n -= r;
    }
    return 1;
}

static int send_all(SOCKET s, const void *buf, int n)
{
    const char *p = (const char *)buf;
    while (n > 0) {
        int r = send(s, p, n, 0);
        if (r <= 0) return 0;
        p += r;
        n -= r;
    }
    return 1;
}

/* the 312-byte usbip_usb_device record */
static void device_record(unsigned char *p)
{
    memset(p, 0, 312);
    strcpy((char *)p, "/sys/devices/pci0000:00/0000:00:1d.0/usb1/" BUSID);
    strcpy((char *)p + 256, BUSID);
    put32(p + 288, 1);    /* busnum */
    put32(p + 292, 2);    /* devnum */
    put32(p + 296, 2);    /* speed: full */
    p[300] = device_desc[9]; p[301] = device_desc[8];   /* idVendor */
    p[302] = device_desc[11]; p[303] = device_desc[10]; /* idProduct */
    p[304] = device_desc[13]; p[305] = device_desc[12]; /* bcdDevice */
    p[306] = 0; p[307] = 0; p[308] = 0;                 /* class in the interface */
    p[309] = 1;                                         /* bConfigurationValue */
    p[310] = 1;                                         /* bNumConfigurations */
    p[311] = 1;                                         /* bNumInterfaces */
}

/* ------------------------------------------------------------------ */
/* Completions (dev held)                                              */

static void complete(urb *u, int status, uint32_t actual, const unsigned char *in_data)
{
    unsigned char h[48];
    memset(h, 0, sizeof h);
    put32(h, RET_SUBMIT);
    put32(h + 4, u->seqnum);
    put32(h + 20, (uint32_t)status);
    put32(h + 24, actual);
    put32(h + 32, u->npackets);
    if (verbose && (u->ep != 6 || actual > 1 || status)) {
        char e[200] = "";
        if (in_data && actual) live_escape(in_data, actual, e, sizeof e);
        live_log("  EP%u %s #%u done: status %d, %u bytes %s", u->ep, u->dir ? "IN" : "OUT", u->seqnum,
                 status, actual, e);
    }
    if (client != INVALID_SOCKET) {
        send_all(client, h, sizeof h);
        if (u->dir == DIR_IN && actual) send_all(client, in_data, (int)actual);
    }
    free(u->data);
    free(u);
}

static void push(urb **q, urb *u)
{
    u->next = NULL;
    while (*q) q = &(*q)->next;
    *q = u;
}

static urb *pop(urb **q)
{
    urb *u = *q;
    if (u) *q = u->next;
    return u;
}

static void drop_all(urb **q)
{
    urb *u;
    while ((u = pop(q))) { free(u->data); free(u); }
}

/* ------------------------------------------------------------------ */
/* The 8051's reply buffer (dev held)                                   */

static void ring_push(unsigned char b)
{
    if (ring_len < RING) ring[(ring_head + ring_len++) % RING] = b;
}

/* empty: 0xFF, as the 8051's routine at 0x0F58 returns */
static unsigned char ring_pop(void)
{
    if (!ring_len) return 0xFF;
    unsigned char b = ring[ring_head];
    ring_head = (ring_head + 1) % RING;
    ring_len--;
    return b;
}

static void ring_clear(void) { ring_head = ring_len = 0; }

/* ------------------------------------------------------------------ */
/* Endpoints (dev held)                                                */

/* EP4 OUT: one packet of EZ-USB commands, as the switch at 0x0101. An
 * unknown byte ends the packet. */
static void ez_commands(const unsigned char *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (verbose) live_log("  EZ-USB command %02X", p[i]);
        switch (p[i]) {
        case 0x04: case 0x05: break; /* link speed: not modelled */
        case 0x06: /* Ctrl-C straight to the speech processor; flush */
            live_stop();
            ring_clear();
            break;
        case 0x07: /* flush; pulse the speech processor's reset line */
            ring_clear();
            live_reset();
            break;
        case 0x08: ring_clear(); live_write("\x01\x02" "B", 3); break;
        case 0x09: ring_clear(); live_write("\x01\x02" "N", 3); break;
        case 0x16: ring_push('v'); ring_push(0x06); ring_push(0x02); break;
        default: return;
        }
    }
}

/* EP6 OUT: the request in OUT6BUF[0], as the switch at 0x02CE; the reply
 * is what goes in IN6BUF */
static int ep6_reply(unsigned char req, unsigned char *out)
{
    int n = 0;
    switch (req) {
    case 0x02: /* PINSB & 0x08: port B bit 3, UART1's TxD, idle high */
        out[n++] = 0x08;
        break;
    case 0x03: /* up to 16 bytes the unit has sent; a 0xFF ends them */
        while (n < 16) {
            unsigned char b = ring_pop();
            out[n++] = b;
            if (b == 0xFF) break;
        }
        break;
    default: break; /* zero-length packet */
    }
    return n;
}

static void pump(void)
{
    /* the unit's replies, once heard, into the 8051's buffer, which holds
     * 511; when it is full the 8051 holds the speech processor back */
    unsigned char in[RING];
    size_t got = live_read(in, ring_len < RING - 1 ? RING - 1 - ring_len : 0);
    for (size_t i = 0; i < got; i++) ring_push(in[i]);

    /* EP2: the 8051 sends each packet down the link byte by byte, and
     * takes the next once it has sent them all. The emulated link's progress
     * is only known after each buffer of sound, so a packet is taken while
     * fewer bytes are waiting than the link sends in that time. Text still
     * goes no faster than 19200 baud, and a program that sends one byte per
     * packet, as the 64-bit DLL does, is not held to one byte a buffer. */
    while (ep2_q && live_input_pending() < LINK_SLACK) {
        urb *u = ep2_q;
        uint32_t n = u->length - u->done;
        if (n > PACKET) n = PACKET;
        if (n) {
            if (verbose) {
                char e[300];
                live_log("  text: %s", live_escape(u->data + u->done, n, e, sizeof e));
            }
            live_write(u->data + u->done, n);
            u->done += n;
        }
        if (u->done >= u->length) complete(pop(&ep2_q), 0, u->length, NULL);
    }

    /* EP6: a request is taken when an IN buffer is free, and arms it */
    while (ep6out_q && in6_count < 2) {
        urb *u = ep6out_q;
        uint32_t n = u->length - u->done;
        if (n > PACKET) n = PACKET;
        /* a zero-length packet leaves OUT6BUF as it was */
        if (n) last_req = u->data[u->done];
        in6_len[in6_count] = ep6_reply(last_req, in6[in6_count]);
        in6_count++;
        u->done += n;
        if (u->done >= u->length) complete(pop(&ep6out_q), 0, u->length, NULL);
    }
    while (in6_count && ep6in_q) {
        urb *u = pop(&ep6in_q);
        int n = in6_len[0];
        unsigned char data[16];
        memcpy(data, in6[0], (size_t)n);
        memcpy(in6[0], in6[1], sizeof in6[0]);
        in6_len[0] = in6_len[1];
        in6_count--;
        if ((uint32_t)n > u->length) complete(u, -E_OVERFLOW, u->length, data);
        else complete(u, 0, (uint32_t)n, data);
    }
}

/* ------------------------------------------------------------------ */
/* Control transfers, as the EZ-USB frameworks code answers them        */

/* returns the number of bytes in `out`, or -1 to stall */
static int control(const unsigned char *s, unsigned char *out)
{
    unsigned type = s[0], req = s[1], value = s[2] | s[3] << 8, index = s[4] | s[5] << 8;
    unsigned length = s[6] | s[7] << 8;
    if (verbose)
        live_log("  setup %02X %02X value %04X index %04X length %u", type, req, value, index, length);
    /* the EZ-USB core answers these itself */
    if (req == 0x05 && type == 0x00) return 0; /* SET_ADDRESS */
    /* the frameworks switch on bRequest alone */
    switch (req) {
    case 0x00: /* GET_STATUS */
        out[1] = 0;
        switch (type) {
        case 0x80: out[0] = (unsigned char)(remote_wakeup << 1); return 2;
        case 0x81: out[0] = 0; return 2;
        case 0x82: out[0] = (unsigned char)halted[index & 15][(index & 0x80) ? DIR_IN : DIR_OUT]; return 2;
        default: return -1;
        }
    case 0x01: /* CLEAR_FEATURE */
    case 0x03: /* SET_FEATURE */
        if (type == 0x00) {
            if (s[2] != 1) return -1;
            remote_wakeup = req == 0x03;
        } else if (type == 0x02) {
            if (s[2] != 0) return -1;
            halted[index & 15][(index & 0x80) ? DIR_IN : DIR_OUT] = req == 0x03;
        }
        return 0;
    case 0x06: /* GET_DESCRIPTOR */
        switch (s[3]) {
        case 1: /* sent by the core from SUDPTR: full 16-bit wLength */
            memcpy(out, device_desc, sizeof device_desc);
            return (int)(length < sizeof device_desc ? length : sizeof device_desc);
        case 2:
            if (s[2] != 0) return -1;
            memcpy(out, config_desc, sizeof config_desc);
            return (int)(length < sizeof config_desc ? length : sizeof config_desc);
        case 3: { /* copied by the firmware, which reads only wLength's low byte */
            unsigned i = s[2];
            int n;
            if (i == 0) {
                out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04;
                n = 4;
            } else if (i < sizeof strings / sizeof strings[0]) {
                size_t l = strlen(strings[i]);
                out[0] = (unsigned char)(2 + 2 * l);
                out[1] = 3;
                for (size_t k = 0; k < l; k++) { out[2 + 2 * k] = (unsigned char)strings[i][k]; out[3 + 2 * k] = 0; }
                n = out[0];
            } else {
                return -1;
            }
            if (n > (int)(length & 0xFF)) n = (int)(length & 0xFF);
            return n;
        }
        default: return -1;
        }
    case 0x08: out[0] = configuration; return 1;          /* GET_CONFIGURATION */
    case 0x09: configuration = s[2]; return 0;            /* SET_CONFIGURATION */
    case 0x0A: out[0] = alt_setting; return 1;            /* GET_INTERFACE */
    case 0x0B: alt_setting = s[2]; return 0;              /* SET_INTERFACE */
    default: return -1;                                   /* DR_VendorCmnd stalls */
    }
}

/* ------------------------------------------------------------------ */
/* The attached client                                                 */

static void submit(urb *u)
{
    if (u->ep == 0) {
        unsigned char out[256];
        int n = control(u->setup, out);
        if (n < 0) complete(u, -E_PIPE, 0, NULL);
        else if (u->dir == DIR_IN) {
            uint32_t a = (uint32_t)n < u->length ? (uint32_t)n : u->length;
            complete(u, 0, a, out);
        } else {
            complete(u, 0, u->length, NULL);
        }
        return;
    }
    if (halted[u->ep & 15][u->dir]) { complete(u, -E_PIPE, 0, NULL); return; }
    if (u->dir == DIR_OUT && u->ep == 2) { push(&ep2_q, u); return; }
    if (u->dir == DIR_OUT && u->ep == 4) {
        if (verbose) {
            char e[300];
            live_log("  EP4 OUT: %s", live_escape(u->data, u->length, e, sizeof e));
        }
        for (uint32_t off = 0; off < u->length; off += PACKET)
            ez_commands(u->data + off, u->length - off < PACKET ? u->length - off : PACKET);
        complete(u, 0, u->length, NULL);
        return;
    }
    if (u->dir == DIR_OUT && u->ep == 6) { push(&ep6out_q, u); return; }
    if (u->dir == DIR_IN && u->ep == 6) { push(&ep6in_q, u); return; }
    /* EP4 IN and anything else: no answer, ever */
    push(&idle_q, u);
}

static int unlink_from(urb **q, uint32_t seqnum)
{
    for (; *q; q = &(*q)->next) {
        if ((*q)->seqnum == seqnum) {
            urb *u = *q;
            *q = u->next;
            free(u->data);
            free(u);
            return 1;
        }
    }
    return 0;
}

static void serve(SOCKET s)
{
    for (;;) {
        unsigned char h[48];
        if (!recv_all(s, h, sizeof h)) break;
        uint32_t cmd = get32(h), seqnum = get32(h + 4);
        if (cmd == CMD_SUBMIT) {
            urb *u = (urb *)calloc(1, sizeof *u);
            u->seqnum = seqnum;
            u->dir = get32(h + 12);
            u->ep = get32(h + 16);
            u->length = get32(h + 24);
            u->npackets = get32(h + 32);
            memcpy(u->setup, h + 40, 8);
            if (u->dir == DIR_OUT && u->length) {
                if (u->length > (1u << 20)) { free(u); break; }
                u->data = (unsigned char *)malloc(u->length);
                if (!recv_all(s, u->data, (int)u->length)) { free(u->data); free(u); break; }
            }
            if (u->npackets != 0 && u->npackets != 0xFFFFFFFFu) {
                /* isochronous: this device has no such endpoint */
                unsigned char skip[16];
                for (uint32_t i = 0; i < u->npackets; i++)
                    if (!recv_all(s, skip, 16)) break;
                u->npackets = 0;
            }
            EnterCriticalSection(&dev);
            submit(u);
            pump();
            LeaveCriticalSection(&dev);
        } else if (cmd == CMD_UNLINK) {
            uint32_t target = get32(h + 20);
            EnterCriticalSection(&dev);
            int found = unlink_from(&ep2_q, target) || unlink_from(&ep6out_q, target) ||
                        unlink_from(&ep6in_q, target) || unlink_from(&idle_q, target);
            if (verbose) live_log("  unlink #%u: %s", target, found ? "unlinked" : "already done");
            unsigned char r[48];
            memset(r, 0, sizeof r);
            put32(r, RET_UNLINK);
            put32(r + 4, seqnum);
            put32(r + 20, found ? (uint32_t)-E_CONNRESET : 0);
            send_all(s, r, sizeof r);
            LeaveCriticalSection(&dev);
        } else {
            live_log("dtusbip: unknown command %u from the client; detaching", cmd);
            break;
        }
    }
}

/* runs the pump as the unit's replies are heard and its input is sent */
static DWORD WINAPI pump_main(LPVOID arg)
{
    (void)arg;
    HANDLE h[2] = { quit_event, live_event };
    while (WaitForMultipleObjects(2, h, FALSE, 20) != WAIT_OBJECT_0) {
        EnterCriticalSection(&dev);
        if (client != INVALID_SOCKET) pump();
        LeaveCriticalSection(&dev);
    }
    return 0;
}

static DWORD WINAPI connection_main(LPVOID arg)
{
    SOCKET s = (SOCKET)(uintptr_t)arg;
    unsigned char h[8];
    if (!recv_all(s, h, sizeof h)) { closesocket(s); return 0; }
    unsigned code = (unsigned)(h[2] << 8 | h[3]);
    if (code == OP_REQ_DEVLIST) {
        unsigned char r[12 + 312 + 4];
        memset(r, 0, sizeof r);
        put16(r, USBIP_VERSION);
        put16(r + 2, OP_REP_DEVLIST);
        put32(r + 8, 1);
        device_record(r + 12);
        r[324] = 0xFF; /* interface 0: vendor class */
        send_all(s, r, sizeof r);
        if (verbose) live_log("device list sent");
    } else if (code == OP_REQ_IMPORT) {
        char busid[33];
        if (!recv_all(s, busid, 32)) { closesocket(s); return 0; }
        busid[32] = 0;
        unsigned char r[8 + 312];
        memset(r, 0, sizeof r);
        put16(r, USBIP_VERSION);
        put16(r + 2, OP_REP_IMPORT);
        EnterCriticalSection(&dev);
        int ok = !strcmp(busid, BUSID) && client == INVALID_SOCKET;
        if (ok) {
            /* plugged in: the USB side starts afresh, but the unit was
             * already on, so what it is saying and the replies waiting in
             * the 8051's buffer are kept */
            client = s;
            drop_all(&ep2_q); drop_all(&ep6out_q); drop_all(&ep6in_q); drop_all(&idle_q);
            in6_count = 0;
            last_req = 0;
            configuration = alt_setting = 0;
            remote_wakeup = 0;
            memset(halted, 0, sizeof halted);
        }
        LeaveCriticalSection(&dev);
        if (!ok) {
            put32(r + 4, 1); /* not available */
            send_all(s, r, 8);
            live_log("refused an attach of %s: %s", busid,
                     strcmp(busid, BUSID) ? "no such device" : "already attached");
        } else {
            device_record(r + 8);
            send_all(s, r, sizeof r);
            live_log("attached: the DECtalk USB is plugged in");
            serve(s);
            EnterCriticalSection(&dev);
            client = INVALID_SOCKET;
            drop_all(&ep2_q); drop_all(&ep6out_q); drop_all(&ep6in_q); drop_all(&idle_q);
            LeaveCriticalSection(&dev);
            live_log("detached: the DECtalk USB is unplugged; it stays switched on");
        }
    } else {
        live_log("dtusbip: unknown request %04X", code);
    }
    closesocket(s);
    return 0;
}

static BOOL WINAPI on_console(DWORD type)
{
    (void)type;
    SetEvent(quit_event);
    closesocket(listener);
    return TRUE;
}

int main(int argc, char **argv)
{
    live_options lo;
    memset(&lo, 0, sizeof lo);
    lo.greeting = 1;
    lo.sound = 1;
    const char *addr = "127.0.0.1";
    int tcp_port = 3240;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if ((!strcmp(a, "-f") || !strcmp(a, "--firmware")) && i + 1 < argc) lo.firmware = argv[++i];
        else if ((!strcmp(a, "-s") || !strcmp(a, "--settings")) && i + 1 < argc) lo.settings = argv[++i];
        else if ((!strcmp(a, "-o") || !strcmp(a, "--output")) && i + 1 < argc) lo.wav = argv[++i];
        else if ((!strcmp(a, "-p") || !strcmp(a, "--port")) && i + 1 < argc) tcp_port = atoi(argv[++i]);
        else if (!strcmp(a, "--listen") && i + 1 < argc) addr = argv[++i];
        else if ((!strcmp(a, "-l") || !strcmp(a, "--language")) && i + 1 < argc) {
            lo.language = parse_language(argv[++i]);
            if (!lo.language) { fprintf(stderr, "dtusbip: unknown language %s (use us, uk, cs, la, fr, de)\n", argv[i]); return 2; }
        }
        else if (!strcmp(a, "-q") || !strcmp(a, "--quiet")) lo.greeting = 0;
        else if (!strcmp(a, "-a") || !strcmp(a, "--analog")) lo.analog = 1;
        else if (!strcmp(a, "-n") || !strcmp(a, "--no-sound")) lo.sound = 0;
        else if (!strcmp(a, "-v") || !strcmp(a, "--verbose")) verbose = lo.verbose = 1;
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return 0; }
        else { fprintf(stderr, "dtusbip: unknown option %s\n", a); usage(); return 2; }
    }
    if (!lo.firmware) lo.firmware = default_firmware();
    if (!lo.settings) lo.settings = default_settings();
    else if (!_stricmp(lo.settings, "none")) lo.settings = NULL;

    if (!live_init(&lo)) { perror(lo.wav); return 1; }
    InitializeCriticalSection(&dev);
    quit_event = CreateEventA(NULL, TRUE, FALSE, NULL);

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) { fprintf(stderr, "dtusbip: no networking\n"); return 1; }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((u_short)tcp_port);
    if (inet_pton(AF_INET, addr, &sa.sin_addr) != 1) { fprintf(stderr, "dtusbip: bad address %s\n", addr); return 2; }
    listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    BOOL excl = TRUE;
    setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl, sizeof excl);
    if (bind(listener, (struct sockaddr *)&sa, sizeof sa) || listen(listener, 4)) {
        fprintf(stderr, "dtusbip: cannot listen on %s:%d (error %d); is another USB/IP server running?\n", addr,
                tcp_port, WSAGetLastError());
        return 1;
    }
    /* the volume wheel's click: on now, off when dtusbip stops */
    if (!live_power(1)) {
        fprintf(stderr, "dtusbip: %s\n", dtusb_last_error());
        return 1;
    }
    SetConsoleCtrlHandler(on_console, TRUE);
    HANDLE pumper = CreateThread(NULL, 0, pump_main, NULL, 0, NULL);
    fprintf(stderr, "dtusbip: the DECtalk USB is switched on (%s), on %s:%d as bus ID " BUSID ".\n"
                    "Plug it in with:\n"
                    "  usbip attach -r %s -b " BUSID "\n"
                    "Ctrl+C switches it off and stops.\n",
            dtusb_language_name(live_language()), addr, tcp_port, strcmp(addr, "0.0.0.0") ? addr : "127.0.0.1");

    for (;;) {
        SOCKET s = accept(listener, NULL, NULL);
        if (s == INVALID_SOCKET) break;
        BOOL nodelay = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof nodelay);
        HANDLE t = CreateThread(NULL, 0, connection_main, (LPVOID)(uintptr_t)s, 0, NULL);
        if (t) CloseHandle(t);
        else closesocket(s);
    }

    /* stopping: unplug the attached client, if any */
    EnterCriticalSection(&dev);
    SOCKET c = client;
    LeaveCriticalSection(&dev);
    if (c != INVALID_SOCKET) shutdown(c, SD_BOTH);
    for (int i = 0; i < 50; i++) {
        EnterCriticalSection(&dev);
        int attached = client != INVALID_SOCKET;
        LeaveCriticalSection(&dev);
        if (!attached) break;
        Sleep(100);
    }
    WaitForSingleObject(pumper, 2000);
    live_shutdown();
    WSACleanup();
    fprintf(stderr, "dtusbip: stopped\n");
    return 0;
}
