/*
 * imx1.c - Freescale i.MX1 system-on-chip model for libdtusb
 */
#include "imx1.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>

#define BLK_WDT   0x01
#define BLK_TIM1  0x02
#define BLK_TIM2  0x03
#define BLK_UART1 0x06
#define BLK_UART2 0x07
#define BLK_SSI   0x18
#define BLK_CRM   0x1b
#define BLK_GPIO  0x1c
#define BLK_AITC  0x23

/* Clocks. The firmware sets PCDR = 0x002100B0, so PERCLK1 is the 96 MHz
 * system PLL undivided; the same PLL gives PERCLK3 = 96 MHz / 34, which
 * matches the sample rate measured on a real unit. */
#define PERCLK1_HZ 96000000u
#define CLK32_HZ   32768u

void imx1_logf(imx1 *s, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (s->on_log) s->on_log(s->user, buf);
}

static inline uint64_t now(imx1 *s) { return s->cpu.cycles; }

/* ------------------------------------------------------------------ */
/* AITC                                                                 */

static int src_priority(imx1 *s, int n)
{
    return (int)((s->nipri[7 - n / 8] >> ((n % 8) * 4)) & 15);
}

static uint64_t aitc_pending(imx1 *s)
{
    uint64_t en = ((uint64_t)s->intenable[0] << 32) | s->intenable[1];
    uint64_t frc = ((uint64_t)s->intfrc[0] << 32) | s->intfrc[1];
    return (s->lines | frc) & en;
}

static uint64_t aitc_fast_mask(imx1 *s)
{
    return ((uint64_t)s->inttype[0] << 32) | s->inttype[1];
}

static uint64_t aitc_normal_pending(imx1 *s)
{
    uint64_t p = aitc_pending(s) & ~aitc_fast_mask(s);
    int lvl = (int)(s->nimask & 0x1f);
    if (p && lvl < 16) { /* mask sources at or below the NIMASK level */
        for (int n = 0; n < 64; n++)
            if ((p >> n) & 1)
                if (src_priority(s, n) <= lvl) p &= ~(1ull << n);
    }
    return p;
}

static void update_irq(imx1 *s)
{
    uint64_t p = aitc_pending(s);
    uint64_t fast = p & aitc_fast_mask(s);
    arm_set_fiq(&s->cpu, fast != 0);
    arm_set_irq(&s->cpu, aitc_normal_pending(s) != 0);
}

static void set_line(imx1 *s, int src, int level)
{
    uint64_t bit = 1ull << src;
    uint64_t old = s->lines;
    if (level) s->lines |= bit; else s->lines &= ~bit;
    if (old != s->lines) update_irq(s);
}

int imx1_irq_enabled(imx1 *s, int src)
{
    uint64_t en = ((uint64_t)s->intenable[0] << 32) | s->intenable[1];
    return (int)((en >> src) & 1);
}

static uint32_t aitc_read(imx1 *s, uint32_t off)
{
    switch (off) {
    case 0x00: return s->intcntl;
    case 0x04: return s->nimask;
    case 0x10: return s->intenable[0];
    case 0x14: return s->intenable[1];
    case 0x18: return s->inttype[0];
    case 0x1c: return s->inttype[1];
    case 0x40: { /* NIVECSR */
        uint64_t p = aitc_normal_pending(s);
        int best = -1, bp = -1;
        for (int n = 63; n >= 0; n--) {
            if ((p >> n) & 1) {
                int pr = src_priority(s, n);
                if (pr > bp) { bp = pr; best = n; }
            }
        }
        if (best < 0) return 0xffffffffu;
        return ((uint32_t)best << 16) | (uint32_t)bp;
    }
    case 0x44: { /* FIVECSR */
        uint64_t p = aitc_pending(s) & aitc_fast_mask(s);
        for (int n = 63; n >= 0; n--)
            if ((p >> n) & 1) return (uint32_t)n;
        return 0xffffffffu;
    }
    case 0x48: return (uint32_t)(s->lines >> 32);
    case 0x4c: return (uint32_t)s->lines;
    case 0x50: return s->intfrc[0];
    case 0x54: return s->intfrc[1];
    case 0x58: return (uint32_t)(aitc_normal_pending(s) >> 32);
    case 0x5c: return (uint32_t)aitc_normal_pending(s);
    case 0x60: return (uint32_t)((aitc_pending(s) & aitc_fast_mask(s)) >> 32);
    case 0x64: return (uint32_t)(aitc_pending(s) & aitc_fast_mask(s));
    default:
        if (off >= 0x20 && off < 0x40) return s->nipri[(off - 0x20) / 4];
        return 0;
    }
}

static void aitc_write(imx1 *s, uint32_t off, uint32_t v)
{
    switch (off) {
    case 0x00: s->intcntl = v; break;
    case 0x04: s->nimask = v & 0x1f; break;
    case 0x08: /* INTENNUM */
        if ((v & 63) >= 32) s->intenable[0] |= 1u << ((v & 63) - 32);
        else s->intenable[1] |= 1u << (v & 31);
        break;
    case 0x0c: /* INTDISNUM */
        if ((v & 63) >= 32) s->intenable[0] &= ~(1u << ((v & 63) - 32));
        else s->intenable[1] &= ~(1u << (v & 31));
        break;
    case 0x10: s->intenable[0] = v; break;
    case 0x14: s->intenable[1] = v; break;
    case 0x18: s->inttype[0] = v; break;
    case 0x1c: s->inttype[1] = v; break;
    case 0x50: s->intfrc[0] = v; break;
    case 0x54: s->intfrc[1] = v; break;
    default:
        if (off >= 0x20 && off < 0x40) s->nipri[(off - 0x20) / 4] = v;
        break;
    }
    update_irq(s);
}

