/*
 * dtusbapp - the emulated DECtalk USB, as a program with a window (Windows)
 *
 * The window is the unit: it is switched on while the program runs, and
 * its menus are what a real unit has to set by hand.
 *
 *   Firmware > Load Languages...   copy speech modules (DTU*.BIN) into the
 *                                  unit, as its firmware updater does, and
 *                                  switch it off and on with them
 *   Firmware > Reset               switch it off and on again
 *   Settings > Emulate the unit's DAC
 *                                  shape the sound as a real unit's DAC and
 *                                  analog output shape it, as measured
 *   Settings > Serial/USB switch   the unit's slide switch, live as on the
 *                                  real unit: in USB mode the unit is served
 *                                  over USB/IP and plugged in with
 *                                  usbip-win2; in serial mode it answers on
 *                                  the serial port
 *   Settings > Serial port         Off, or the port to answer on: one end of
 *                                  a virtual null-modem cable such as a
 *                                  com0com pair
 *
 * The modules live in %APPDATA%\libdtusb\modules; while that has none, the
 * unit runs from %ProgramData%\libdtusb, where the SAPI voices and the
 * drop-in DLLs keep theirs. The choices are kept in
 * %APPDATA%\libdtusb\dtusbapp.ini, and the unit's flash settings (saved
 * default language, user dictionary) in %LOCALAPPDATA%\libdtusb\dtusb.nv.
 *
 *   dtusbapp --headless [options]
 *
 * runs the unit without a window, for scripts and the tests, until its
 * standard input is closed (see usage()).
 */
#include "live.h"
#include "serial.h"
#include "usbip.h"
#include <commdlg.h>
#include <fcntl.h>
#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TITLE "DECtalk USB"
#define USBIP_ADDR "127.0.0.1"
#define USBIP_PORT 3240
#define MAX_PORTS 64

enum {
    IDM_LOAD = 101,
    IDM_RESET,
    IDM_EXIT,
    IDM_FILTER = 201,
    IDM_SERIAL,
    IDM_USB,
    IDM_PORT_OFF = 300,
    IDM_PORT_FIRST = 301,
    WM_APP_ATTACHED = WM_APP + 1, /* wParam: 1 plugged in, 0 not; lParam: message, malloc'd */
};

static const char *const MODULE_FILES[6] = {
    "DTUUSENG.BIN", "DTUUKENG.BIN", "DTUCSPAN.BIN", "DTULSPAN.BIN", "DTUFRNCH.BIN", "DTUGERMN.BIN",
};

static HWND window;
static HMENU mode_menu, port_menu;
static char ports[MAX_PORTS][64];
static int nports;

/* the choices, as kept in the ini file */
static int usb_mode, filter;
static char serial_port[64]; /* "" is Off */
static char ini_path[MAX_PATH], modules_dir[MAX_PATH], common_dir[MAX_PATH];

/* ------------------------------------------------------------------ */
/* Helpers                                                             */

static int has_modules(const char *dir)
{
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    snprintf(pattern, sizeof pattern, "%s%sDTU*.BIN", dir, dir[0] ? "\\" : "");
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    FindClose(h);
    return 1;
}

static int env_dir(const char *var, const char *sub, char *out, size_t cap)
{
    char v[MAX_PATH];
    DWORD n = GetEnvironmentVariableA(var, v, sizeof v);
    if (!n || n >= sizeof v) { out[0] = 0; return 0; }
    snprintf(out, cap, "%s\\%s", v, sub);
    return 1;
}

/* as the drop-in DLL: %LOCALAPPDATA%\libdtusb\dtusb.nv */
static const char *default_settings(void)
{
    static char path[MAX_PATH];
    if (!env_dir("LOCALAPPDATA", "libdtusb", path, sizeof path)) return NULL;
    CreateDirectoryA(path, NULL);
    strncat(path, "\\dtusb.nv", sizeof path - strlen(path) - 1);
    return path;
}

static dtusb_language parse_language(const char *s)
{
    static const char *const codes[] = { "us", "uk", "cs", "la", "fr", "de" };
    for (int i = 0; i < 6; i++)
        if (!_stricmp(s, codes[i])) return (dtusb_language)(i + 1);
    return DTUSB_LANG_UNKNOWN;
}

