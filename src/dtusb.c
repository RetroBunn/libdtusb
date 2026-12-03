/*
 * dtusb.c - public API of libdtusb (DECtalk USB emulator)
 */
#include "../include/dtusb.h"
#include "imx1.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/stat.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef CRITICAL_SECTION dt_lock;
static void lock_init(dt_lock *l) { InitializeCriticalSection(l); }
static void lock_free(dt_lock *l) { DeleteCriticalSection(l); }
static void lock_on(dt_lock *l) { EnterCriticalSection(l); }
static void lock_off(dt_lock *l) { LeaveCriticalSection(l); }
#else
#include <pthread.h>
typedef pthread_mutex_t dt_lock;
static void lock_init(dt_lock *l) { pthread_mutex_init(l, NULL); }
static void lock_free(dt_lock *l) { pthread_mutex_destroy(l); }
static void lock_on(dt_lock *l) { pthread_mutex_lock(l); }
static void lock_off(dt_lock *l) { pthread_mutex_unlock(l); }
#endif

#define RX_RING 65536
#define UART_HOST 0               /* UART1 carries the host link (RS-232 or the USB bridge) */
#define SLOT_SIZE 0x00100000u
#define DEFAULT_LANG_OFFSET 0x00f00000u /* flash word holding the saved default language */
#define NV_SECTOR (64u << 10)
#define NV_MAGIC "DTUSBNV1"

static const char *const module_names[7] = {
    NULL, "DTUUSENG.BIN", "DTUUKENG.BIN", "DTUCSPAN.BIN", "DTULSPAN.BIN", "DTUFRNCH.BIN", "DTUGERMN.BIN"
};

struct dtusb {
    imx1 soc;
    unsigned flags;
    unsigned loaded;        /* bit n set: module for slot n loaded */
    uint32_t image_len[7];  /* size of the module image in each slot */
    int cur_slot;

    /* render target */
    int16_t *out;
    size_t out_pos, out_len;
    int16_t spill[64];
    int nspill;
    uint64_t samples;
    uint64_t last_active;   /* sample index of last nonzero output / input activity */

    /* device -> host */
    uint8_t rx[RX_RING];
    size_t rx_head, rx_len;
    char ibuf[40];
    int ilen;
    dtusb_index_fn index_fn;
    void *index_user;

    /* host -> device, filled from any thread */
    dt_lock lock;
    uint8_t *inq;
    size_t inq_len, inq_cap;
    int stop_req;
    uint64_t stop_again;    /* when to send a stop's second Ctrl-C, or 0 */
    int lang_cmd_state;     /* parser for Ctrl-A l [s] <digit> */

    /* after a language select, hold further input until the new module runs */
    int hold;               /* 0 = off, 1 = waiting for module start, 2 = waiting for idle */
    unsigned long hold_boots;
    uint64_t hold_idle, hold_deadline;

    /* settings persistence */
    char *settings_path;
    unsigned long flash_writes_seen;

    /* output stage */
    volatile int filter_on;  /* output the measured analog response */
    double sh_b0, sh_b1, sh_a1, sh_x1, sh_y1;          /* low shelf */
    double pk_b[3], pk_a[3], pk_x[2], pk_y[2];          /* presence peak */
};

static char g_err[512];

const char *dtusb_last_error(void) { return g_err; }

static void set_err(const char *fmt, const char *arg)
{
    snprintf(g_err, sizeof g_err, fmt, arg ? arg : "");
}

/* ------------------------------------------------------------------ */
/* SoC callbacks                                                        */