/* ------------------------------------------------------------------ */
/* GPT timers                                                           */

static double gpt_cycles_per_tick(imx1 *s, imx1_gpt *t)
{
    if (!(t->tctl & 1)) return 0;
    uint32_t src = (t->tctl >> 1) & 7;
    double hz;
    switch (src) {
    case 0: return 0;
    case 1: hz = PERCLK1_HZ; break;
    case 2: hz = PERCLK1_HZ / 16.0; break;
    case 3: hz = PERCLK1_HZ; break; /* TIN: not connected, assume PERCLK1 */
    default: hz = CLK32_HZ; break;
    }
    hz /= (double)((t->tprer & 0xff) + 1);
    return (double)s->cpu_hz / hz;
}

/* bring counter up to date, processing compare events */
static void gpt_sync(imx1 *s, int i)
{
    imx1_gpt *t = &s->gpt[i];
    uint64_t n = now(s);
    double cpt = gpt_cycles_per_tick(s, t);
    if (cpt <= 0) { t->last_sync = n; t->frac = 0; return; }
    uint64_t elapsed = n - t->last_sync + t->frac;
    uint64_t cpt_i = (uint64_t)(cpt + 0.5);
    if (cpt_i == 0) cpt_i = 1;
    uint64_t ticks = elapsed / cpt_i;
    t->frac = elapsed % cpt_i;
    t->last_sync = n;
    if (!ticks) return;
    uint32_t tcn = t->tcn_base;
    uint32_t cmp = t->tcmp;
    /* distance to compare: counter reaches cmp after (cmp - tcn) ticks */
    uint64_t to_cmp = (uint32_t)(cmp - tcn);
    if (to_cmp == 0) to_cmp = 0x100000000ull;
    if (ticks >= to_cmp) {
        t->tstat |= 1;
        if (!(t->tctl & 0x100)) { /* restart mode: counter resets after compare */
            uint64_t period = (uint64_t)cmp + 1;
            uint64_t rem = (ticks - to_cmp);
            tcn = (uint32_t)(rem % period);
        } else {
            tcn = (uint32_t)(tcn + ticks);
        }
    } else {
        tcn = (uint32_t)(tcn + ticks);
    }
    t->tcn_base = tcn;
    set_line(s, i == 0 ? IMX1_INT_TIM1 : IMX1_INT_TIM2, (t->tstat & 1) && (t->tctl & 0x10));
}

/* cycles until next compare event, or UINT64_MAX */
static uint64_t gpt_next_event(imx1 *s, int i)
{
    imx1_gpt *t = &s->gpt[i];
    double cpt = gpt_cycles_per_tick(s, t);
    if (cpt <= 0 || !(t->tctl & 0x10)) return UINT64_MAX;
    uint64_t cpt_i = (uint64_t)(cpt + 0.5);
    if (!cpt_i) cpt_i = 1;
    uint64_t to_cmp = (uint32_t)(t->tcmp - t->tcn_base);
    if (to_cmp == 0) to_cmp = 0x100000000ull;
    uint64_t c = to_cmp * cpt_i;
    return c > t->frac ? c - t->frac : 1;
}

static uint32_t gpt_read(imx1 *s, int i, uint32_t off)
{
    imx1_gpt *t = &s->gpt[i];
    gpt_sync(s, i);
    switch (off) {
    case 0x00: return t->tctl;
    case 0x04: return t->tprer;
    case 0x08: return t->tcmp;
    case 0x0c: return t->tcr;
    case 0x10: return t->tcn_base;
    case 0x14: return t->tstat;
    default: return 0;
    }
}

static void gpt_write(imx1 *s, int i, uint32_t off, uint32_t v)
{
    imx1_gpt *t = &s->gpt[i];
    gpt_sync(s, i);
    switch (off) {
    case 0x00:
        if (v & 0x8000) { /* software reset */
            memset(t, 0, sizeof *t);
            t->last_sync = now(s);
            break;
        }
        if ((v & 1) && !(t->tctl & 1)) { t->tcn_base = 0; t->frac = 0; } /* enabling restarts counter */
        t->tctl = v & 0x1ff;
        break;
    case 0x04: t->tprer = v & 0xff; break;
    case 0x08:
        t->tcmp = v;
        if (!(t->tctl & 0x100)) { t->tcn_base = 0; t->frac = 0; } /* restart mode: write resets counter */
        break;
    case 0x14: t->tstat &= v; break; /* write 0 to clear */
    default: break;
    }
    set_line(s, i == 0 ? IMX1_INT_TIM1 : IMX1_INT_TIM2, (t->tstat & 1) && (t->tctl & 0x10));
}

/* ------------------------------------------------------------------ */
/* UART                                                                 */

static int uart_rxtl(imx1_uart *u)
{
    int t = (int)(u->ufcr & 0x3f);
    return t ? t : 1;
}

