/*
 * apitest.c - regression checks for the public libdtusb API.
 *   apitest path/to/DTUUSENG.BIN [directory-with-all-modules]
 */
#include "../include/dtusb.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL: " __VA_ARGS__); printf("\n"); } \
                              else { printf("ok:   " __VA_ARGS__); printf("\n"); } } while (0)

static int idx_seen[8];
static void on_idx(void *u, int i, uint64_t pos) { (void)u; (void)pos; if (i >= 0 && i < 8) idx_seen[i]++; }

static long nonzero(const int16_t *s, size_t n)
{
    long c = 0;
    for (size_t i = 0; i < n; i++) c += s[i] != 0;
    return c;
}

static size_t render_until_idle(dtusb *d, int16_t *buf, size_t cap)
{
    size_t total = 0;
    do {
        dtusb_render(d, buf + total, 1024);
        total += 1024;
    } while (dtusb_busy(d) && total + 1024 <= cap);
    return total;
}

static double rms(const int16_t *s, size_t n)
{
    double e = 0;
    for (size_t i = 0; i < n; i++) e += (double)s[i] * s[i];
    return n ? sqrt(e / n) : 0;
}

static size_t read_reply(dtusb *d, char *out, size_t max)
{
    size_t n = dtusb_read(d, out, max - 1);
    out[n] = 0;
    return n;
}