static void on_audio(void *user, int16_t l, int16_t r)
{
    dtusb *d = (dtusb *)user;
    (void)r;
    double x = l;
    if (!(d->flags & DTUSB_RAW_DAC)) x *= imx1_output_gain(&d->soc);
    /* the analog model runs all the time so it can be toggled without clicks */
    double y = d->sh_b0 * x + d->sh_b1 * d->sh_x1 - d->sh_a1 * d->sh_y1;
    d->sh_x1 = x;
    d->sh_y1 = y;
    double z = d->pk_b[0] * y + d->pk_b[1] * d->pk_x[0] + d->pk_b[2] * d->pk_x[1]
             - d->pk_a[1] * d->pk_y[0] - d->pk_a[2] * d->pk_y[1];
    d->pk_x[1] = d->pk_x[0];
    d->pk_x[0] = y;
    d->pk_y[1] = d->pk_y[0];
    d->pk_y[0] = z;
    if (d->filter_on) x = z;
    long q = lrint(x);
    int16_t v = (int16_t)(q > 32767 ? 32767 : q < -32768 ? -32768 : q);
    if (l) d->last_active = d->samples;
    d->samples++;
    if (d->out_pos < d->out_len) {
        if (d->out) d->out[d->out_pos] = v;
        d->out_pos++;
    } else if (d->nspill < (int)(sizeof d->spill / sizeof d->spill[0])) {
        d->spill[d->nspill++] = v;
    }
}

static void parse_index(dtusb *d, uint8_t b)
{
    /* index replies look like "\n\r[:index 123]" */
    if (b == '[') { d->ilen = 0; d->ibuf[d->ilen++] = '['; return; }
    if (!d->ilen) return;
    if (d->ilen < (int)sizeof d->ibuf - 1) d->ibuf[d->ilen++] = (char)b;
    if (b == ']') {
        d->ibuf[d->ilen] = 0;
        int n;
        if (sscanf(d->ibuf, "[:index %d]", &n) == 1 && d->index_fn)
            d->index_fn(d->index_user, n, d->samples);
        d->ilen = 0;
    }
}

static void on_uart_tx(void *user, int port, uint8_t b)
{
    dtusb *d = (dtusb *)user;
    if (port != UART_HOST) return;
    if (d->rx_len < RX_RING) {
        d->rx[(d->rx_head + d->rx_len) % RX_RING] = b;
        d->rx_len++;
    }
    parse_index(d, b);
}

static void on_log(void *user, const char *msg)
{
    (void)user;
    if (getenv("DTUSB_DEBUG")) fprintf(stderr, "[dtusb] %s\n", msg);
}

/* ------------------------------------------------------------------ */
/* Image inspection                                                     */

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Each speech module is linked to run from its own 1 MiB flash slot. The
 * reset code computes its SDRAM entry point as "ldr r0,=label; sub r0,r0,r4"
 * where label is an absolute flash address; that reveals the slot. */
static int find_slot(const uint8_t *img, size_t len, int *slot)
{
    if (len < 0x1000 || len > SLOT_SIZE) return -1;
    uint32_t w0 = rd_le32(img);
    if ((w0 & 0xff000000u) != 0xea000000u) return -1; /* reset vector must be B */
    int32_t off = ((int32_t)(w0 << 8)) >> 6;
    size_t rst = (size_t)(8 + off);
    for (size_t i = rst; i + 4 <= len && i < rst + 0x400; i += 4) {
        if (rd_le32(img + i) != 0xe0400004u) continue; /* sub r0, r0, r4 */
        uint32_t ldr = rd_le32(img + i - 4);
        if ((ldr & 0xfffff000u) != 0xe59f0000u) return -1; /* ldr r0, [pc, #imm] */
        size_t la = i - 4 + 8 + (ldr & 0xfff);
        if (la + 4 > len) return -1;
        uint32_t base = rd_le32(img + la) - (uint32_t)i;
        if ((base & 0xf00fffffu) != 0x10000000u) return -1;
        int s = (int)((base >> 20) & 15);
        if (s < 1 || s > 6) return -1;
        *slot = s;
        return 0;
    }
    return -1;
}