static void uart_update(imx1 *s, int i)
{
    imx1_uart *u = &s->uart[i];
    int rrdy = u->rx_count >= uart_rxtl(u);
    int rdr = u->rx_count > 0;
    int en = (u->ucr1 & 1) != 0;
    int rx_irq = en && (((u->ucr1 & (1u << 9)) && rrdy) || ((u->ucr4 & 1) && rdr));
    /* transmitter is modelled as infinitely fast: always ready / empty */
    int tx_irq = en && ((u->ucr1 & (1u << 13)) || (u->ucr1 & (1u << 6)) || (u->ucr4 & (1u << 3)));
    set_line(s, i == 0 ? IMX1_INT_UART1_RX : IMX1_INT_UART2_RX, rx_irq);
    set_line(s, i == 0 ? IMX1_INT_UART1_TX : IMX1_INT_UART2_TX, tx_irq);
}

static int uart_cts_asserted(imx1_uart *u)
{
    /* device's CTS output: tells host it may send */
    if (u->ucr2 & (1u << 13)) { /* CTSC: receiver controls CTS */
        int ctstl = (int)((u->ucr4 >> 10) & 0x3f);
        if (ctstl == 0) ctstl = IMX1_UART_FIFO;
        return u->rx_count < ctstl;
    }
    return (u->ucr2 & (1u << 12)) != 0;
}

static uint32_t uart_read(imx1 *s, int i, uint32_t off)
{
    imx1_uart *u = &s->uart[i];
    switch (off) {
    case 0x00: {
        if (!u->rx_count) return 0;
        uint32_t v = u->rx[u->rx_head] | 0x8000u;
        u->rx_head = (u->rx_head + 1) % IMX1_UART_FIFO;
        u->rx_count--;
        uart_update(s, i);
        return v;
    }
    case 0x80: return u->ucr1;
    case 0x84: return u->ucr2 | 1; /* SRST reads back as 1 (reset complete) */
    case 0x88: return u->ucr3;
    case 0x8c: return u->ucr4;
    case 0x90: return u->ufcr;
    case 0x94: {
        uint32_t v = (1u << 13); /* TRDY */
        if (u->rts_from_host) v |= (1u << 14); /* RTSS */
        if (u->rx_count >= uart_rxtl(u)) v |= (1u << 9); /* RRDY */
        return v;
    }
    case 0x98: {
        uint32_t v = (1u << 14) | (1u << 3); /* TXFE, TXDC */
        if (u->rx_count) v |= 1; /* RDR */
        if (u->overrun) v |= 2;
        if (!u->rx_count) v |= (1u << 12); /* IDLE */
        return v;
    }
    case 0x9c: return u->uesc;
    case 0xa0: return u->utim;
    case 0xa4: return u->ubir;
    case 0xa8: return u->ubmr;
    case 0xac: return u->ubrc;
    case 0xd0: case 0xb4: {
        uint32_t v = u->uts & ~0x78u;
        v |= (1u << 6); /* TXEMPTY */
        if (!u->rx_count) v |= (1u << 5);
        if (u->rx_count == IMX1_UART_FIFO) v |= (1u << 3);
        return v;
    }
    default:
        if (off >= 0xb0 && off < 0xc0) return u->bipr[(off - 0xb0) / 4];
        if (off >= 0xc0 && off < 0xd0) return u->bmpr[(off - 0xc0) / 4];
        return 0;
    }
}

static void uart_write(imx1 *s, int i, uint32_t off, uint32_t v)
{
    imx1_uart *u = &s->uart[i];
    switch (off) {
    case 0x40:
        if ((u->ucr1 & 1) && (u->ucr2 & 4) && s->on_uart_tx) s->on_uart_tx(s->user, i, (uint8_t)v);
        break;
    case 0x80: u->ucr1 = v; break;
    case 0x84:
        u->ucr2 = v;
        if (!(v & 1)) { u->rx_count = 0; u->rx_head = 0; u->overrun = 0; }
        break;
    case 0x88: u->ucr3 = v; break;
    case 0x8c: u->ucr4 = v; break;
    case 0x90: u->ufcr = v; break;
    case 0x98: if (v & 2) u->overrun = 0; break;
    case 0x9c: u->uesc = v; break;
    case 0xa0: u->utim = v; break;
    case 0xa4: u->ubir = v; break;
    case 0xa8: u->ubmr = v; break;
    case 0xb4: case 0xd0: u->uts = v; break;
    default:
        if (off >= 0xb0 && off < 0xc0) u->bipr[(off - 0xb0) / 4] = v;
        else if (off >= 0xc0 && off < 0xd0) u->bmpr[(off - 0xc0) / 4] = v;
        break;
    }
    uart_update(s, i);
}

/* UART reference clock before RFDIV: PERCLK1. With the firmware's
 * UBIR/UBMR/RFDIV settings that is 19200 baud, the rate the EZ-USB uses
 * towards this UART (8051 Timer 2, RCAP2 = 0xFFD9). The 9600 baud in the
 * manual is the RS-232 port, which is on the 8051's other UART. */
#define UART_PERCLK_HZ ((double)PERCLK1_HZ)