/* Extended (Ctrl-A / Ctrl-B) commands, with all six modules from `dir` */
static void extended_tests(const char *dir)
{
    static int16_t buf[DTUSB_SAMPLE_RATE * 12], ref[DTUSB_SAMPLE_RATE * 12];
    char rep[256];
    const char *nv = "apitest-settings.nv";
    remove(nv);

    dtusb_options o;
    memset(&o, 0, sizeof o);
    o.flags = DTUSB_SKIP_GREETING;
    o.firmware = dir;
    o.settings_file = nv;
    dtusb *d = dtusb_open_ex(&o);
    CHECK(d != NULL, "open module directory %s (%s)", dir, d ? "" : dtusb_last_error());
    if (!d) return;
    int all = 1;
    for (int l = 1; l <= 6; l++) all &= dtusb_has_language(d, (dtusb_language)l);
    CHECK(all, "all six language modules loaded");
    CHECK(dtusb_get_language(d) == DTUSB_LANG_US_ENGLISH, "starts in US English without a saved default");

    dtusb_write(d, "\x01\x02v", 3);
    dtusb_render(d, NULL, DTUSB_SAMPLE_RATE / 5);
    read_reply(d, rep, sizeof rep);
    CHECK(!strcmp(rep, "[:dtu200]"), "Ctrl-B v answers [:dtu200] (got \"%s\")", rep);
    dtusb_write(d, "\x01\x02?", 3);
    dtusb_render(d, NULL, DTUSB_SAMPLE_RATE / 5);
    CHECK(read_reply(d, rep, sizeof rep) == 6, "Ctrl-B ? answers 6 version bytes");

    /* pause / resume */
    dtusb_speak(d, "One two three four five six seven eight nine ten.");
    dtusb_render(d, buf, DTUSB_SAMPLE_RATE / 2);
    CHECK(nonzero(buf, DTUSB_SAMPLE_RATE / 2) > 0, "speech started before pause");
    dtusb_write(d, "\x0e", 1);
    dtusb_render(d, NULL, DTUSB_SAMPLE_RATE / 4);
    dtusb_render(d, buf, DTUSB_SAMPLE_RATE);
    CHECK(nonzero(buf, DTUSB_SAMPLE_RATE) == 0, "Ctrl-N pauses");
    dtusb_write(d, "\x0f", 1);
    dtusb_render(d, buf, DTUSB_SAMPLE_RATE);
    CHECK(nonzero(buf, DTUSB_SAMPLE_RATE) > 0, "Ctrl-O resumes");
    render_until_idle(d, buf, sizeof buf / sizeof *buf);

    /* codec volume: '0' is 8 dB below '9' */
    double lv[2];
    for (int k = 0; k < 2; k++) {
        dtusb_write(d, k ? "\x01v0" : "\x01v9", 3);
        dtusb_speak(d, "Volume test.");
        size_t n = render_until_idle(d, buf, sizeof buf / sizeof *buf);
        lv[k] = rms(buf, n);
    }
    double db = 20 * log10(lv[1] / lv[0]);
    CHECK(db < -7.5 && db > -8.5, "Ctrl-A v0 is %.2f dB relative to v9", db);
    dtusb_write(d, "\x01v9", 3);

    /* amplifier mute */
    dtusb_write(d, "\x01m1", 3);
    dtusb_speak(d, "Muted.");
    size_t n = render_until_idle(d, buf, sizeof buf / sizeof *buf);
    CHECK(n > DTUSB_SAMPLE_RATE / 2 && nonzero(buf, n) == 0, "Ctrl-A m1 mutes the amplifier");
    dtusb_write(d, "\x01m0", 3);
    dtusb_speak(d, "Unmuted.");
    n = render_until_idle(d, buf, sizeof buf / sizeof *buf);
    CHECK(nonzero(buf, n) > 0, "Ctrl-A m0 unmutes");

    /* language select in the middle of a line: the text after it is spoken
     * by the new module exactly as if that module had been started */
    dtusb_write(d, "Hello. \x01l4", 10);
    dtusb_speak(d, "Bonjour, comment allez-vous?");
    n = render_until_idle(d, buf, sizeof buf / sizeof *buf);
    CHECK(dtusb_get_language(d) == DTUSB_LANG_FRENCH, "Ctrl-A l4 switches to %s",
          dtusb_language_name(dtusb_get_language(d)));
    {
        dtusb_options fo = o;
        fo.settings_file = NULL;
        fo.language = DTUSB_LANG_FRENCH;
        dtusb *f = dtusb_open_ex(&fo);
        dtusb_speak(f, "Bonjour, comment allez-vous?");
        size_t m = render_until_idle(f, ref, sizeof ref / sizeof *ref);
        dtusb_close(f);
        size_t first = 0, last = m;
        while (first < m && !ref[first]) first++;
        while (last > first && !ref[last - 1]) last--;
        int found = 0;
        for (size_t off = 0; last > first && off + (last - first) <= n && !found; off++)
            found = !memcmp(buf + off, ref + first, (last - first) * sizeof *buf);
        CHECK(found, "speech after the switch matches a French unit sample for sample");
    }

    /* saved default language survives a restart via the settings file */
    dtusb_write(d, "\x01ls5", 4);
    render_until_idle(d, buf, sizeof buf / sizeof *buf);
    CHECK(dtusb_get_language(d) == DTUSB_LANG_GERMAN, "Ctrl-A ls5 switches to German");
    dtusb_close(d);
    d = dtusb_open_ex(&o);
    CHECK(d && dtusb_get_language(d) == DTUSB_LANG_GERMAN, "saved default (German) used at next start");
    if (d) {
        dtusb_speak(d, "Guten Tag.");
        n = render_until_idle(d, buf, sizeof buf / sizeof *buf);
        CHECK(nonzero(buf, n) > DTUSB_SAMPLE_RATE / 4, "German module speaks after restart");
        dtusb_close(d);
    }
    remove(nv);
}