static uint8_t *read_file(const char *path, size_t *len, size_t max)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *buf = NULL;
    long n = -1;
    if (fseek(f, 0, SEEK_END) == 0) n = ftell(f);
    if (n >= 0 && (size_t)n <= max && fseek(f, 0, SEEK_SET) == 0) {
        buf = (uint8_t *)malloc(n ? (size_t)n : 1);
        if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    }
    fclose(f);
    if (buf) *len = (size_t)n;
    return buf;
}

static int is_directory(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR;
}

/* ------------------------------------------------------------------ */
/* Settings flash persistence                                           */
/* File: "DTUSBNV1", then records of { uint32 flash offset (LE), 64 KiB }
 * for every non-blank sector outside the loaded speech modules. */

/* sector holds module code (as opposed to settings or dictionary data,
 * which the firmware keeps in the unused tail of the slots) */
static int sector_is_module(dtusb *d, uint32_t off)
{
    int slot = (int)(off / SLOT_SIZE);
    return slot >= 1 && slot <= 6 && ((d->loaded >> slot) & 1) && off % SLOT_SIZE < d->image_len[slot];
}

static void settings_load(dtusb *d)
{
    size_t len;
    uint8_t *buf = read_file(d->settings_path, &len, IMX1_FLASH_SIZE + 4096);
    if (!buf) return;
    if (len < 8 || memcmp(buf, NV_MAGIC, 8)) {
        imx1_logf(&d->soc, "settings file %s ignored: bad header", d->settings_path);
        free(buf);
        return;
    }
    for (size_t p = 8; p + 4 + NV_SECTOR <= len; p += 4 + NV_SECTOR) {
        uint32_t off = rd_le32(buf + p);
        if (off % NV_SECTOR || off >= IMX1_FLASH_SIZE || sector_is_module(d, off)) continue;
        memcpy(d->soc.flash + off, buf + p + 4, NV_SECTOR);
    }
    free(buf);
}

static void settings_save(dtusb *d)
{
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", d->settings_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    int ok = fwrite(NV_MAGIC, 1, 8, f) == 8;
    for (uint32_t off = 0; ok && off < IMX1_FLASH_SIZE; off += NV_SECTOR) {
        if (sector_is_module(d, off)) continue;
        const uint8_t *p = d->soc.flash + off;
        size_t k = 0;
        while (k < NV_SECTOR && p[k] == 0xff) k++;
        if (k == NV_SECTOR) continue;
        uint8_t hdr[4] = { (uint8_t)off, (uint8_t)(off >> 8), (uint8_t)(off >> 16), (uint8_t)(off >> 24) };
        ok = fwrite(hdr, 1, 4, f) == 4 && fwrite(p, 1, NV_SECTOR, f) == NV_SECTOR;
    }
    if (fclose(f) != 0) ok = 0;
    if (ok) {
        remove(d->settings_path);
        ok = rename(tmp, d->settings_path) == 0;
    }
    if (!ok) { remove(tmp); imx1_logf(&d->soc, "cannot write settings file %s", d->settings_path); }
}

/* ------------------------------------------------------------------ */
/* Core stepping                                                        */

static void track_slot(dtusb *d)
{
    uint32_t pc = d->soc.cpu.pc;
    if ((pc >> 28) == 1) {
        int s = (int)((pc >> 20) & 15);
        if (s >= 1 && s <= 6) d->cur_slot = s;
    }
}

/* Ctrl-A l <digit> / Ctrl-A ls <digit> makes the firmware jump to another
 * module's flash slot, which restarts the unit. Returns 1 when `*b` is the
 * digit of a language select that will be carried out. If the requested
 * module is not loaded the real unit would crash, so the digit is replaced
 * by a character the firmware ignores. */
static int guard_language_cmd(dtusb *d, uint8_t *b)
{
    switch (d->lang_cmd_state) {
    case 0: if (*b == 0x01) d->lang_cmd_state = 1; return 0;
    case 1: d->lang_cmd_state = (*b == 'l') ? 2 : (*b == 0x01) ? 1 : 0; return 0;
    case 2: if (*b == 's') { d->lang_cmd_state = 3; return 0; } break;
    default: break;
    }
    d->lang_cmd_state = 0;
    if (*b < '0' || *b > '9') return 0;
    int slot = *b - '0' + 1;
    if (slot > 6 || !((d->loaded >> slot) & 1)) {
        imx1_logf(&d->soc, "language %c not loaded; command ignored", *b);
        *b = 'x';
        return 0;
    }
    return 1;
}

