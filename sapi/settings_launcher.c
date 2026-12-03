/* dtusb_sapi_settings.exe: open the DECtalk USB SAPI settings window
 * without a console window appearing first.
 *
 * Adapted from Panthera Speech's settings_launcher.c, Copyright (c) 2026
 * Tamas Geczy, MIT License: see LICENSE-Panthera.txt.
 *
 * A batch file would mean a console window exists for a moment before
 * PowerShell's window does, and that flash steals focus from the window a
 * screen reader user is about to be placed in. This is a GUI program, so no
 * console is ever created: PowerShell runs with CREATE_NO_WINDOW, and the
 * first window that exists is the settings window itself. It runs
 * settings.ps1 from its own folder.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdline, int show)
{
    WCHAR dir[MAX_PATH], line[2 * MAX_PATH + 128];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);

    (void)inst;
    (void)prev;
    (void)cmdline;
    (void)show;
    if (!n || n >= MAX_PATH) return 1;
    while (n && dir[n - 1] != L'\\') n--;
    dir[n] = 0;
    wsprintfW(line,
              L"powershell.exe -NoProfile -ExecutionPolicy Bypass -STA "
              L"-WindowStyle Hidden -File \"%ssettings.ps1\"",
              dir);
    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    if (CreateProcessW(NULL, line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return 0;
    }
    return 1;
}