int main(int argc, char **argv)
{
    const char *fw = argc > 1 ? argv[1] : "DTUUSENG.BIN";
    static int16_t buf[DTUSB_SAMPLE_RATE * 4];

    CHECK(dtusb_open("no-such-file.bin", 0) == NULL && dtusb_last_error()[0], "missing file rejected (%s)", dtusb_last_error());
    {
        static uint8_t junk[0x2000];
        CHECK(dtusb_open_memory(junk, sizeof junk, 0) == NULL, "non-firmware image rejected");
    }

    dtusb *d = dtusb_open(fw, DTUSB_SKIP_GREETING);
    CHECK(d != NULL, "open %s", fw);
    if (!d) return 1;
    CHECK(dtusb_get_language(d) == DTUSB_LANG_US_ENGLISH, "language is %s", dtusb_language_name(dtusb_get_language(d)));
    CHECK(!dtusb_busy(d), "idle after silent boot");

    /* buffered text is not spoken until a clause boundary */
    dtusb_puts(d, "this has no terminator");
    dtusb_render(d, buf, DTUSB_SAMPLE_RATE);
    CHECK(nonzero(buf, DTUSB_SAMPLE_RATE) == 0, "unterminated text stays buffered");

    /* speak() forces it out, index marks come back */
    dtusb_set_index_callback(d, on_idx, NULL);
    dtusb_speak(d, " [:index mark 3]");
    size_t total = 0;
    long nz = 0;
    while (dtusb_busy(d) && total < sizeof buf / sizeof *buf) {
        dtusb_render(d, buf + total, 1024);
        total += 1024;
    }
    nz = nonzero(buf, total);
    CHECK(nz > DTUSB_SAMPLE_RATE / 2, "speak() produced %.2f s of audio", nz / (double)DTUSB_SAMPLE_RATE);
    CHECK(idx_seen[3] == 1, "index mark 3 reported once");
    {
        char rep[256] = {0};
        size_t n = dtusb_read(d, rep, sizeof rep - 1);
        CHECK(n > 0 && strstr(rep, "[:index 3]"), "reply stream carries [:index 3]");
    }

    /* stop() cuts speech short */
    dtusb_speak(d, "This is a long sentence that would take several seconds to say if nobody interrupted it.");
    dtusb_render(d, buf, DTUSB_SAMPLE_RATE / 2);
    CHECK(nonzero(buf, DTUSB_SAMPLE_RATE / 2) > 0, "long sentence started");
    dtusb_stop(d);
    dtusb_render(d, buf, DTUSB_SAMPLE_RATE / 4);
    dtusb_render(d, buf, DTUSB_SAMPLE_RATE);
    CHECK(nonzero(buf, DTUSB_SAMPLE_RATE) == 0, "silent after stop()");
    CHECK(!dtusb_busy(d), "not busy after stop()");

    /* still usable after stop */
    dtusb_speak(d, "Again.");
    dtusb_render(d, buf, DTUSB_SAMPLE_RATE);
    CHECK(nonzero(buf, DTUSB_SAMPLE_RATE) > 0, "speaks again after stop()");

    /* a screen reader stops and sends new text at once, before any render */
    dtusb_speak(d, "This is another long sentence that will be interrupted before it ends.");
    dtusb_render(d, buf, DTUSB_SAMPLE_RATE / 2);
    dtusb_stop(d);
    memset(idx_seen, 0, sizeof idx_seen);
    dtusb_speak(d, "[:index mark 4]New text.");
    render_until_idle(d, buf, DTUSB_SAMPLE_RATE * 4);
    CHECK(idx_seen[4] == 1, "text written right after stop() is spoken");

    /* stop() works at any moment. A Ctrl-C that reaches the firmware just as
     * it hands text on to its synthesizer can miss it, and the rest then
     * follows the next text. Stopping the texts below at every 64th sample
     * from 256 to 8192, a single Ctrl-C missed at these moments; stop() now
     * sends a second one. Each moment needs a fresh unit, as it depends on
     * the unit's exact state. */
    {
        static const struct { const char *text; unsigned at; } moments[] = {
            { "[:mode spell on]abcdefghijklmnopqrstuvwxyz[:mode spell off]", 1344 },
            { "[:mode spell on]abcdefghijklmnopqrstuvwxyz[:mode spell off]", 3584 },
            { "[:mode spell on]abcdefghijklmnopqrstuvwxyz[:mode spell off]", 3904 },
            { "[:mode spell on]abcdefghijklmnopqrstuvwxyz[:mode spell off]", 4096 },
            { "This is a long sentence that would take several seconds to say, "
              "if nobody interrupted it, which somebody will.", 3456 },
            { "This is a long sentence that would take several seconds to say, "
              "if nobody interrupted it, which somebody will.", 4480 },
        };
        const int count = (int)(sizeof moments / sizeof *moments);
        static int16_t s[DTUSB_SAMPLE_RATE * 12];
        const char *settings = "[:phoneme arpabet speak on][:mode spell off][:np][:rate 180]";
        char cat[128];
        int missed = 0, runs = 0;
        snprintf(cat, sizeof cat, "%scat", settings);
        for (; runs < count; runs++) {
            const size_t at = moments[runs].at;
            dtusb *x = dtusb_open(fw, DTUSB_SKIP_GREETING);
            if (!x) break;
            dtusb_speak(x, settings);
            render_until_idle(x, s, sizeof s / sizeof *s);
            dtusb_speak(x, "[:mode spell on]aBc[:mode spell off]");
            render_until_idle(x, s, sizeof s / sizeof *s);
            dtusb_speak(x, moments[runs].text);
            dtusb_render(x, NULL, at);
            dtusb_stop(x);
            dtusb_render(x, NULL, 128);
            dtusb_speak(x, cat);
            size_t n = render_until_idle(x, s, sizeof s / sizeof *s), first = n, last = 0;
            for (size_t i = 0; i < n; i++)
                if (abs(s[i]) > 300) { if (first == n) first = i; last = i; }
            if (first < n && last - first > DTUSB_SAMPLE_RATE * 4 / 10) {
                missed++;
                printf("      stopped %u samples in: %.2f s of audio after \"cat\"\n",
                       (unsigned)at, (last - first) / (double)DTUSB_SAMPLE_RATE);
            }
            dtusb_close(x);
        }
        CHECK(runs == count && !missed, "stop() stops speech where one Ctrl-C did not (%d of %d missed)", missed, runs);
    }

    /* deterministic: two fresh units give identical audio */
    {
        static int16_t a[DTUSB_SAMPLE_RATE * 2], b[DTUSB_SAMPLE_RATE * 2];
        dtusb *x = dtusb_open(fw, DTUSB_SKIP_GREETING), *y = dtusb_open(fw, DTUSB_SKIP_GREETING);
        dtusb_speak(x, "Determinism check.");
        dtusb_speak(y, "Determinism check.");
        dtusb_render(x, a, sizeof a / sizeof *a);
        dtusb_render(y, b, sizeof b / sizeof *b);
        CHECK(!memcmp(a, b, sizeof a) && nonzero(a, sizeof a / sizeof *a) > 0, "output is deterministic");
        dtusb_close(x);
        dtusb_close(y);
    }

    /* output filter: changes the sound, and switching it off again gives
     * back exactly the raw samples */
    {
        static int16_t a[DTUSB_SAMPLE_RATE * 2], b[DTUSB_SAMPLE_RATE * 2];
        const size_t half = DTUSB_SAMPLE_RATE;
        dtusb *x = dtusb_open(fw, DTUSB_SKIP_GREETING), *y = dtusb_open(fw, DTUSB_SKIP_GREETING | DTUSB_ANALOG_FILTER);
        CHECK(!dtusb_get_output_filter(x) && dtusb_get_output_filter(y), "DTUSB_ANALOG_FILTER sets the initial filter state");
        dtusb_speak(x, "Filter toggle check, filter toggle check.");
        dtusb_speak(y, "Filter toggle check, filter toggle check.");
        dtusb_render(x, a, half);
        dtusb_render(y, b, half);
        CHECK(memcmp(a, b, half * sizeof *a) != 0, "filter changes the output");
        dtusb_set_output_filter(y, 0);
        dtusb_render(x, a + half, half);
        dtusb_render(y, b + half, half);
        CHECK(!memcmp(a + half, b + half, half * sizeof *a) && nonzero(a + half, half) > 0,
              "switching the filter off mid-speech restores the raw samples");
        dtusb_close(x);
        dtusb_close(y);
    }

    /* an unloaded language must not crash the unit */
    dtusb_write(d, "\x01l5", 3);
    dtusb_speak(d, "Still here.");
    dtusb_render(d, buf, DTUSB_SAMPLE_RATE * 2);
    CHECK(dtusb_get_language(d) == DTUSB_LANG_US_ENGLISH && nonzero(buf, DTUSB_SAMPLE_RATE * 2) > 0,
          "selecting a language that is not loaded is ignored");

    dtusb_close(d);
    if (argc > 2) extended_tests(argv[2]);
    printf(failures ? "%d FAILURE(S)\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