/* cycles for one character on the line at the programmed baud rate */
static uint64_t uart_char_cycles(imx1 *s, const imx1_uart *u)
{
    static const int rfdiv[8] = { 6, 5, 4, 3, 2, 1, 7, 1 };
    double ref = UART_PERCLK_HZ / rfdiv[(u->ufcr >> 7) & 7];
    double baud = ref * ((u->ubir & 0xffff) + 1) / (16.0 * ((u->ubmr & 0xffff) + 1));
    if (baud < 300 || baud > 1000000) baud = 19200;
    int bits = 1 + ((u->ucr2 & (1u << 5)) ? 8 : 7) + ((u->ucr2 & (1u << 6)) ? 2 : 1)
             + ((u->ucr2 & (1u << 8)) ? 1 : 0);
    return (uint64_t)((double)s->cpu_hz * bits / baud);
}

/* deliver host bytes into the RX FIFO at the line rate, honouring CTS */
static void uart_pump(imx1 *s, int i)
{
    imx1_uart *u = &s->uart[i];
    if (!u->hostq_len || !(u->ucr1 & 1) || !(u->ucr2 & 2)) return;
    if (now(s) < u->next_rx) return;
    if (!uart_cts_asserted(u) || u->rx_count >= IMX1_UART_FIFO) {
        /* the host holds the next byte until CTS returns; check again soon */
        u->next_rx = now(s) + uart_char_cycles(s, u) / 16 + 1;
        return;
    }
    uint8_t b = u->hostq[u->hostq_head];
    u->hostq_head = (u->hostq_head + 1) % u->hostq_cap;
    u->hostq_len--;
    u->rx[(u->rx_head + u->rx_count) % IMX1_UART_FIFO] = b;
    u->rx_count++;
    u->next_rx = now(s) + uart_char_cycles(s, u);
    uart_update(s, i);
}

size_t imx1_uart_send(imx1 *s, int port, const void *data, size_t len)
{
    imx1_uart *u = &s->uart[port];
    if (u->hostq_len + len > u->hostq_cap) {
        size_t ncap = u->hostq_cap ? u->hostq_cap : 4096;
        while (ncap < u->hostq_len + len) ncap *= 2;
        uint8_t *nq = (uint8_t *)malloc(ncap);
        if (!nq) return 0;
        for (size_t k = 0; k < u->hostq_len; k++) nq[k] = u->hostq[(u->hostq_head + k) % u->hostq_cap];
        free(u->hostq);
        u->hostq = nq;
        u->hostq_cap = ncap;
        u->hostq_head = 0;
    }
    const uint8_t *p = (const uint8_t *)data;
    for (size_t k = 0; k < len; k++) u->hostq[(u->hostq_head + u->hostq_len + k) % u->hostq_cap] = p[k];
    u->hostq_len += len;
    return len;
}

size_t imx1_uart_pending(imx1 *s, int port)
{
    return s->uart[port].hostq_len + (size_t)s->uart[port].rx_count;
}

size_t imx1_uart_unsent(imx1 *s, int port)
{
    return s->uart[port].hostq_len;
}

/* ------------------------------------------------------------------ */
/* SSI                                                                  */

static int ssi_tfe(imx1_ssi *x)
{
    int wm = (int)(x->sfcsr & 15);
    if (wm == 0) wm = 1;
    return (IMX1_SSI_FIFO - x->tx_count) >= wm;
}

static void ssi_update(imx1 *s)
{
    imx1_ssi *x = &s->ssi;
    int on = (x->scsr & 0x100) && (x->scsr & 0x200);
    set_line(s, IMX1_INT_SSI_TX, on && (x->stcr & 0x100) && ssi_tfe(x));
}

static uint32_t ssi_read(imx1 *s, uint32_t off)
{
    imx1_ssi *x = &s->ssi;
    switch (off) {
    case 0x08: {
        uint32_t v = x->scsr & 0xff00u;
        if (ssi_tfe(x)) v |= 1;           /* TFE */
        if (x->underrun) v |= 1u << 4;    /* TUE */
        if (x->tx_count < IMX1_SSI_FIFO) v |= 1u << 6; /* TDE */
        return v;
    }
    case 0x0c: return x->stcr;
    case 0x10: return x->srcr;
    case 0x14: return x->stccr;
    case 0x18: return x->srccr;
    case 0x1c: return x->stsr;
    case 0x20: return (x->sfcsr & 0xffu) | ((uint32_t)x->tx_count << 8);
    case 0x24: return x->sor;
    default: return 0;
    }
}

static void ssi_write(imx1 *s, uint32_t off, uint32_t v)
{
    imx1_ssi *x = &s->ssi;
    switch (off) {
    case 0x00:
        if (x->tx_count < IMX1_SSI_FIFO) {
            x->tx[(x->tx_head + x->tx_count) % IMX1_SSI_FIFO] = (uint16_t)v;
            x->tx_count++;
        }
        x->underrun = 0;
        break;
    case 0x08:
        x->scsr = v & 0xff00u;
        if (!(v & 0x100)) { x->tx_count = 0; x->tx_head = 0; }
        break;
    case 0x0c: x->stcr = v; break;
    case 0x10: x->srcr = v; break;
    case 0x14: x->stccr = v; break;
    case 0x18: x->srccr = v; break;
    case 0x1c: x->stsr = v; break;
    case 0x20: x->sfcsr = v & 0xffu; break;
    case 0x24: x->sor = v; break;
    default: break;
    }
    ssi_update(s);
}

