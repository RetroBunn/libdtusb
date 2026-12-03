/* The DECtalk USB SAPI voices' diagnostic log: off unless asked for.
 *
 * Adapted from Panthera Speech's SAPI driver (sapi/diagnostics.h),
 * Copyright (c) 2026 Tamas Geczy, MIT License: see sapi/README.md.
 */
#pragma once
#include <windows.h>

namespace dtusb_sapi {
/* The Diagnostics setting: 0 (default) writes nothing and creates no file,
 * 1 records measurements, 2 also a slice of the spoken text. */
int diagLevel();
/* One line in %TEMP%\dtusb_sapi.log, if the log is on. */
void logline(const wchar_t *format, ...);
}
