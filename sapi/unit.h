/* The emulated DECtalk USB units behind the SAPI voices. */
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include "dtusb.h"

namespace dtusb_sapi {
/* One voice speaks at a time in a process: a kernel mutex, so a voice waiting
 * for its turn is handed it the moment the one ahead lets go, and can still
 * wake to see whether it was cancelled. Everything below is used with it
 * held. */
extern HANDLE g_turn;
/* Creates g_turn; call once, before anything else here. */
void units_init();

/* A unit per language module, started on first use and kept running, so
 * speech starts at once. */
struct Unit {
    dtusb *d;
    int slot;
    std::wstring firmware;
    /* index marks the unit reached during the last render: (index, sample) */
    std::vector<std::pair<int, uint64_t> > reached;
};

/* The unit for the module in `slot` (1-6), with the modules in `firmware`
 * (a folder), started if need be; NULL if it cannot be (logged). */
Unit *unit_get(const std::wstring &firmware, int slot, bool filter);
/* Stop whatever it is saying (if `stop`) and run it until it is quiet,
 * discarding the sound, so nothing of it reaches the next utterance. */
void unit_settle(Unit *u, bool stop);
/* Close every unit; for when no engine is left and the DLL may unload. */
void units_close();
}