/* one I2S frame clock */
static void ssi_frame(imx1 *s)
{
    imx1_ssi *x = &s->ssi;
    int16_t w[2] = {0, 0};
    int on = (x->scsr & 0x100) && (x->scsr & 0x200);
    if (on) {
        int words = (int)((x->stccr >> 8) & 31) + 1;
        if (words > 2) words = 2;
        for (int k = 0; k < words; k++) {
            if (x->tx_count) {
                w[k] = (int16_t)x->tx[x->tx_head];
                x->tx_head = (x->tx_head + 1) % IMX1_SSI_FIFO;
                x->tx_count--;
            } else {
                x->underrun = 1;
                x->underruns++;
                if (s->log_unknown && x->underruns <= 64)
                    imx1_logf(s, "ssi underrun at frame %lu (word %d)", x->frames, k);
            }
        }
        if (words == 1) w[1] = w[0];
    }
    x->frames++;
    if (s->on_audio) s->on_audio(s->user, w[0], w[1]);
    ssi_update(s);
}

/* ------------------------------------------------------------------ */
/* GPIO                                                                 */

static uint32_t gpio_read(imx1 *s, uint32_t off)
{
    int port = (int)(off >> 8);
    uint32_t r = (off & 0xff);
    if (port > 3 || r >= 0x44) return 0;
    if (r == 0x24) { /* SSR: sample status = pin levels */
        uint32_t ddir = s->gpio[port][0];
        uint32_t dr = s->gpio[port][0x1c / 4];
        return (dr & ddir) | (s->gpio_in[port] & ~ddir);
    }
    if (r == 0x34) return s->gpio[port][r / 4]; /* ISR */
    return s->gpio[port][r / 4];
}

/* UDA1341TS: L3 bus decoder. Bytes go LSB first, sampled on L3CLOCK rising
 * edges; L3MODE low selects address mode, high selects data mode. */
static void codec_byte(imx1 *s, uint8_t b, int addr_mode)
{
    if (addr_mode) { s->codec.addr = b; return; }
    if ((s->codec.addr >> 2) != 0x05) return; /* not our device */
    s->codec.writes++;
    switch (s->codec.addr & 3) {
    case 0: /* DATA0 */
        switch (b >> 6) {
        case 0: s->codec.volume = b & 0x3f; break;
        case 1: s->codec.bass = (b >> 2) & 15; s->codec.treble = b & 3; break;
        case 2: s->codec.deemph = (b >> 3) & 3; s->codec.mute = (b >> 2) & 1; s->codec.mode = b & 3; break;
        default:
            if ((b & 0xe0) == 0xc0) s->codec.ext_addr = b & 7; /* extended address; data ignored */
            break;
        }
        break;
    case 2: /* STATUS */
        if (b & 0x80) s->codec.status1 = b; else s->codec.status0 = b;
        break;
    default: break;
    }
}

static void codec_pins(imx1 *s, uint32_t pins)
{
    uint32_t last = s->codec.last_pins;
    int mode = (pins >> 21) & 1;
    if (mode != (int)((last >> 21) & 1)) { s->codec.nbits = 0; s->codec.shift = 0; }
    s->codec.addr_mode = !mode;
    if (!((last >> 15) & 1) && ((pins >> 15) & 1)) {
        s->codec.shift |= (uint8_t)(((pins >> 23) & 1) << s->codec.nbits);
        if (++s->codec.nbits == 8) {
            codec_byte(s, s->codec.shift, !mode);
            s->codec.nbits = 0;
            s->codec.shift = 0;
        }
    }
    s->codec.last_pins = pins;
}

/* linear gain from DAC samples to the output jack, 1.0 = 0 dB: codec volume
 * and mute, plus the board's mute lines on port B (bit 26 = amplifier mute,
 * Ctrl-A m1/m0; bit 25 = codec mute, Ctrl-A m3/m2), active high */
double imx1_output_gain(imx1 *s)
{
    int v = s->codec.volume;
    uint32_t pb = s->gpio[1][0x1c / 4] & s->gpio[1][0];
    if (pb & ((1u << 26) | (1u << 25))) return 0.0;
    if (s->codec.mute || v >= 62) return 0.0;
    return v <= 1 ? 1.0 : pow(10.0, -(v - 1) / 20.0);
}

static void gpio_write(imx1 *s, uint32_t off, uint32_t v)
{
    int port = (int)(off >> 8);
    uint32_t r = (off & 0xff);
    if (port > 3 || r >= 0x44) return;
    if (r == 0x34) { s->gpio[port][r / 4] &= ~v; return; } /* w1c */
    s->gpio[port][r / 4] = v;
    if (port == 1 && r == 0x1c) codec_pins(s, v);
}

/* ------------------------------------------------------------------ */
/* Peripheral bus                                                       */

static uint32_t periph_read32(imx1 *s, uint32_t pa)
{
    uint32_t blk = (pa >> 12) & 0xff, off = pa & 0xfff;
    switch (blk) {
    case BLK_AITC: return aitc_read(s, off);
    case BLK_TIM1: return gpt_read(s, 0, off);
    case BLK_TIM2: return gpt_read(s, 1, off);
    case BLK_UART1: return uart_read(s, 0, off);
    case BLK_UART2: return uart_read(s, 1, off);
    case BLK_SSI: return ssi_read(s, off);
    case BLK_GPIO: return gpio_read(s, off);
    default: break;
    }
    uint32_t idx = (pa - IMX1_PERIPH_BASE) / 4;
    if (s->log_unknown && !(s->seen[idx] & 1)) {
        s->seen[idx] |= 1;
        imx1_logf(s, "read  unmodelled %08x = %08x (pc %08x)", pa, s->regs[idx], s->cpu.pc);
    }
    return s->regs[idx];
}