/* A stop sends Ctrl-C twice, this many samples (23 ms) apart. When Ctrl-C
 * arrives just as the firmware hands text on to its synthesizer, it can miss
 * that text (at 1-3% of moments, measured on firmware 2.13), which then
 * follows whatever is sent next. A second Ctrl-C a little later catches it. */
#define STOP_REPEAT 256

/* move host bytes to the UART, stopping after a language select */
static void feed_input(dtusb *d)
{
    lock_on(&d->lock);
    if (d->stop_req) {
        /* drop what was on its way to the unit, then send ^C. (dtusb_stop
         * already emptied inq; whatever is there now was written after the
         * stop and must still go out, once the second ^C has.) */
        d->soc.uart[UART_HOST].hostq_len = 0;
        d->stop_req = 0;
        d->hold = 0;
        d->lang_cmd_state = 0;
        uint8_t etx = 0x03;
        imx1_uart_send(&d->soc, UART_HOST, &etx, 1);
        d->stop_again = d->samples + STOP_REPEAT;
    }
    if (d->inq_len && !d->hold && !d->stop_again) {
        size_t n = 0;
        while (n < d->inq_len && !d->hold) {
            if (guard_language_cmd(d, &d->inq[n])) {
                /* A careful host waits for the restart: bytes sent meanwhile
                 * would be lost when the new module initialises. */
                d->hold = 1;
                d->hold_boots = d->soc.boots;
                d->hold_deadline = d->samples + 5ull * DTUSB_SAMPLE_RATE;
            }
            n++;
        }
        imx1_uart_send(&d->soc, UART_HOST, d->inq, n);
        memmove(d->inq, d->inq + n, d->inq_len - n);
        d->inq_len -= n;
        d->last_active = d->samples;
    }
    lock_off(&d->lock);
}

/* send a stop's second ^C, then the input that waited for it */
static void finish_stop(dtusb *d)
{
    lock_on(&d->lock);
    if (!d->stop_req) {
        uint8_t etx = 0x03;
        imx1_uart_send(&d->soc, UART_HOST, &etx, 1);
    }
    d->stop_again = 0;
    lock_off(&d->lock);
    feed_input(d);
}

/* release held input once the newly selected module is up */
static void check_hold(dtusb *d)
{
    if (d->hold == 1 && d->soc.boots != d->hold_boots) {
        d->hold = 2;
        d->hold_idle = d->soc.cpu.idle_skips;
    }
    if ((d->hold == 2 && d->soc.cpu.idle_skips != d->hold_idle) || d->samples >= d->hold_deadline) {
        d->hold = 0;
        feed_input(d);
    }
}

size_t dtusb_render(dtusb *d, int16_t *out, size_t frames)
{
    feed_input(d);
    d->out = out;
    d->out_len = frames;
    d->out_pos = 0;
    /* leftover samples from a previous call first */
    int k = 0;
    while (k < d->nspill && d->out_pos < frames) {
        if (out) out[d->out_pos] = d->spill[k];
        d->out_pos++;
        k++;
    }
    if (k) {
        memmove(d->spill, d->spill + k, (size_t)(d->nspill - k) * sizeof d->spill[0]);
        d->nspill -= k;
    }
    while (d->out_pos < frames) {
        if (d->soc.cpu.fault) {
            /* emulation stopped: pad with silence */
            if (out) memset(out + d->out_pos, 0, (frames - d->out_pos) * sizeof *out);
            d->samples += frames - d->out_pos;
            d->out_pos = frames;
            break;
        }
        uint64_t until = d->soc.ssi.next_frame;
        imx1_run(&d->soc, until > d->soc.cpu.cycles ? until - d->soc.cpu.cycles : 1);
        track_slot(d);
        if (d->stop_again && d->samples >= d->stop_again) finish_stop(d);
        if (d->hold) check_hold(d);
        if (imx1_uart_pending(&d->soc, UART_HOST)) d->last_active = d->samples;
    }
    d->out = NULL;
    d->out_len = 0;

    /* persist settings once a flash update has finished */
    if (d->soc.flash_dirty && d->soc.flash_writes == d->flash_writes_seen && !d->soc.flash_state) {
        d->soc.flash_dirty = 0;
        if (d->settings_path) settings_save(d);
    }
    d->flash_writes_seen = d->soc.flash_writes;
    return frames;
}