/* The program's own modules, or else the shared ones; NULL if neither. */
static const char *firmware_folder(void)
{
    if (has_modules(modules_dir)) return modules_dir;
    if (common_dir[0] && has_modules(common_dir)) return common_dir;
    return NULL;
}

static void message(const char *text, UINT icon)
{
    if (window) MessageBoxA(window, text, TITLE, MB_OK | icon);
}

/* ------------------------------------------------------------------ */
/* usbip-win2's usbip.exe                                              */

static int find_usbip(char *out, size_t cap)
{
    char pf[MAX_PATH];
    if (GetEnvironmentVariableA("ProgramFiles", pf, sizeof pf)) {
        snprintf(out, cap, "%s\\USBip\\usbip.exe", pf);
        if (GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES) return 1;
    }
    return SearchPathA(NULL, "usbip.exe", NULL, (DWORD)cap, out, NULL) != 0;
}

/* Runs usbip.exe with `args`, hidden; its output in `out`. -1 if it could
 * not be run, else its exit code. */
static int run_usbip(const char *args, char *out, size_t cap)
{
    char exe[MAX_PATH], line[MAX_PATH + 128];
    out[0] = 0;
    if (!find_usbip(exe, sizeof exe)) return -1;
    snprintf(line, sizeof line, "\"%s\" %s", exe, args);
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    if (!CreateProcessA(NULL, line, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        return -1;
    }
    CloseHandle(wr);
    size_t n = 0;
    DWORD got;
    char buf[512];
    while (ReadFile(rd, buf, sizeof buf, &got, NULL) && got)
        for (DWORD i = 0; i < got && n + 1 < cap; i++) out[n++] = buf[i];
    out[n] = 0;
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, 10000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
}

/* The port the unit is plugged into, from "usbip port": the "Port NN:" line
 * before its address. 0 if it is not plugged in. */
static int attached_port(void)
{
    char out[8192], addr[64];
    if (run_usbip("port", out, sizeof out) != 0) return 0;
    snprintf(addr, sizeof addr, "%s:%d/%s", USBIP_ADDR, USBIP_PORT, USBIP_BUSID);
    int current = 0;
    for (char *line = strtok(out, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        if (!strncmp(line, "Port ", 5)) current = atoi(line + 5); /* "Port 09" is 9, not octal */
        else if (strstr(line, addr)) return current;
    }
    return 0;
}

/* plugs the unit in, on a thread of its own: it can take a while */
static DWORD WINAPI attach_main(LPVOID arg)
{
    (void)arg;
    char out[4096], args[128], *text = NULL;
    int ok = 1;
    if (!attached_port()) {
        snprintf(args, sizeof args, "attach -r %s -b %s", USBIP_ADDR, USBIP_BUSID);
        int code = run_usbip(args, out, sizeof out);
        if (code) {
            ok = 0;
            text = (char *)malloc(sizeof out + 256);
            if (text) {
                if (code < 0)
                    snprintf(text, sizeof out + 256, "The unit could not be plugged in: usbip-win2's usbip.exe did not run.");
                else
                    snprintf(text, sizeof out + 256, "The unit could not be plugged in. usbip.exe said:\r\n\r\n%s", out);
            }
        }
    }
    if (window) {
        PostMessageA(window, WM_APP_ATTACHED, (WPARAM)ok, (LPARAM)text);
    } else {
        if (text) fprintf(stderr, "dtusbapp: %s\n", text);
        else live_log("plugged in with usbip-win2");
        free(text);
    }
    return 0;
}

static void unplug(void)
{
    int port = attached_port();
    if (port) {
        char out[1024], args[64];
        snprintf(args, sizeof args, "detach -p %d", port);
        run_usbip(args, out, sizeof out);
    }
}

/* ------------------------------------------------------------------ */
/* The unit                                                            */

/* The slide switch in its position: in USB mode the unit is served and
 * plugged in; in serial mode it answers on the serial port, if one is
 * chosen. */
static void apply_mode(void)
{
    if (usb_mode) {
        serial_close();
        if (!usbip_start(USBIP_ADDR, USBIP_PORT)) {
            message(usbip_error(), MB_ICONERROR);
            return;
        }
        char exe[MAX_PATH];
        if (!find_usbip(exe, sizeof exe)) {
            message("usbip-win2 is not installed, so the unit cannot be plugged in. Install it (see the README), "
                    "or plug the unit in with another USB/IP client, at 127.0.0.1, bus ID 1-1.",
                    MB_ICONWARNING);
            return;
        }
        HANDLE t = CreateThread(NULL, 0, attach_main, NULL, 0, NULL);
        if (t) CloseHandle(t);
    } else {
        if (usbip_attached()) unplug();
        usbip_stop();
        if (serial_port[0] && !serial_open(serial_port)) {
            char text[512];
            snprintf(text, sizeof text, "%s The serial port is set to Off.", serial_error());
            serial_port[0] = 0;
            WritePrivateProfileStringA("dtusbapp", "SerialPort", "", ini_path);
            message(text, MB_ICONERROR);
        }
    }
}

/* Switch the unit on, from its modules. */
static int power_on(void)
{
    const char *fw = firmware_folder();
    if (!fw) {
        message("There are no speech modules yet. Use Firmware, Load Languages, to load them: the DTU*.BIN files "
                "from the DECtalk USB firmware update package.",
                MB_ICONINFORMATION);
        return 0;
    }
    live_set_firmware(fw);
    live_set_filter(filter);
    if (!live_power(1)) {
        char text[512];
        snprintf(text, sizeof text, "The unit did not start: %s", dtusb_last_error());
        message(text, MB_ICONERROR);
        return 0;
    }
    if (!usb_mode) serial_power_on(1);
    return 1;
}

/* Firmware > Reset, and after loading modules: the volume wheel clicked off
 * and on. Whatever is plugged in or open stays so. */
static void power_cycle(void)
{
    live_power(0);
    power_on();
}

/* Firmware > Load Languages: the modules chosen, copied into the program's
 * own folder, which first gets the shared ones if it has none, so that the
 * unit does not lose them. */
static void load_languages(void)
{
    static char files[32768];
    files[0] = 0;
    OPENFILENAMEA ofn;
    memset(&ofn, 0, sizeof ofn);
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = window;
    ofn.lpstrFilter = "DECtalk USB speech modules (DTU*.BIN)\0DTU*.BIN\0All files\0*.*\0";
    ofn.lpstrFile = files;
    ofn.nMaxFile = sizeof files;
    ofn.lpstrTitle = "Load Languages: choose DECtalk USB speech modules";
    ofn.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_HIDEREADONLY;
    if (!GetOpenFileNameA(&ofn)) return;

    /* one file: its full path; several: the folder, then each name */
    char dir[MAX_PATH], chosen[64][MAX_PATH];
    int n = 0;
    const char *p = files + strlen(files) + 1;
    if (!*p) {
        snprintf(chosen[n++], MAX_PATH, "%s", files);
    } else {
        snprintf(dir, sizeof dir, "%s", files);
        for (; *p && n < 64; p += strlen(p) + 1) snprintf(chosen[n++], MAX_PATH, "%s\\%s", dir, p);
    }

    char parent[MAX_PATH];
    snprintf(parent, sizeof parent, "%s", modules_dir);
    char *slash = strrchr(parent, '\\');
    if (slash) *slash = 0;
    CreateDirectoryA(parent, NULL);
    CreateDirectoryA(modules_dir, NULL);
    if (!has_modules(modules_dir) && common_dir[0] && has_modules(common_dir)) {
        for (int m = 0; m < 6; m++) {
            char from[MAX_PATH], to[MAX_PATH];
            snprintf(from, sizeof from, "%s\\%s", common_dir, MODULE_FILES[m]);
            snprintf(to, sizeof to, "%s\\%s", modules_dir, MODULE_FILES[m]);
            if (GetFileAttributesA(from) != INVALID_FILE_ATTRIBUTES) CopyFileA(from, to, FALSE);
        }
    }

    char loaded[256] = "", skipped[1024] = "";
    for (int i = 0; i < n; i++) {
        const char *leaf = strrchr(chosen[i], '\\');
        leaf = leaf ? leaf + 1 : chosen[i];
        int m = 0;
        while (m < 6 && _stricmp(leaf, MODULE_FILES[m])) m++;
        if (m == 6) {
            strncat(skipped, "\r\n", sizeof skipped - strlen(skipped) - 1);
            strncat(skipped, leaf, sizeof skipped - strlen(skipped) - 1);
            continue;
        }
        char to[MAX_PATH];
        snprintf(to, sizeof to, "%s\\%s", modules_dir, MODULE_FILES[m]);
        if (!CopyFileA(chosen[i], to, FALSE)) {
            char text[MAX_PATH + 128];
            snprintf(text, sizeof text, "%s could not be copied (error %lu).", leaf, GetLastError());
            message(text, MB_ICONERROR);
            continue;
        }
        if (loaded[0]) strncat(loaded, ", ", sizeof loaded - strlen(loaded) - 1);
        strncat(loaded, dtusb_language_name((dtusb_language)(m + 1)), sizeof loaded - strlen(loaded) - 1);
    }
    if (skipped[0]) {
        char text[1400];
        snprintf(text, sizeof text,
                 "These are not DECtalk USB speech modules, and were left out:%s\r\n\r\nThe modules are DTUUSENG.BIN, "
                 "DTUUKENG.BIN, DTUCSPAN.BIN, DTULSPAN.BIN, DTUFRNCH.BIN and DTUGERMN.BIN.",
                 skipped);
        message(text, MB_ICONWARNING);
    }
    if (!loaded[0]) return;
    /* the firmware updater restarts the unit with what it has */
    int was_on = live_on();
    power_cycle();
    if (!was_on && live_on()) apply_mode();
}

/* ------------------------------------------------------------------ */
/* The window                                                          */

static void save_choices(void)
{
    WritePrivateProfileStringA("dtusbapp", "Mode", usb_mode ? "usb" : "serial", ini_path);
    WritePrivateProfileStringA("dtusbapp", "SerialPort", serial_port, ini_path);
    WritePrivateProfileStringA("dtusbapp", "HeadphoneFilter", filter ? "1" : "0", ini_path);
}

static HMENU build_menus(void)
{
    HMENU bar = CreateMenu(), firmware = CreatePopupMenu(), settings = CreatePopupMenu();
    mode_menu = CreatePopupMenu();
    port_menu = CreatePopupMenu();
    AppendMenuA(firmware, MF_STRING, IDM_LOAD, "&Load Languages...");
    AppendMenuA(firmware, MF_STRING, IDM_RESET, "&Reset");
    AppendMenuA(firmware, MF_SEPARATOR, 0, NULL);
    AppendMenuA(firmware, MF_STRING, IDM_EXIT, "E&xit");
    AppendMenuA(mode_menu, MF_STRING, IDM_SERIAL, "&Serial");
    AppendMenuA(mode_menu, MF_STRING, IDM_USB, "&USB");
    AppendMenuA(port_menu, MF_STRING, IDM_PORT_OFF, "&Off");
    AppendMenuA(settings, MF_STRING, IDM_FILTER, "Emulate t&he unit's DAC");
    AppendMenuA(settings, MF_POPUP, (UINT_PTR)mode_menu, "Serial/USB &switch");
    AppendMenuA(settings, MF_POPUP, (UINT_PTR)port_menu, "Serial &port");
    AppendMenuA(bar, MF_POPUP, (UINT_PTR)firmware, "&Firmware");
    AppendMenuA(bar, MF_POPUP, (UINT_PTR)settings, "&Settings");
    return bar;
}

/* the ports as Windows lists them now, the chosen one checked */
static void fill_port_menu(void)
{
    while (GetMenuItemCount(port_menu) > 1) DeleteMenu(port_menu, 1, MF_BYPOSITION);
    nports = serial_ports(ports, MAX_PORTS);
    int checked = IDM_PORT_OFF;
    for (int i = 0; i < nports; i++) {
        AppendMenuA(port_menu, MF_STRING, IDM_PORT_FIRST + i, ports[i]);
        if (!_stricmp(ports[i], serial_port)) checked = IDM_PORT_FIRST + i;
    }
    CheckMenuRadioItem(port_menu, IDM_PORT_OFF, IDM_PORT_FIRST + MAX_PORTS, checked, MF_BYCOMMAND);
}

static void choose_port(const char *name)
{
    if (!_stricmp(name, serial_port)) return;
    snprintf(serial_port, sizeof serial_port, "%s", name);
    save_choices();
    if (usb_mode) return; /* used once the switch is at Serial */
    serial_close();
    if (serial_port[0] && !serial_open(serial_port)) {
        char text[512];
        snprintf(text, sizeof text, "%s The serial port is set to Off.", serial_error());
        serial_port[0] = 0;
        save_choices();
        message(text, MB_ICONERROR);
    }
}

static void quit(void)
{
    if (usbip_attached()) unplug();
    usbip_stop();
    serial_close();
    live_shutdown(); /* saves the flash settings */
    save_choices();
}

static LRESULT CALLBACK window_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_INITMENUPOPUP:
        if ((HMENU)wp == port_menu) fill_port_menu();
        else if ((HMENU)wp == mode_menu)
            CheckMenuRadioItem(mode_menu, IDM_SERIAL, IDM_USB, usb_mode ? IDM_USB : IDM_SERIAL, MF_BYCOMMAND);
        else
            CheckMenuItem((HMENU)wp, IDM_FILTER, MF_BYCOMMAND | (filter ? MF_CHECKED : MF_UNCHECKED));
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == IDM_LOAD) load_languages();
        else if (id == IDM_RESET) {
            if (live_on()) power_cycle();
            else if (power_on()) apply_mode();
        } else if (id == IDM_EXIT) DestroyWindow(w);
        else if (id == IDM_FILTER) {
            filter = !filter;
            live_set_filter(filter);
            save_choices();
        } else if (id == IDM_SERIAL || id == IDM_USB) {
            int to_usb = id == IDM_USB;
            if (to_usb == usb_mode) return 0;
            usb_mode = to_usb;
            save_choices();
            /* the 8051 announces a move to USB while the unit runs */
            if (usb_mode && live_on()) live_write("U S B mode. \x0b", 14);
            apply_mode();
        } else if (id == IDM_PORT_OFF) choose_port("");
        else if (id >= IDM_PORT_FIRST && id < IDM_PORT_FIRST + nports) choose_port(ports[id - IDM_PORT_FIRST]);
        return 0;
    }
    case WM_APP_ATTACHED:
        /* said only if the switch is still at USB */
        if (lp && usb_mode) message((const char *)lp, MB_ICONWARNING);
        free((void *)lp);
        return 0;
    case WM_QUERYENDSESSION:
        return TRUE;
    case WM_ENDSESSION:
        if (wp) quit();
        return 0;
    case WM_DESTROY:
        quit();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(w, msg, wp, lp);
}

