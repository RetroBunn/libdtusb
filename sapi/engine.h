/* The SAPI 5 engine of the DECtalk USB voices. */
#pragma once
#include <windows.h>

namespace dtusb_sapi {
/* Engine and class factory objects alive: the DLL may unload at zero. */
extern long g_objects;
/* A new engine, as the class factory hands it out. */
HRESULT create_engine(REFIID iid, void **out);
}
