/*
 * full_speed.h - ask Windows to run the calling thread at full speed
 *
 * Windows 11 runs work it takes for the background in "efficiency mode":
 * on a hybrid processor, on the efficiency cores at low speed. A screen
 * reader, or a program with no window in front, can be treated so, and
 * there the emulated unit made sound at 2.5 times real time instead of 40,
 * fell behind, and crackled. A thread that renders the unit's sound calls
 * this once, when it starts. SetThreadInformation is looked up rather than
 * linked, as Windows 7 lacks it; Windows that do not know the request ignore
 * it. (The SAPI engine, which speaks on SAPI's own thread, does the same
 * while it speaks and hands the choice back afterwards: sapi/engine.cpp.)
 */
#ifndef FULL_SPEED_H
#define FULL_SPEED_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

static void full_speed(void)
{
    /* THREAD_POWER_THROTTLING_STATE and ThreadPowerThrottling (3), defined
     * here for headers that lack them */
    struct {
        ULONG Version, ControlMask, StateMask;
    } s = { 1, 1, 0 }; /* version 1; execution speed: not throttled */
    typedef BOOL(WINAPI * set_info)(HANDLE, int, LPVOID, DWORD);
    HMODULE k = GetModuleHandleA("kernel32.dll");
    set_info set = k ? (set_info)(void (*)(void))GetProcAddress(k, "SetThreadInformation") : NULL;
    if (set) set(GetCurrentThread(), 3, &s, sizeof s);
}

#endif