/* ------------------------------------------------------------------ */
/* Opening                                                              */

/* Response of a real unit's audio output relative to the DAC samples,
 * measured from a recording of firmware 2.13 (thanks to Aksel
 * Christoffersen) with tools/compare.py: a first-order low shelf of
 * -9.9 dB below about 110 Hz and a +0.9 dB presence lift at 3.5 kHz.
 * Matches the measurement within 0.2 dB rms from 50 Hz to 5 kHz. */
#define SHELF_DB   -9.87
#define SHELF_HZ   110.1
#define PEAK_DB    0.89
#define PEAK_HZ    3472.0
#define PEAK_Q     0.79

static void init_output_filter(dtusb *d)
{
    const double pi = 3.14159265358979323846, fs = DTUSB_SAMPLE_RATE;
    /* H(s) = (s + w*sqrt(a)) / (s + w/sqrt(a)), bilinear, prewarped at SHELF_HZ */
    double a = pow(10.0, SHELF_DB / 20.0), w = tan(pi * SHELF_HZ / fs);
    double d0 = 1 + w / sqrt(a);
    d->sh_b0 = (1 + w * sqrt(a)) / d0;
    d->sh_b1 = (-1 + w * sqrt(a)) / d0;
    d->sh_a1 = (-1 + w / sqrt(a)) / d0;
    /* RBJ peaking EQ */
    double A = pow(10.0, PEAK_DB / 40.0), w0 = 2 * pi * PEAK_HZ / fs, al = sin(w0) / (2 * PEAK_Q);
    double a0 = 1 + al / A;
    d->pk_b[0] = (1 + al * A) / a0;
    d->pk_b[1] = -2 * cos(w0) / a0;
    d->pk_b[2] = (1 - al * A) / a0;
    d->pk_a[0] = 1;
    d->pk_a[1] = -2 * cos(w0) / a0;
    d->pk_a[2] = (1 - al / A) / a0;
}

static dtusb *alloc_unit(unsigned flags)
{
    dtusb *d = (dtusb *)calloc(1, sizeof *d);
    if (!d) { set_err("out of memory%s", ""); return NULL; }
    if (imx1_init(&d->soc)) { free(d); set_err("out of memory%s", ""); return NULL; }
    lock_init(&d->lock);
    d->flags = flags;
    d->soc.user = d;
    d->soc.on_audio = on_audio;
    d->soc.on_uart_tx = on_uart_tx;
    d->soc.on_log = on_log;
    d->soc.log_unknown = getenv("DTUSB_DEBUG") != NULL;
    init_output_filter(d);
    d->filter_on = (flags & DTUSB_ANALOG_FILTER) != 0;
    return d;
}

void dtusb_set_output_filter(dtusb *d, int on) { d->filter_on = on != 0; }
int dtusb_get_output_filter(const dtusb *d) { return d->filter_on; }

static int add_module(dtusb *d, const uint8_t *img, size_t len, const char *name)
{
    int slot;
    if (find_slot(img, len, &slot)) {
        set_err("%s: not a DECtalk USB speech module image", name);
        return -1;
    }
    imx1_load_flash(&d->soc, (uint32_t)slot * SLOT_SIZE, img, len);
    d->loaded |= 1u << slot;
    d->image_len[slot] = (uint32_t)len;
    return slot;
}

