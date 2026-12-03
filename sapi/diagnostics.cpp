/* The DECtalk USB SAPI voices' diagnostic log.
 *
 * Adapted from Panthera Speech's SAPI driver (sapi/diagnostics.cpp),
 * Copyright (c) 2026 Tamas Geczy, MIT License: see sapi/README.md.
 *
 * Off unless somebody asks for it. A line per utterance is a line per
 * keystroke for a screen reader, and with the words in it, a running
 * transcript of whatever its owner reads, in a folder anything running as
 * them can open. So the Diagnostics setting defaults to 0: nothing written
 * and no file created. 1 writes the measurements (counts, bytes, flags,
 * which voice), and 2 adds a slice of the text, for the rare report that is
 * about particular words. Even then the file is capped, because a log nobody
 * turns off is a disk that fills.
 */
#include "diagnostics.h"
#include "settings.h"
#include <cstdio>
#include <cstdarg>

namespace dtusb_sapi {
static const DWORD LOG_CAP = 4u * 1024u * 1024u;

int diagLevel() {
    return (int)setting_dword(L"Diagnostics", 0);
}

void logline(const wchar_t *fmt, ...) {
    if (!diagLevel()) return;
    wchar_t path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"TEMP", path, MAX_PATH);
    if (!n || n >= MAX_PATH - 24) return;
    lstrcatW(path, L"\\dtusb_sapi.log");
    HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_ALWAYS, 0, 0);
    if (f == INVALID_HANDLE_VALUE) return;
    {   /* start over rather than grow without end */
        LARGE_INTEGER sz;
        if (GetFileSizeEx(f, &sz) && sz.QuadPart > (LONGLONG)LOG_CAP) {
            CloseHandle(f);
            f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, CREATE_ALWAYS, 0, 0);
            if (f == INVALID_HANDLE_VALUE) return;
        }
    }
    wchar_t line[512];
    va_list ap;
    va_start(ap, fmt);
    int len = _vsnwprintf_s(line, 512, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (len < 0) len = 511;
    char out[1600];
    int m = WideCharToMultiByte(CP_UTF8, 0, line, len, out, (int)sizeof out, 0, 0);
    SYSTEMTIME st;
    GetLocalTime(&st);
    char stamp[48];
    int sn = sprintf_s(stamp, sizeof stamp, "%02d:%02d:%02d.%03d [%lu] ", st.wHour, st.wMinute, st.wSecond,
                       st.wMilliseconds, (unsigned long)GetCurrentProcessId());
    DWORD w;
    WriteFile(f, stamp, sn, &w, 0);
    WriteFile(f, out, m, &w, 0);
    WriteFile(f, "\r\n", 2, &w, 0);
    CloseHandle(f);
}
}
