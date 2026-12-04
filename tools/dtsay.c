/*
 * dtsay - speak text with the emulated DECtalk USB
 *
 *   dtsay "Hello, world."                    play through the sound card
 *   dtsay -o hello.wav "Hello, world."       write a WAV file
 *   dtsay -i                                 speak each line typed on stdin
 *   echo "[:np] Hi." | dtsay -o hi.wav       text from stdin
 */
#include "../include/dtusb.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <io.h>
#include <fcntl.h>
#include "full_speed.h"
#endif

static int verbose;
static uint64_t start_pos; /* sample position when the text was sent */

static void usage(void)
{
    fprintf(stderr,
        "usage: dtsay [options] [text ...]\n"
        "  -f, --firmware PATH  speech module image, or a directory of them\n"
        "                       (default: $DTUSB_FIRMWARE, else the current directory\n"
        "                       if it holds DTU*.BIN modules, else the program's)\n"
        "  -l, --language LANG  start in us, uk, cs (Castilian), la (Latin American),\n"
        "                       fr or de; default is the unit's saved default\n"
        "  -s, --settings FILE  keep the unit's flash settings (saved default\n"
        "                       language, user dictionary) in FILE between runs\n"
        "  -o, --output FILE    write a WAV file instead of playing\n"
        "      --raw            write raw 16-bit 11025 Hz mono PCM to stdout\n"
        "  -i, --interactive    speak each line read from stdin as it arrives\n"
        "  -g, --greeting       keep the power-on announcement\n"
        "  -a, --analog         emulate the unit's DAC (its measured output response)\n"
        "                       (in -i mode, a line \"/filter\" toggles this)\n"
        "  -e, --escapes        interpret \\n \\r \\v \\e \\xHH in the text\n"
        "  -v, --verbose        show replies from the unit (index marks etc.)\n"
        "Text is sent to the unit exactly as over its serial port, so DECtalk\n"
        "commands such as [:np] [:rate 300] [:index mark 5] work.\n");
}

static void on_index(void *user, int index, uint64_t pos)
{
    (void)user;
    if (verbose) fprintf(stderr, "index %d reached at %.3f s\n", index, (pos - start_pos) / (double)DTUSB_SAMPLE_RATE);
}

/* print device replies one per line ("[:index 5]", "[:power external]") */
static void drain_replies(dtusb *d)
{
    static char line[256];
    static size_t len;
    char buf[256];
    size_t n;
    while ((n = dtusb_read(d, buf, sizeof buf)) > 0) {
        if (!verbose) continue;
        for (size_t i = 0; i < n; i++) {
            unsigned char c = (unsigned char)buf[i];
            if (c == '\r' || c == '\n') {
                if (len) { fprintf(stderr, "reply: %.*s\n", (int)len, line); len = 0; }
                continue;
            }
            if (len < sizeof line - 4) {
                if (c >= 32 && c < 127) line[len++] = (char)c;
                else {
                    int k = snprintf(line + len, sizeof line - len, "<%02x>", c);
                    if (k > 0) len += (size_t)k;
                }
            }
            if (c == ']') { fprintf(stderr, "reply: %.*s\n", (int)len, line); len = 0; }
        }
    }
}

static char *unescape(const char *s)
{
    char *o = (char *)malloc(strlen(s) + 1), *p = o;
    while (*s) {
        if (*s != '\\' || !s[1]) { *p++ = *s++; continue; }
        s++;
        switch (*s) {
        case 'n': *p++ = '\n'; s++; break;
        case 'r': *p++ = '\r'; s++; break;
        case 'v': *p++ = '\v'; s++; break;
        case 'e': *p++ = 27; s++; break;
        case 'x': {
            int v = 0, k = 0;
            s++;
            while (k < 2 && isxdigit((unsigned char)*s)) { v = v * 16 + (isdigit((unsigned char)*s) ? *s - '0' : (tolower((unsigned char)*s) - 'a' + 10)); s++; k++; }
            *p++ = (char)v;
            break;
        }
        default: *p++ = *s++; break;
        }
    }
    *p = 0;
    return o;
}