static void periph_write32(imx1 *s, uint32_t pa, uint32_t v)
{
    uint32_t blk = (pa >> 12) & 0xff, off = pa & 0xfff;
    switch (blk) {
    case BLK_AITC: aitc_write(s, off, v); return;
    case BLK_TIM1: gpt_write(s, 0, off, v); return;
    case BLK_TIM2: gpt_write(s, 1, off, v); return;
    case BLK_UART1: uart_write(s, 0, off, v); return;
    case BLK_UART2: uart_write(s, 1, off, v); return;
    case BLK_SSI: ssi_write(s, off, v); return;
    case BLK_GPIO: gpio_write(s, off, v); return;
    default: break;
    }
    uint32_t idx = (pa - IMX1_PERIPH_BASE) / 4;
    if (s->log_unknown && !(s->seen[idx] & 2)) {
        s->seen[idx] |= 2;
        imx1_logf(s, "write unmodelled %08x <- %08x (pc %08x)", pa, v, s->cpu.pc);
    }
    if (pa == 0x0021b004u) s->boots++; /* MPCTL0: only programmed by module reset code */
    s->regs[idx] = v;
}

static int is_data_reg(uint32_t pa)
{
    /* registers where narrow writes must not be merged */
    uint32_t blk = (pa >> 12) & 0xff, off = pa & 0xffc;
    return (blk == BLK_UART1 || blk == BLK_UART2) ? (off == 0x40 || off == 0x00)
         : (blk == BLK_SSI) ? (off == 0x00) : 0;
}

/* ------------------------------------------------------------------ */
/* NOR flash: AMD/JEDEC command set, 16-bit bus, 256 x 64 KiB sectors.
 * Program and erase complete instantly, so DQ7/DQ6 status polling simply
 * reads back the final data. */

#define FLASH_SECTOR (64u << 10)

static void flash_direct(imx1 *s, int on)
{
    /* array reads go straight to host memory; ID/CFI modes need the bus */
    s->cpu.regions[s->flash_region].size = on ? IMX1_FLASH_SIZE : 0;
    s->cpu.regions[s->flash_alias_region].size = on ? 0x00100000u : 0;
    arm_tlb_flush(&s->cpu);
}

static void flash_set_mode(imx1 *s, int mode)
{
    if (s->flash_mode == mode) return;
    s->flash_mode = mode;
    flash_direct(s, mode == 0);
}

static void flash_program16(imx1 *s, uint32_t off, uint16_t v)
{
    off &= IMX1_FLASH_SIZE - 2;
    uint16_t old;
    memcpy(&old, s->flash + off, 2);
    uint16_t nw = old & v; /* programming can only clear bits */
    if (nw != old) {
        memcpy(s->flash + off, &nw, 2);
        s->flash_dirty = 1;
    }
    if ((old & v) != v && s->flash_writes < 64)
        imx1_logf(s, "flash: program %04x over %04x at %08x (bits cannot be set)", v, old, IMX1_FLASH_BASE + off);
}

static void flash_erase(imx1 *s, uint32_t off, uint32_t len)
{
    memset(s->flash + off, 0xff, len);
    s->flash_dirty = 1;
    imx1_logf(s, "flash: erased %08x..%08x", IMX1_FLASH_BASE + off, IMX1_FLASH_BASE + off + len - 1);
}

static void flash_write(imx1 *s, uint32_t off, uint32_t v, int size)
{
    s->flash_writes++;
    if (size == 4) { /* split into two bus cycles */
        flash_write(s, off, v & 0xffff, 2);
        flash_write(s, off + 2, v >> 16, 2);
        return;
    }
    uint32_t wa = (off >> 1) & 0x7ff; /* word address bits used for command decode */
    uint8_t d = (uint8_t)v;
    switch (s->flash_state) {
    case 0:
        if (d == 0xf0) flash_set_mode(s, 0);
        else if (wa == 0x555 && d == 0xaa) s->flash_state = 1;
        else if (wa == 0x55 && d == 0x98) flash_set_mode(s, 2); /* CFI query */
        break;
    case 1:
        s->flash_state = (wa == 0x2aa && d == 0x55) ? 2 : 0;
        break;
    case 2:
        s->flash_state = 0;
        if (wa != 0x555) break;
        if (d == 0xa0) s->flash_state = 3;
        else if (d == 0x80) s->flash_state = 4;
        else if (d == 0x90) flash_set_mode(s, 1); /* autoselect */
        else if (d == 0xf0) flash_set_mode(s, 0);
        break;
    case 3:
        flash_program16(s, off, (uint16_t)v);
        s->flash_state = 0;
        break;
    case 4:
        s->flash_state = (wa == 0x555 && d == 0xaa) ? 5 : 0;
        break;
    case 5:
        s->flash_state = (wa == 0x2aa && d == 0x55) ? 6 : 0;
        break;
    case 6:
        if (d == 0x30) flash_erase(s, off & ~(FLASH_SECTOR - 1), FLASH_SECTOR);
        else if (d == 0x10 && wa == 0x555) flash_erase(s, 0, IMX1_FLASH_SIZE);
        s->flash_state = 0;
        break;
    }
}