/* boot: emulate the boot monitor choosing a module, then run it */
static void boot(dtusb *d, dtusb_language want)
{
    int slot = 0;
    if (want >= 1 && want <= 6 && ((d->loaded >> want) & 1)) slot = (int)want;
    if (!slot) {
        uint16_t def;
        memcpy(&def, d->soc.flash + DEFAULT_LANG_OFFSET, 2);
        if (def <= 5 && ((d->loaded >> (def + 1)) & 1)) slot = def + 1;
    }
    for (int s = 1; !slot && s <= 6; s++)
        if ((d->loaded >> s) & 1) slot = s;
    d->cur_slot = slot;
    imx1_reset(&d->soc, IMX1_FLASH_BASE + (uint32_t)slot * SLOT_SIZE);

    if (d->flags & DTUSB_SKIP_GREETING) {
        /* run until the power-on announcement (if any) has finished */
        const size_t chunk = DTUSB_SAMPLE_RATE / 50;
        uint64_t limit = 8ull * DTUSB_SAMPLE_RATE;
        while (d->samples < limit) {
            dtusb_render(d, NULL, chunk);
            if (d->samples > DTUSB_SAMPLE_RATE / 2 && !imx1_irq_enabled(&d->soc, IMX1_INT_SSI_TX)
                && d->samples - d->last_active > DTUSB_SAMPLE_RATE / 4)
                break;
        }
        d->rx_len = 0;
    }
}

dtusb *dtusb_open_memory(const void *image, size_t size, unsigned flags)
{
    g_err[0] = 0;
    if (!image) { set_err("no image%s", ""); return NULL; }
    dtusb *d = alloc_unit(flags);
    if (!d) return NULL;
    if (add_module(d, (const uint8_t *)image, size, "image") < 0) { dtusb_close(d); return NULL; }
    boot(d, DTUSB_LANG_UNKNOWN);
    return d;
}

dtusb *dtusb_open_ex(const dtusb_options *o)
{
    g_err[0] = 0;
    if (!o || !o->firmware) { set_err("no firmware given%s", ""); return NULL; }
    dtusb *d = alloc_unit(o->flags);
    if (!d) return NULL;

    if (is_directory(o->firmware)) {
        size_t dl = strlen(o->firmware);
        for (int s = 1; s <= 6; s++) {
            char path[2048];
            size_t len;
            uint8_t *img = NULL;
            for (int lower = 0; lower < 2 && !img; lower++) {
                snprintf(path, sizeof path, "%s%s%s", o->firmware,
                         dl && (o->firmware[dl - 1] == '/' || o->firmware[dl - 1] == '\\') ? "" : "/",
                         module_names[s]);
                if (lower)
                    for (char *p = path + strlen(path) - strlen(module_names[s]); *p; p++)
                        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
                img = read_file(path, &len, SLOT_SIZE);
            }
            if (!img) continue;
            int r = add_module(d, img, len, path);
            free(img);
            if (r < 0) { dtusb_close(d); return NULL; }
        }
        if (!d->loaded) {
            set_err("no speech modules (DTU*.BIN) found in %s", o->firmware);
            dtusb_close(d);
            return NULL;
        }
    } else {
        size_t len;
        uint8_t *img = read_file(o->firmware, &len, SLOT_SIZE + 1);
        if (!img) { set_err("cannot read %s", o->firmware); dtusb_close(d); return NULL; }
        int r = add_module(d, img, len, o->firmware);
        free(img);
        if (r < 0) { dtusb_close(d); return NULL; }
    }

    if (o->settings_file && *o->settings_file) {
        d->settings_path = (char *)malloc(strlen(o->settings_file) + 1);
        if (d->settings_path) {
            strcpy(d->settings_path, o->settings_file);
            settings_load(d);
        }
    }
    boot(d, o->language);
    return d;
}

