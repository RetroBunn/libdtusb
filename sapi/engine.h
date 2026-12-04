/* The SAPI 5 engine of the DECtalk USB voices. */
#pragma once
#include <windows.h>

namespace dtusb_sapi {
/* Engine and class factory objects alive: the DLL may unload at zero. */
extern long g_objects;
/* Sentences given to the unit ahead of the one being spoken: 1. The test
 * sets it high to compare with the whole text at once. */
extern size_t g_lookahead;
/* A new engine, as the class factory hands it out. */
HRESULT create_engine(REFIID iid, void **out);
}