static uint32_t flash_id_read(imx1 *s, uint32_t off)
{
    uint32_t w = (off >> 1) & 0xff;
    if (s->flash_mode == 1) { /* autoselect: AMD Am29LV128M */
        switch (w) {
        case 0x00: return 0x0001;
        case 0x01: return 0x227e;
        case 0x0e: return 0x2212;
        case 0x0f: return 0x2200;
        default: return 0;
        }
    }
    static const uint16_t cfi[] = { /* from word 0x10 */
        'Q', 'R', 'Y', 0x02, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x27, 0x36, 0x00, 0x00, 0x07, 0x07, 0x0a, 0x00, 0x01, 0x05, 0x04, 0x00,
        0x18, 0x02, 0x00, 0x05, 0x00, 0x01, 0xff, 0x00, 0x00, 0x01 };
    if (w >= 0x10 && w < 0x10 + sizeof cfi / sizeof cfi[0]) return cfi[w - 0x10];
    return 0;
}

static uint32_t bus_read(void *ctx, uint32_t pa, int size)
{
    imx1 *s = (imx1 *)ctx;
    if (s->flash_mode && (pa - IMX1_FLASH_BASE < IMX1_FLASH_SIZE || pa < 0x00100000u)) {
        uint32_t off = pa < 0x00100000u ? pa : pa - IMX1_FLASH_BASE;
        uint32_t v = flash_id_read(s, off & ~1u);
        if (size == 4) v |= flash_id_read(s, (off & ~3u) + 2) << 16;
        return v;
    }
    if (pa - IMX1_PERIPH_BASE < IMX1_PERIPH_SIZE) {
        uint32_t v = periph_read32(s, pa & ~3u);
        if (s->log_mmio) imx1_logf(s, "R %08x = %08x /%d pc=%08x", pa, v, size, s->cpu.pc);
        if (size == 4) return v;
        v >>= (pa & 3) * 8;
        return size == 2 ? (v & 0xffff) : (v & 0xff);
    }
    if (s->unmapped_reads++ < 32)
        imx1_logf(s, "read from unmapped %08x /%d (pc %08x)", pa, size, s->cpu.pc);
    return 0;
}

static void bus_write(void *ctx, uint32_t pa, uint32_t v, int size)
{
    imx1 *s = (imx1 *)ctx;
    if (pa - IMX1_PERIPH_BASE < IMX1_PERIPH_SIZE) {
        if (s->log_mmio) imx1_logf(s, "W %08x <- %08x /%d pc=%08x", pa, v, size, s->cpu.pc);
        if (size != 4 && !is_data_reg(pa)) {
            uint32_t sh = (pa & 3) * 8;
            uint32_t m = (size == 2 ? 0xffffu : 0xffu) << sh;
            uint32_t old = periph_read32(s, pa & ~3u);
            v = (old & ~m) | ((v << sh) & m);
        }
        periph_write32(s, pa & ~3u, v);
        return;
    }
    if (pa - IMX1_FLASH_BASE < IMX1_FLASH_SIZE || pa < 0x00100000u) {
        if (s->log_mmio)
            imx1_logf(s, "flash write %08x <- %08x /%d (pc %08x)", pa, v, size, s->cpu.pc);
        flash_write(s, pa < 0x00100000u ? pa : pa - IMX1_FLASH_BASE, v, size);
        return;
    }
    if (s->unmapped_writes++ < 32)
        imx1_logf(s, "write to unmapped %08x <- %08x /%d (pc %08x)", pa, v, size, s->cpu.pc);
}

/* ARM semihosting (SWI 0x123456) - the real device has no debugger, so the
 * firmware should not normally issue these; we log them for diagnostics. */
static int swi_hook(void *ctx, uint32_t num)
{
    imx1 *s = (imx1 *)ctx;
    if (num != 0x123456) return 0;
    arm_cpu *c = &s->cpu;
    uint32_t reason = c->r[0], arg = c->r[1];
    s->semihost_calls++;
    switch (reason) {
    case 0x03: {
        uint8_t ch = 0;
        arm_peek8(c, arg, &ch);
        if (ch == '\n' || s->semilen >= (int)sizeof s->semibuf - 1) {
            s->semibuf[s->semilen] = 0;
            imx1_logf(s, "semihost: %s", s->semibuf);
            s->semilen = 0;
        } else {
            s->semibuf[s->semilen++] = (char)ch;
        }
        return 1;
    }
    case 0x04: {
        char buf[256];
        int k = 0;
        uint8_t ch;
        while (k < 255 && arm_peek8(c, arg + (uint32_t)k, &ch) && ch) buf[k++] = (char)ch;
        buf[k] = 0;
        imx1_logf(s, "semihost: %s", buf);
        return 1;
    }
    case 0x05: { /* SYS_WRITE */
        uint32_t h = 0, buf = 0, len = 0;
        arm_peek32(c, arg, &h);
        arm_peek32(c, arg + 4, &buf);
        arm_peek32(c, arg + 8, &len);
        char tmp[256];
        uint32_t k;
        for (k = 0; k < len && k < 255; k++) { uint8_t ch = 0; arm_peek8(c, buf + k, &ch); tmp[k] = (char)ch; }
        tmp[k] = 0;
        imx1_logf(s, "semihost write(%u): %s", h, tmp);
        c->r[0] = 0;
        return 1;
    }
    case 0x18:
        imx1_logf(s, "semihost: exit/report exception %08x (lr %08x)", arg, c->r[14]);
        c->fault = 1;
        snprintf(c->fault_msg, sizeof c->fault_msg, "firmware exited via semihosting (%08x)", arg);
        c->r[0] = 0;
        return 1;
    default:
        imx1_logf(s, "semihost: call %#x arg %08x (lr %08x)", reason, arg, c->r[14]);
        c->r[0] = (uint32_t)-1;
        return 1;
    }
}