dtusb *dtusb_open(const char *path, unsigned flags)
{
    dtusb_options o;
    memset(&o, 0, sizeof o);
    o.flags = flags;
    o.firmware = path;
    return dtusb_open_ex(&o);
}

void dtusb_close(dtusb *d)
{
    if (!d) return;
    if (d->settings_path && d->soc.flash_dirty) settings_save(d);
    imx1_free(&d->soc);
    lock_free(&d->lock);
    free(d->inq);
    free(d->settings_path);
    free(d);
}

dtusb_language dtusb_get_language(const dtusb *d) { return (dtusb_language)d->cur_slot; }

int dtusb_has_language(const dtusb *d, dtusb_language lang)
{
    return lang >= 1 && lang <= 6 && ((d->loaded >> lang) & 1);
}

const char *dtusb_language_name(dtusb_language lang)
{
    switch (lang) {
    case DTUSB_LANG_US_ENGLISH: return "US English";
    case DTUSB_LANG_UK_ENGLISH: return "UK English";
    case DTUSB_LANG_CASTILIAN_SPANISH: return "Castilian Spanish";
    case DTUSB_LANG_LATIN_AMERICAN_SPANISH: return "Latin American Spanish";
    case DTUSB_LANG_FRENCH: return "French";
    case DTUSB_LANG_GERMAN: return "German";
    default: return "unknown";
    }
}

/* ------------------------------------------------------------------ */
/* Host link                                                            */

void dtusb_write(dtusb *d, const void *data, size_t len)
{
    if (!len) return;
    lock_on(&d->lock);
    if (d->inq_len + len > d->inq_cap) {
        size_t ncap = d->inq_cap ? d->inq_cap : 4096;
        while (ncap < d->inq_len + len) ncap *= 2;
        uint8_t *n = (uint8_t *)realloc(d->inq, ncap);
        if (!n) { lock_off(&d->lock); return; }
        d->inq = n;
        d->inq_cap = ncap;
    }
    memcpy(d->inq + d->inq_len, data, len);
    d->inq_len += len;
    lock_off(&d->lock);
}

void dtusb_puts(dtusb *d, const char *text) { dtusb_write(d, text, strlen(text)); }

void dtusb_speak(dtusb *d, const char *text)
{
    dtusb_puts(d, text);
    /* DECtalk holds text until a clause boundary; Ctrl-K forces it out */
    dtusb_write(d, "\x0b", 1);
}

void dtusb_stop(dtusb *d)
{
    lock_on(&d->lock);
    d->stop_req = 1;
    d->inq_len = 0;
    lock_off(&d->lock);
}

size_t dtusb_read(dtusb *d, void *buf, size_t max)
{
    size_t n = 0;
    uint8_t *p = (uint8_t *)buf;
    while (n < max && d->rx_len) {
        p[n++] = d->rx[d->rx_head];
        d->rx_head = (d->rx_head + 1) % RX_RING;
        d->rx_len--;
    }
    return n;
}

void dtusb_set_index_callback(dtusb *d, dtusb_index_fn fn, void *user)
{
    d->index_fn = fn;
    d->index_user = user;
}

int dtusb_busy(dtusb *d)
{
    int pending;
    lock_on(&d->lock);
    pending = d->inq_len != 0 || d->stop_req || d->stop_again;
    lock_off(&d->lock);
    if (pending || imx1_uart_pending(&d->soc, UART_HOST)) return 1;
    if (imx1_irq_enabled(&d->soc, IMX1_INT_SSI_TX)) return 1;
    /* allow time for text processing before the first sample appears */
    return d->samples - d->last_active < DTUSB_SAMPLE_RATE / 4;
}

size_t dtusb_input_pending(dtusb *d)
{
    size_t n;
    lock_on(&d->lock);
    n = d->inq_len;
    lock_off(&d->lock);
    return n + imx1_uart_unsent(&d->soc, UART_HOST);
}

uint64_t dtusb_sample_position(const dtusb *d) { return d->samples; }
