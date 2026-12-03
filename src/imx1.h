/*
 * imx1.h - Freescale i.MX1 (MC9328MX1/MXL) system-on-chip model
 *
 * Only what the DECtalk USB firmware needs is modelled in detail:
 * AITC interrupt controller, GPT timers, UART1/2, SSI (audio out), GPIO,
 * and enough of CRM/SDRAMC/EIM/WDT to satisfy initialisation.
 */
#ifndef DTUSB_IMX1_H
#define DTUSB_IMX1_H

#include "arm.h"

#define IMX1_SDRAM_BASE 0x08000000u
#define IMX1_SDRAM_SIZE (32u << 20) /* DECtalk USB fits 32 MiB */
#define IMX1_FLASH_BASE 0x10000000u
#define IMX1_FLASH_SIZE (16u << 20)
#define IMX1_ESRAM_BASE 0x00300000u
#define IMX1_ESRAM_SIZE (128u << 10)
#define IMX1_PERIPH_BASE 0x00200000u
#define IMX1_PERIPH_SIZE 0x00025000u

/* interrupt source numbers */
#define IMX1_INT_UART2_TX 23
#define IMX1_INT_UART2_RX 24
#define IMX1_INT_UART1_TX 29
#define IMX1_INT_UART1_RX 30
#define IMX1_INT_SSI_TX 42
#define IMX1_INT_SSI_RX 44
#define IMX1_INT_TIM2 58
#define IMX1_INT_TIM1 59
#define IMX1_INT_WDT 63

#define IMX1_UART_FIFO 32
#define IMX1_SSI_FIFO 8

typedef void (*imx1_audio_fn)(void *user, int16_t left, int16_t right);
typedef void (*imx1_uart_tx_fn)(void *user, int port, uint8_t byte);
typedef void (*imx1_log_fn)(void *user, const char *msg);

typedef struct {
    uint32_t tctl, tprer, tcmp, tcr, tstat;
    uint32_t tcn_base;     /* counter value at last_sync */
    uint64_t last_sync;    /* cpu cycle at which tcn_base was valid */
    uint64_t frac;         /* sub-tick remainder (in cycles) */
} imx1_gpt;

typedef struct {
    uint32_t ucr1, ucr2, ucr3, ucr4, ufcr, uesc, utim, ubir, ubmr, ubrc, uts;
    uint32_t bipr[4], bmpr[4];
    uint16_t rx[IMX1_UART_FIFO];
    int rx_head, rx_count;
    int overrun;
    /* host side */
    uint8_t *hostq;        /* bytes waiting to be "sent" by the host */
    size_t hostq_cap, hostq_head, hostq_len;
    uint64_t next_rx;      /* cycle at which next host byte may arrive */
    int rts_from_host;     /* RTSS input */
} imx1_uart;

typedef struct {
    uint32_t scsr, stcr, srcr, stccr, srccr, stsr, sfcsr, sor;
    uint16_t tx[IMX1_SSI_FIFO];
    int tx_head, tx_count;
    int underrun;
    uint64_t next_frame;
    unsigned long frames, underruns;
} imx1_ssi;

typedef struct imx1 {
    arm_cpu cpu;
    uint8_t *sdram, *flash, *esram, *bootrom;

    uint64_t cpu_hz;         /* emulated instructions per second */
    uint32_t sample_rate;    /* SSI frame rate */
    uint64_t frame_cycles_num; /* cycles per frame = cpu_hz / sample_rate (fixed point) */
    uint64_t frame_acc;

    /* AITC */
    uint32_t intcntl, nimask, inttype[2], intenable[2], nipri[8], intfrc[2];
    uint64_t lines;          /* level of each source */

    imx1_gpt gpt[2];
    imx1_uart uart[2];
    imx1_ssi ssi;

    uint32_t gpio[4][0x44 / 4];
    uint32_t gpio_in[4];     /* external pin levels */

    uint32_t regs[IMX1_PERIPH_SIZE / 4]; /* backing store for unmodelled registers */

    /* flash command state */
    int flash_mode;          /* 0 = read array, 1 = autoselect, 2 = CFI */
    int flash_state;         /* command sequence position */
    int flash_dirty;         /* set whenever program/erase changes contents */
    int flash_region, flash_alias_region; /* indices in cpu.regions */
    unsigned long flash_writes;
    unsigned long boots;     /* speech-module starts seen (PLL programming) */

    /* Philips UDA1341TS codec on the L3 bus (GPIO port B: bit 23 = L3DATA,
     * bit 21 = L3MODE, bit 15 = L3CLOCK) */
    struct {
        uint32_t last_pins;
        int nbits, addr_mode;
        uint8_t shift, addr, ext_addr;
        uint8_t volume, bass, treble, mode, mute, deemph;
        uint8_t status0, status1;
        unsigned long writes;
    } codec;

    /* callbacks */
    void *user;
    imx1_audio_fn on_audio;
    imx1_uart_tx_fn on_uart_tx;
    imx1_log_fn on_log;

    /* diagnostics */
    int log_mmio;            /* log every peripheral access */
    int log_unknown;         /* log first access of unmodelled registers */
    uint8_t seen[IMX1_PERIPH_SIZE / 4];
    unsigned long semihost_calls, unmapped_reads, unmapped_writes;
    char semibuf[256];
    int semilen;
} imx1;

int  imx1_init(imx1 *s);
void imx1_free(imx1 *s);
/* Load a firmware image into flash at the given offset. */
int  imx1_load_flash(imx1 *s, uint32_t offset, const void *data, size_t len);
void imx1_reset(imx1 *s, uint32_t pc);
/* Advance emulation by the given number of CPU cycles. */
void imx1_run(imx1 *s, uint64_t cycles);
/* Queue bytes for a UART receiver (host -> device). Returns bytes accepted. */
size_t imx1_uart_send(imx1 *s, int port, const void *data, size_t len);
size_t imx1_uart_pending(imx1 *s, int port);
/* host bytes that have not reached the RX FIFO yet */
size_t imx1_uart_unsent(imx1 *s, int port);
void imx1_logf(imx1 *s, const char *fmt, ...);
int  imx1_irq_enabled(imx1 *s, int src);
/* linear gain from DAC samples to the output (codec volume, mute lines) */
double imx1_output_gain(imx1 *s);

#endif