/* ------------------------------------------------------------------ */
/* Top level                                                            */

int imx1_init(imx1 *s)
{
    memset(s, 0, sizeof *s);
    if (arm_init(&s->cpu)) return -1;
    s->sdram = (uint8_t *)calloc(1, IMX1_SDRAM_SIZE);
    s->flash = (uint8_t *)malloc(IMX1_FLASH_SIZE);
    s->esram = (uint8_t *)calloc(1, IMX1_ESRAM_SIZE);
    s->bootrom = (uint8_t *)calloc(1, 0x1000);
    if (!s->sdram || !s->flash || !s->esram || !s->bootrom) { imx1_free(s); return -1; }
    memset(s->flash, 0xff, IMX1_FLASH_SIZE);

    s->cpu.bus_ctx = s;
    s->cpu.bus_read = bus_read;
    s->cpu.bus_write = bus_write;
    s->cpu.swi_hook = swi_hook;
    arm_add_region(&s->cpu, IMX1_SDRAM_BASE, IMX1_SDRAM_SIZE, s->sdram, 1);
    s->flash_region = s->cpu.nregions;
    arm_add_region(&s->cpu, IMX1_FLASH_BASE, IMX1_FLASH_SIZE, s->flash, 0);
    arm_add_region(&s->cpu, IMX1_ESRAM_BASE, IMX1_ESRAM_SIZE, s->esram, 1);
    /* "double map": CS0 is aliased at 0 */
    s->flash_alias_region = s->cpu.nregions;
    arm_add_region(&s->cpu, 0x00000000u, 0x00100000u, s->flash, 0);
    arm_add_region(&s->cpu, 0x00100000u, 0x1000u, s->bootrom, 0);

    s->cpu_hz = 100000000u;
    s->cpu.idle_detect = 1;
    s->sample_rate = 11025;
    s->gpio_in[0] = s->gpio_in[1] = s->gpio_in[2] = s->gpio_in[3] = 0xffffffffu;
    s->uart[0].rts_from_host = s->uart[1].rts_from_host = 1;
    s->nimask = 0x1f;
    return 0;
}

void imx1_free(imx1 *s)
{
    arm_free(&s->cpu);
    free(s->sdram);
    free(s->flash);
    free(s->esram);
    free(s->bootrom);
    free(s->uart[0].hostq);
    free(s->uart[1].hostq);
    s->sdram = s->flash = s->esram = s->bootrom = NULL;
}

int imx1_load_flash(imx1 *s, uint32_t offset, const void *data, size_t len)
{
    if (offset > IMX1_FLASH_SIZE || len > IMX1_FLASH_SIZE - offset) return -1;
    memcpy(s->flash + offset, data, len);
    arm_tlb_flush(&s->cpu);
    return 0;
}

void imx1_reset(imx1 *s, uint32_t pc)
{
    arm_reset(&s->cpu, pc);
    s->ssi.next_frame = s->cpu.cycles + s->cpu_hz / s->sample_rate;
    s->frame_acc = 0;
}

static void schedule_frame(imx1 *s)
{
    /* exact rational stepping: cpu_hz / sample_rate cycles per frame */
    s->frame_acc += s->cpu_hz;
    uint64_t step = s->frame_acc / s->sample_rate;
    s->frame_acc -= step * s->sample_rate;
    s->ssi.next_frame += step;
}

void imx1_run(imx1 *s, uint64_t cycles)
{
    uint64_t end = s->cpu.cycles + cycles;
    while (s->cpu.cycles < end && !s->cpu.fault) {
        uint64_t next = end;
        if (s->ssi.next_frame < next) next = s->ssi.next_frame;
        for (int i = 0; i < 2; i++) {
            uint64_t g = gpt_next_event(s, i);
            if (g != UINT64_MAX && s->cpu.cycles + g < next) next = s->cpu.cycles + g;
            imx1_uart *u = &s->uart[i];
            if (u->hostq_len && (u->ucr1 & 1)) {
                uint64_t t = u->next_rx > s->cpu.cycles ? u->next_rx : s->cpu.cycles + 1;
                if (t < next) next = t;
            }
        }
        if (next <= s->cpu.cycles) next = s->cpu.cycles + 1;
        arm_run(&s->cpu, next);
        if (s->cpu.idle_halt) { /* idle skip: resume after the event */
            s->cpu.halted = 0;
            s->cpu.idle_halt = 0;
        }

        uint64_t t = s->cpu.cycles;
        while (s->ssi.next_frame <= t) {
            ssi_frame(s);
            schedule_frame(s);
        }
        gpt_sync(s, 0);
        gpt_sync(s, 1);
        uart_pump(s, 0);
        uart_pump(s, 1);
    }
}
