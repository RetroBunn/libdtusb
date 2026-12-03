/*
 * dtrun - low-level debug harness: boots a DECtalk USB speech module on the
 * emulated i.MX1, optionally sends text to UART1, records SSI audio.
 */
#include "../src/imx1.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int16_t *audio;
static size_t naudio, capaudio;
static unsigned long nonzero;

static void on_audio(void *u, int16_t l, int16_t r)
{
    (void)u; (void)r;
    if (naudio == capaudio) {
        capaudio = capaudio ? capaudio * 2 : 1 << 20;
        audio = (int16_t *)realloc(audio, capaudio * sizeof *audio);
    }
    audio[naudio++] = l;
    if (l) nonzero++;
}

static void on_tx(void *u, int port, uint8_t b)
{
    (void)u;
    if (b >= 32 && b < 127) fprintf(stderr, "[uart%d tx] '%c'\n", port + 1, b);
    else fprintf(stderr, "[uart%d tx] %02x\n", port + 1, b);
}

static void on_log(void *u, const char *m)
{
    (void)u;
    fprintf(stderr, "[soc] %s\n", m);
}

static void write_wav(const char *path, const int16_t *s, size_t n, unsigned rate)
{
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    uint32_t data = (uint32_t)(n * 2);
    uint8_t h[44];
    memcpy(h, "RIFF", 4);
    uint32_t v = 36 + data; memcpy(h + 4, &v, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    v = 16; memcpy(h + 16, &v, 4);
    uint16_t w = 1; memcpy(h + 20, &w, 2);
    w = 1; memcpy(h + 22, &w, 2);
    v = rate; memcpy(h + 24, &v, 4);
    v = rate * 2; memcpy(h + 28, &v, 4);
    w = 2; memcpy(h + 32, &w, 2);
    w = 16; memcpy(h + 34, &w, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &data, 4);
    fwrite(h, 1, 44, f);
    fwrite(s, 2, n, f);
    fclose(f);
}

int main(int argc, char **argv)
{
    const char *fw = NULL, *text = NULL, *out = NULL;
    double secs = 2.0, boot = 1.0;
    int log_mmio = 0, log_unknown = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t") && i + 1 < argc) text = argv[++i];
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) secs = atof(argv[++i]);
        else if (!strcmp(argv[i], "-b") && i + 1 < argc) boot = atof(argv[++i]);
        else if (!strcmp(argv[i], "-m")) log_mmio = 1;
        else if (!strcmp(argv[i], "-q")) log_unknown = 0;
        else fw = argv[i];
    }
    if (!fw) { fprintf(stderr, "usage: dtrun firmware.bin [-t text] [-o out.wav] [-s secs] [-b bootsecs] [-m]\n"); return 1; }

    FILE *f = fopen(fw, "rb");
    if (!f) { perror(fw); return 1; }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *img = (uint8_t *)malloc((size_t)len);
    if (fread(img, 1, (size_t)len, f) != (size_t)len) { fprintf(stderr, "read error\n"); return 1; }
    fclose(f);

    static imx1 soc;
    if (imx1_init(&soc)) { fprintf(stderr, "init failed\n"); return 1; }
    soc.on_audio = on_audio;
    soc.on_uart_tx = on_tx;
    soc.on_log = on_log;
    soc.log_unknown = log_unknown;
    soc.log_mmio = log_mmio;
    uint32_t slot = 0x100000;
    {   /* find link base from reset code: "ldr r0,=label; sub r0,r0,r4" */
        uint32_t w0 = img[0] | img[1] << 8 | img[2] << 16 | (uint32_t)img[3] << 24;
        int32_t off = ((int32_t)(w0 << 8)) >> 6;
        long rst = 8 + off;
        for (long i = rst; i + 4 < len && i < rst + 0x400; i += 4) {
            uint32_t w = img[i] | img[i+1] << 8 | img[i+2] << 16 | (uint32_t)img[i+3] << 24;
            if (w == 0xe0400004u) {
                uint32_t l = img[i-4] | img[i-3] << 8 | img[i-2] << 16 | (uint32_t)img[i-1] << 24;
                long la = i - 4 + 8 + (l & 0xfff);
                uint32_t lit = img[la] | img[la+1] << 8 | img[la+2] << 16 | (uint32_t)img[la+3] << 24;
                slot = (lit - (uint32_t)i) & 0x00f00000u;
                break;
            }
        }
    }
    fprintf(stderr, "loading at flash offset %06x\n", slot);
    imx1_load_flash(&soc, slot, img, (size_t)len);
    imx1_reset(&soc, IMX1_FLASH_BASE + slot);

    clock_t t0 = clock();
    imx1_run(&soc, (uint64_t)(boot * soc.cpu_hz));
    fprintf(stderr, "boot: pc=%08x cpsr=%08x cycles=%llu undef=%u abort=%u\n", soc.cpu.pc, soc.cpu.cpsr,
            (unsigned long long)soc.cpu.cycles, soc.cpu.undef_count, soc.cpu.abort_count);
    fprintf(stderr, "irq enables H=%08x L=%08x\n", soc.intenable[0], soc.intenable[1]);
    for (int n = 0; n < 64; n++) {
        uint32_t h = 0;
        if (arm_peek32(&soc.cpu, 0x09000000u + 4u * (uint32_t)n, &h) && h)
            fprintf(stderr, "  vector[%d] = %08x\n", n, h);
    }
    if (text) {
        imx1_uart_send(&soc, 0, text, strlen(text));
        imx1_uart_send(&soc, 0, "\r\n", 2);
    }
    naudio = 0; nonzero = 0;
    imx1_run(&soc, (uint64_t)(secs * soc.cpu_hz));
    double el = (double)(clock() - t0) / CLOCKS_PER_SEC;
    fprintf(stderr, "end: pc=%08x cycles=%llu (%.1f MIPS host) frames=%lu underruns=%lu nonzero=%lu fault=%s\n",
            soc.cpu.pc, (unsigned long long)soc.cpu.cycles, soc.cpu.cycles / el / 1e6, soc.ssi.frames,
            soc.ssi.underruns, nonzero, soc.cpu.fault ? soc.cpu.fault_msg : "none");
    fprintf(stderr, "uart1 pending=%zu\n", imx1_uart_pending(&soc, 0));
    if (out) write_wav(out, audio, naudio, soc.sample_rate);
    imx1_free(&soc);
    return 0;
}