static char *read_all(FILE *f)
{
    size_t cap = 4096, len = 0;
    char *b = (char *)malloc(cap);
    int c;
    while ((c = fgetc(f)) != EOF) {
        if (len + 1 >= cap) b = (char *)realloc(b, cap *= 2);
        b[len++] = (char)c;
    }
    b[len] = 0;
    return b;
}

static int file_exists(const char *p)
{
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

static const char *const module_files[] = {
    "DTUUSENG.BIN", "DTUUKENG.BIN", "DTUCSPAN.BIN", "DTULSPAN.BIN", "DTUFRNCH.BIN", "DTUGERMN.BIN"
};

/* `dir` ("" for the current directory, else ending in a separator) holds
 * at least one speech module */
static int has_modules(const char *dir)
{
    char path[1100];
    for (size_t i = 0; i < sizeof module_files / sizeof module_files[0]; i++) {
        snprintf(path, sizeof path, "%s%s", dir, module_files[i]);
        if (file_exists(path)) return 1;
    }
    return 0;
}

static const char *default_firmware(const char *argv0)
{
    static char buf[1024];
    const char *e = getenv("DTUSB_FIRMWARE");
    if (e && *e) return e;
    if (has_modules("")) return ".";
    const char *slash = strrchr(argv0, '/');
    const char *bs = strrchr(argv0, '\\');
    if (bs && (!slash || bs > slash)) slash = bs;
    if (slash && (size_t)(slash - argv0) < sizeof buf - 16) {
        memcpy(buf, argv0, (size_t)(slash - argv0 + 1));
        buf[slash - argv0 + 1] = 0;
        if (has_modules(buf)) return buf;
    }
    return ".";
}

static dtusb_language parse_language(const char *s)
{
    static const char *const codes[] = { "us", "uk", "cs", "la", "fr", "de" };
    for (int i = 0; i < 6; i++) {
        char digit[2] = { (char)('0' + i), 0 };
        if (!strcmp(s, codes[i]) || !strcmp(s, digit)) return (dtusb_language)(i + 1);
    }
    return DTUSB_LANG_UNKNOWN;
}

/* render until the unit falls silent */
static int16_t *render_all(dtusb *d, size_t *count)
{
    size_t cap = DTUSB_SAMPLE_RATE * 8, n = 0;
    int16_t *s = (int16_t *)malloc(cap * sizeof *s);
    const size_t chunk = DTUSB_SAMPLE_RATE / 20;
    do {
        if (n + chunk > cap) s = (int16_t *)realloc(s, (cap *= 2) * sizeof *s);
        dtusb_render(d, s + n, chunk);
        n += chunk;
        drain_replies(d);
    } while (dtusb_busy(d) && n < (size_t)DTUSB_SAMPLE_RATE * 3600);
    *count = n;
    return s;
}

static int write_wav(const char *path, const int16_t *s, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return -1; }
    uint32_t data = (uint32_t)(n * 2), v;
    uint16_t w;
    fwrite("RIFF", 1, 4, f); v = 36 + data; fwrite(&v, 4, 1, f);
    fwrite("WAVEfmt ", 1, 8, f); v = 16; fwrite(&v, 4, 1, f);
    w = 1; fwrite(&w, 2, 1, f); w = 1; fwrite(&w, 2, 1, f);
    v = DTUSB_SAMPLE_RATE; fwrite(&v, 4, 1, f); v = DTUSB_SAMPLE_RATE * 2; fwrite(&v, 4, 1, f);
    w = 2; fwrite(&w, 2, 1, f); w = 16; fwrite(&w, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    fwrite(s, 2, n, f);
    return fclose(f);
}

static size_t trim(const int16_t *s, size_t n)
{
    size_t last = 0;
    for (size_t i = 0; i < n; i++) if (s[i]) last = i + 1;
    size_t tail = DTUSB_SAMPLE_RATE / 10;
    return last + tail < n ? last + tail : n;
}

#ifdef _WIN32
/* ---- live playback via waveOut ---- */
#define NBUF 4
#define BUFLEN 1024

typedef struct {
    dtusb *d;
    volatile LONG eof;
} reader_ctx;

static DWORD WINAPI stdin_reader(LPVOID arg)
{
    reader_ctx *r = (reader_ctx *)arg;
    char line[4096];
    while (fgets(line, sizeof line, stdin)) {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
        if (!strcmp(line, "/filter")) {
            int on = !dtusb_get_output_filter(r->d);
            dtusb_set_output_filter(r->d, on);
            fprintf(stderr, "dtsay: output filter %s\n", on ? "on" : "off");
            continue;
        }
        dtusb_speak(r->d, line);
    }
    InterlockedExchange(&r->eof, 1);
    return 0;
}

static int play_live(dtusb *d, int interactive)
{
    full_speed(); /* even with its console window behind others */
    WAVEFORMATEX fmt = {0};
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 1;
    fmt.nSamplesPerSec = DTUSB_SAMPLE_RATE;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = 2;
    fmt.nAvgBytesPerSec = DTUSB_SAMPLE_RATE * 2;
    HANDLE ev = CreateEvent(NULL, FALSE, FALSE, NULL);
    HWAVEOUT wo;
    if (waveOutOpen(&wo, WAVE_MAPPER, &fmt, (DWORD_PTR)ev, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        fprintf(stderr, "dtsay: cannot open audio output\n");
        return 1;
    }
    static int16_t bufs[NBUF][BUFLEN];
    WAVEHDR hdr[NBUF];
    memset(hdr, 0, sizeof hdr);
    reader_ctx rc = { d, 0 };
    HANDLE th = NULL;
    if (interactive) th = CreateThread(NULL, 0, stdin_reader, &rc, 0, NULL);

    int idle_bufs = 0;
    for (;;) {
        int queued = 0;
        for (int i = 0; i < NBUF; i++) {
            if (hdr[i].dwFlags & WHDR_PREPARED) {
                if (!(hdr[i].dwFlags & WHDR_DONE)) { queued++; continue; }
                waveOutUnprepareHeader(wo, &hdr[i], sizeof hdr[i]);
            }
            int finished = interactive ? (rc.eof && !dtusb_busy(d)) : !dtusb_busy(d);
            if (finished) { if (++idle_bufs > NBUF) break; else continue; }
            idle_bufs = 0;
            dtusb_render(d, bufs[i], BUFLEN);
            drain_replies(d);
            hdr[i].lpData = (LPSTR)bufs[i];
            hdr[i].dwBufferLength = sizeof bufs[i];
            hdr[i].dwFlags = 0;
            waveOutPrepareHeader(wo, &hdr[i], sizeof hdr[i]);
            waveOutWrite(wo, &hdr[i], sizeof hdr[i]);
            queued++;
        }
        if (!queued) break;
        WaitForSingleObject(ev, 100);
    }
    waveOutReset(wo);
    for (int i = 0; i < NBUF; i++)
        if (hdr[i].dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(wo, &hdr[i], sizeof hdr[i]);
    waveOutClose(wo);
    CloseHandle(ev);
    if (th) { WaitForSingleObject(th, 1000); CloseHandle(th); }
    return 0;
}
#endif

int main(int argc, char **argv)
{
    const char *fw = NULL, *out = NULL, *settings = NULL;
    dtusb_language lang = DTUSB_LANG_UNKNOWN;
    int raw = 0, interactive = 0, greeting = 0, analog = 0, escapes = 0;
    size_t tcap = 1024, tlen = 0;
    char *text = (char *)calloc(1, tcap);
    int have_text = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if ((!strcmp(a, "-f") || !strcmp(a, "--firmware")) && i + 1 < argc) fw = argv[++i];
        else if ((!strcmp(a, "-o") || !strcmp(a, "--output")) && i + 1 < argc) out = argv[++i];
        else if ((!strcmp(a, "-s") || !strcmp(a, "--settings")) && i + 1 < argc) settings = argv[++i];
        else if ((!strcmp(a, "-l") || !strcmp(a, "--language")) && i + 1 < argc) {
            lang = parse_language(argv[++i]);
            if (!lang) { fprintf(stderr, "dtsay: unknown language %s (use us, uk, cs, la, fr, de)\n", argv[i]); return 2; }
        }
        else if (!strcmp(a, "--raw")) raw = 1;
        else if (!strcmp(a, "-i") || !strcmp(a, "--interactive")) interactive = 1;
        else if (!strcmp(a, "-g") || !strcmp(a, "--greeting")) greeting = 1;
        else if (!strcmp(a, "-a") || !strcmp(a, "--analog")) analog = 1;
        else if (!strcmp(a, "-e") || !strcmp(a, "--escapes")) escapes = 1;
        else if (!strcmp(a, "-v") || !strcmp(a, "--verbose")) verbose = 1;
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return 0; }
        else if (a[0] == '-' && a[1] && strcmp(a, "--")) { fprintf(stderr, "dtsay: unknown option %s\n", a); usage(); return 2; }
        else {
            if (!strcmp(a, "--") && i + 1 < argc) a = argv[++i];
            size_t l = strlen(a);
            while (tlen + l + 2 > tcap) text = (char *)realloc(text, tcap *= 2);
            if (have_text) text[tlen++] = ' ';
            memcpy(text + tlen, a, l);
            tlen += l;
            text[tlen] = 0;
            have_text = 1;
        }
    }
    if (!fw) fw = default_firmware(argv[0]);

    unsigned flags = (greeting ? 0 : DTUSB_SKIP_GREETING) | (analog ? DTUSB_ANALOG_FILTER : 0);
    dtusb_options opt;
    memset(&opt, 0, sizeof opt);
    opt.flags = flags;
    opt.firmware = fw;
    opt.language = lang;
    opt.settings_file = settings;
    dtusb *d = dtusb_open_ex(&opt);
    if (!d) {
        fprintf(stderr, "dtsay: %s\n", dtusb_last_error());
        return 1;
    }
    if (lang && dtusb_get_language(d) != lang) {
        fprintf(stderr, "dtsay: no %s module in %s\n", dtusb_language_name(lang), fw);
        dtusb_close(d);
        return 1;
    }
    if (verbose) {
        fprintf(stderr, "dtsay: running %s; loaded from %s:", dtusb_language_name(dtusb_get_language(d)), fw);
        for (int l = 1; l <= 6; l++)
            if (dtusb_has_language(d, (dtusb_language)l)) fprintf(stderr, " [%s]", dtusb_language_name((dtusb_language)l));
        fprintf(stderr, "\n");
    }
    dtusb_set_index_callback(d, on_index, NULL);
    start_pos = dtusb_sample_position(d);

    if (interactive) {
#ifdef _WIN32
        int rc = play_live(d, 1);
        dtusb_close(d);
        return rc;
#else
        fprintf(stderr, "dtsay: live playback is only built on Windows; use -o or --raw\n");
        return 1;
#endif
    }

    if (!have_text) { free(text); text = read_all(stdin); }
    if (escapes) { char *u = unescape(text); free(text); text = u; }
    dtusb_speak(d, text);

    int rc = 0;
    if (out || raw) {
        size_t n;
        int16_t *s = render_all(d, &n);
        n = trim(s, n);
        if (out) rc = write_wav(out, s, n) ? 1 : 0;
        else {
#ifdef _WIN32
            _setmode(_fileno(stdout), _O_BINARY);
#endif
            fwrite(s, 2, n, stdout);
        }
        if (verbose) fprintf(stderr, "dtsay: %.2f s of audio; now running %s\n", n / (double)DTUSB_SAMPLE_RATE, dtusb_language_name(dtusb_get_language(d)));
        free(s);
    } else {
#ifdef _WIN32
        rc = play_live(d, 0);
#else
        fprintf(stderr, "dtsay: live playback is only built on Windows; use -o or --raw\n");
        rc = 1;
#endif
    }
    dtusb_close(d);
    free(text);
    return rc;
}
