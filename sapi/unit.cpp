/* The emulated DECtalk USB units behind the SAPI voices.
 *
 * Panthera Speech's SAPI driver, which this one is adapted from, runs its
 * engine in a separate 32-bit host process, because Apple's engine is
 * 32-bit only. libdtusb builds for both, so the units run here, in the
 * calling process, and an interruption is a stop rather than a new host.
 */
#include "unit.h"
#include "diagnostics.h"

namespace dtusb_sapi {
HANDLE g_turn;

static Unit *g_units[7];          /* by slot, 1-6 */
static const size_t CHUNK = 512;
/* A stop takes effect at once; a unit still busy after this much is not
 * going to settle, and is used as it is. */
static const unsigned SETTLE_CHUNKS = 10 * DTUSB_SAMPLE_RATE / CHUNK;

static void on_index(void *user, int index, uint64_t sample) {
    static_cast<Unit *>(user)->reached.push_back(std::make_pair(index, sample));
}

/* The path as the library's fopen takes it: in the ANSI code page, or in
 * its short (8.3) form when the code page lacks some of its characters. */
static bool narrow_path(const std::wstring &path, std::string &out) {
    for (int attempt = 0; attempt < 2; attempt++) {
        std::wstring p = path;
        if (attempt) {
            wchar_t shortPath[MAX_PATH];
            DWORD n = GetShortPathNameW(path.c_str(), shortPath, MAX_PATH);
            if (!n || n >= MAX_PATH) return false;
            p = shortPath;
        }
        BOOL lossy = FALSE;
        int n = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, p.c_str(), -1, 0, 0, 0, &lossy);
        if (n <= 0 || lossy) continue;
        out.assign((size_t)n, '\0');
        WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, p.c_str(), -1, &out[0], n, 0, 0);
        out.resize((size_t)n - 1);
        return true;
    }
    return false;
}

static void unit_close(int slot) {
    if (!g_units[slot]) return;
    dtusb_close(g_units[slot]->d);
    delete g_units[slot];
    g_units[slot] = 0;
}

Unit *unit_get(const std::wstring &firmware, int slot, bool filter) {
    if (slot < 1 || slot > 6) return 0;
    Unit *u = g_units[slot];
    if (u && _wcsicmp(u->firmware.c_str(), firmware.c_str()) != 0) {
        unit_close(slot);
        u = 0;
    }
    if (!u) {
        std::string path;
        if (!narrow_path(firmware, path)) {
            logline(L"unit %d: the firmware folder's name cannot be passed on: %.200s", slot, firmware.c_str());
            return 0;
        }
        dtusb_options o = {};
        o.flags = DTUSB_SKIP_GREETING | (filter ? DTUSB_ANALOG_FILTER : 0);
        o.firmware = path.c_str();
        o.language = (dtusb_language)slot;
        DWORD started = GetTickCount();
        dtusb *d = dtusb_open_ex(&o);
        if (!d) {
            logline(L"unit %d: did not start: %hs", slot, dtusb_last_error());
            return 0;
        }
        if (dtusb_get_language(d) != (dtusb_language)slot) {
            logline(L"unit %d: its module is not in %.200s", slot, firmware.c_str());
            dtusb_close(d);
            return 0;
        }
        u = new Unit();
        u->d = d;
        u->slot = slot;
        u->firmware = firmware;
        dtusb_set_index_callback(d, on_index, u);
        /* [phonemes] in text, for those who let commands through */
        static const char init[] = "[:phoneme arpabet speak on]";
        dtusb_write(d, init, sizeof init - 1);
        unit_settle(u, false);
        g_units[slot] = u;
        logline(L"unit %d: started in %lu ms", slot, (unsigned long)(GetTickCount() - started));
    }
    dtusb_set_output_filter(u->d, filter ? 1 : 0);
    return u;
}

void unit_settle(Unit *u, bool stop) {
    if (stop) dtusb_stop(u->d);
    int16_t discard[CHUNK];
    for (unsigned i = 0; i < SETTLE_CHUNKS && dtusb_busy(u->d); i++) dtusb_render(u->d, discard, CHUNK);
    u->reached.clear();
}

void units_init() {
    if (!g_turn) g_turn = CreateMutexW(0, FALSE, 0);
}

void units_close() {
    for (int slot = 1; slot <= 6; slot++) unit_close(slot);
}
}