static int run_window(HINSTANCE inst, int show)
{
    /* one unit: a second start brings the first one's window forward */
    CreateMutexA(NULL, FALSE, "Local\\libdtusb-dtusbapp");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowA("libdtusb-dtusbapp", NULL);
        if (other) {
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        return 0;
    }

    char appdata[MAX_PATH];
    env_dir("APPDATA", "libdtusb", appdata, sizeof appdata);
    snprintf(ini_path, sizeof ini_path, "%s\\dtusbapp.ini", appdata);
    snprintf(modules_dir, sizeof modules_dir, "%s\\modules", appdata);
    env_dir("ProgramData", "libdtusb", common_dir, sizeof common_dir);
    CreateDirectoryA(appdata, NULL);

    char v[64];
    GetPrivateProfileStringA("dtusbapp", "Mode", "serial", v, sizeof v, ini_path);
    usb_mode = !_stricmp(v, "usb");
    GetPrivateProfileStringA("dtusbapp", "SerialPort", "", serial_port, sizeof serial_port, ini_path);
    filter = GetPrivateProfileIntA("dtusbapp", "HeadphoneFilter", 0, ini_path) != 0;

    live_options lo;
    memset(&lo, 0, sizeof lo);
    lo.greeting = 1;
    lo.sound = 1;
    lo.analog = filter;
    lo.settings = default_settings();
    lo.firmware = firmware_folder();
    if (!live_init(&lo)) return 1;

    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = window_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = "libdtusb-dtusbapp";
    RegisterClassA(&wc);
    window = CreateWindowExA(0, wc.lpszClassName, TITLE, WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX, CW_USEDEFAULT,
                             CW_USEDEFAULT, 420, 160, NULL, build_menus(), inst, NULL);
    if (!window) return 1;
    ShowWindow(window, show);
    UpdateWindow(window);

    if (power_on()) apply_mode();

    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Without a window                                                    */

static HANDLE headless_quit;

static void usage(void)
{
    fprintf(stderr,
        "usage: dtusbapp --headless [options]\n"
        "Runs the emulated DECtalk USB without a window, until standard input is\n"
        "closed (or Ctrl+C, from a console).\n"
        "  --mode serial|usb    the slide switch (default serial)\n"
        "  --serial PORT        in serial mode, answer on PORT (such as COM9); the\n"
        "                       program that speaks opens the other end of the pair\n"
        "  --port N             in USB mode, the TCP port to serve on (default 3240)\n"
        "  --listen ADDR        in USB mode, the address (default 127.0.0.1, this\n"
        "                       computer only)\n"
        "  --attach             in USB mode, plug the unit in with usbip-win2\n"
        "  -f, --firmware PATH  speech module image, or a directory of them\n"
        "                       (default: $DTUSB_FIRMWARE, else the current directory\n"
        "                       if it holds DTU*.BIN modules, else the program's)\n"
        "  -s, --settings FILE  keep the unit's flash settings (saved default\n"
        "                       language, user dictionary) in FILE; default\n"
        "                       %%LOCALAPPDATA%%\\libdtusb\\dtusb.nv, \"none\" keeps nothing\n"
        "  -l, --language LANG  start in us, uk, cs, la, fr or de instead of the\n"
        "                       unit's saved default\n"
        "  -q, --quiet          no power-on announcements\n"
        "  -a, --analog         emulate the unit's DAC (its measured output response)\n"
        "  -o, --output FILE    write the audio to a WAV file instead of playing it\n"
        "  -n, --no-sound       no sound at all (the unit still runs in real time)\n"
        "  -v, --verbose        show the traffic\n");
}

/* standard input closed: time to stop */
static DWORD WINAPI stdin_main(LPVOID arg)
{
    (void)arg;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    char buf[256];
    DWORD got;
    if (!in || in == INVALID_HANDLE_VALUE) return 0;
    while (ReadFile(in, buf, sizeof buf, &got, NULL) && got) {
    }
    SetEvent(headless_quit);
    return 0;
}

static BOOL WINAPI on_console(DWORD type)
{
    (void)type;
    SetEvent(headless_quit);
    return TRUE;
}

static const char *default_firmware(void)
{
    static char buf[MAX_PATH];
    if (GetEnvironmentVariableA("DTUSB_FIRMWARE", buf, sizeof buf) && buf[0]) return buf;
    if (has_modules("")) return ".";
    GetModuleFileNameA(NULL, buf, sizeof buf);
    char *slash = strrchr(buf, '\\');
    if (slash) *slash = 0;
    return has_modules(buf) ? buf : ".";
}

static int run_headless(int argc, char **argv)
{
    /* a program without a console still has the standard error it was given */
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    intptr_t fd2 = _get_osfhandle(2);
    if (err && err != INVALID_HANDLE_VALUE && (fd2 == -1 || fd2 == -2)) {
        int fd = _open_osfhandle((intptr_t)err, _O_TEXT);
        if (fd >= 0) _dup2(fd, 2);
    }
    setvbuf(stderr, NULL, _IONBF, 0);

    live_options lo;
    memset(&lo, 0, sizeof lo);
    lo.greeting = 1;
    lo.sound = 1;
    const char *addr = USBIP_ADDR, *port = NULL;
    int tcp_port = USBIP_PORT, attach = 0, verbose = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--headless")) continue;
        if (!strcmp(a, "--mode") && i + 1 < argc) {
            const char *m = argv[++i];
            if (!_stricmp(m, "usb")) usb_mode = 1;
            else if (!_stricmp(m, "serial")) usb_mode = 0;
            else { fprintf(stderr, "dtusbapp: --mode is serial or usb\n"); return 2; }
        }
        else if (!strcmp(a, "--serial") && i + 1 < argc) port = argv[++i];
        else if (!strcmp(a, "--port") && i + 1 < argc) tcp_port = atoi(argv[++i]);
        else if (!strcmp(a, "--listen") && i + 1 < argc) addr = argv[++i];
        else if (!strcmp(a, "--attach")) attach = 1;
        else if ((!strcmp(a, "-f") || !strcmp(a, "--firmware")) && i + 1 < argc) lo.firmware = argv[++i];
        else if ((!strcmp(a, "-s") || !strcmp(a, "--settings")) && i + 1 < argc) lo.settings = argv[++i];
        else if ((!strcmp(a, "-o") || !strcmp(a, "--output")) && i + 1 < argc) lo.wav = argv[++i];
        else if ((!strcmp(a, "-l") || !strcmp(a, "--language")) && i + 1 < argc) {
            lo.language = parse_language(argv[++i]);
            if (!lo.language) { fprintf(stderr, "dtusbapp: unknown language %s (use us, uk, cs, la, fr, de)\n", argv[i]); return 2; }
        }
        else if (!strcmp(a, "-q") || !strcmp(a, "--quiet")) lo.greeting = 0;
        else if (!strcmp(a, "-a") || !strcmp(a, "--analog")) lo.analog = 1;
        else if (!strcmp(a, "-n") || !strcmp(a, "--no-sound")) lo.sound = 0;
        else if (!strcmp(a, "-v") || !strcmp(a, "--verbose")) verbose = lo.verbose = 1;
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return 0; }
        else { fprintf(stderr, "dtusbapp: unknown option %s\n", a); usage(); return 2; }
    }
    if (!lo.firmware) lo.firmware = default_firmware();
    if (!lo.settings) lo.settings = default_settings();
    else if (!_stricmp(lo.settings, "none")) lo.settings = NULL;
    serial_set_verbose(verbose);
    usbip_set_verbose(verbose);

    if (!live_init(&lo)) { perror(lo.wav); return 1; }
    headless_quit = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (usb_mode && !usbip_start(addr, tcp_port)) { fprintf(stderr, "dtusbapp: %s\n", usbip_error()); return 1; }
    if (!usb_mode && port && !serial_open(port)) { fprintf(stderr, "dtusbapp: %s\n", serial_error()); return 1; }
    /* the volume wheel's click: on now, off when the program stops */
    if (!live_power(1)) {
        fprintf(stderr, "dtusbapp: %s\n", dtusb_last_error());
        return 1;
    }
    if (!usb_mode) serial_power_on(lo.greeting);
    SetConsoleCtrlHandler(on_console, TRUE);
    HANDLE reader = CreateThread(NULL, 0, stdin_main, NULL, 0, NULL);
    if (reader) CloseHandle(reader);

    const char *lang = dtusb_language_name(live_language());
    if (usb_mode) {
        fprintf(stderr, "dtusbapp: the DECtalk USB is switched on (%s), in USB mode, on %s:%d as bus ID " USBIP_BUSID ".\n",
                lang, addr, tcp_port);
        if (attach) {
            HANDLE t = CreateThread(NULL, 0, attach_main, NULL, 0, NULL);
            if (t) CloseHandle(t);
        }
    } else if (port) {
        char peer[256];
        fprintf(stderr, "dtusbapp: the DECtalk USB is switched on (%s), in serial mode, on %s", lang, port);
        if (serial_peer(port, peer, sizeof peer)) fprintf(stderr, "; the program that speaks should use %s", peer);
        fprintf(stderr, ".\n");
    } else {
        fprintf(stderr, "dtusbapp: the DECtalk USB is switched on (%s), in serial mode, with no port.\n", lang);
    }
    if (verbose)
        fprintf(stderr, "dtusbapp: firmware %s; flash settings %s\n", lo.firmware, lo.settings ? lo.settings : "(none)");

    WaitForSingleObject(headless_quit, INFINITE);
    if (attach && usbip_attached()) unplug();
    usbip_stop();
    serial_close();
    live_shutdown(); /* saves the flash settings */
    fprintf(stderr, "dtusbapp: stopped\n");
    return 0;
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdline, int show)
{
    (void)prev;
    (void)cmdline;
    for (int i = 1; i < __argc; i++)
        if (!strcmp(__argv[i], "--headless") || !strcmp(__argv[i], "-h") || !strcmp(__argv[i], "--help"))
            return run_headless(__argc, __argv);
    return run_window(inst, show);
}
