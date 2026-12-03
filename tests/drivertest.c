/*
 * drivertest.c - checks the drop-in dtusbd.dll / dtusbd64.dll
 *
 * usage: drivertest PATH\dtusbd.dll FIRMWARE_DIR
 *
 * Copies the DLL into a scratch folder with a dtusb.ini that points at the
 * firmware, keeps the unit's settings in that folder and turns sound off,
 * then drives it the way the Access Solutions utility (dtuapp.exe) and a
 * screen reader do: version query, index marks to a window, stop, language
 * switch, dictionary download handshake, unit reset, close and reopen.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int(__cdecl *fn_v)(void);
typedef int(__cdecl *fn_i)(int);
typedef int(__cdecl *fn_s)(const char *, int);
typedef int(__cdecl *fn_w)(HWND, UINT);

static fn_v CheckWdmStatus, CloseSynth, GetFirmwareVersion, OpenSynth, ReadByte,
    ReadyCheck, ShutUp;
static fn_i RawWriteByte, RawWriteByteImmediate, SelectLanguage, WriteByte;
static fn_s WriteString;
static fn_w RegisterWindowIndexes;

static int failures;
static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok:  " : "FAIL:", what);
    if (!ok) failures++;
}

/* ---- bytes posted to our window, as a screen reader receives them ---- */
#define WM_DTUSB 0x500
static char posted[8192];
static int nposted;
static DWORD posted_at[8192];

static LRESULT CALLBACK wndproc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_DTUSB) {
        if (nposted < (int)sizeof posted - 1) {
            posted_at[nposted] = GetTickCount();
            posted[nposted++] = (char)wp;
            posted[nposted] = 0;
        }
        return 0;
    }
    return DefWindowProcA(w, m, wp, lp);
}

static void pump(void)
{
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&msg);
}

/* pump messages until `text` has been posted or `ms` pass; returns the
 * tick at which the last byte of it arrived, or 0 */
static DWORD wait_posted(const char *text, DWORD ms)
{
    DWORD t0 = GetTickCount();
    for (;;) {
        pump();
        char *p = strstr(posted, text);
        if (p) return posted_at[(p - posted) + strlen(text) - 1];
        if (GetTickCount() - t0 > ms) return 0;
        Sleep(10);
    }
}

/* ReadByte until n bytes arrive or `ms` pass */
static int read_bytes(unsigned char *out, int n, DWORD ms)
{
    DWORD t0 = GetTickCount();
    int got = 0;
    while (got < n && GetTickCount() - t0 < ms) {
        int b = ReadByte();
        if (b >= 0) out[got++] = (unsigned char)b;
        else Sleep(10);
    }
    return got;
}

/* the utility's "Version Info": Ctrl-A Ctrl-B ? and six bytes back */
static int version_query(unsigned *engine, unsigned *firmware)
{
    unsigned char r[6];
    ShutUp();
    RawWriteByte(1);
    RawWriteByte(2);
    RawWriteByte('?');
    if (read_bytes(r, 6, 3000) != 6) return 0;
    *engine = r[0] | r[1] << 8 | (unsigned)r[2] << 16 | (unsigned)r[3] << 24;
    *firmware = r[4] | r[5] << 8;
    return 1;
}

/* through void (*)(void), the generic function pointer type */
typedef void (*fn_any)(void);
static fn_any need(HMODULE h, const char *name)
{
    FARPROC p = GetProcAddress(h, name);
    if (!p) {
        printf("FAIL: %s not exported\n", name);
        exit(1);
    }
    return (fn_any)p;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: drivertest PATH\\dtusbd.dll FIRMWARE_DIR\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IONBF, 0);

    /* scratch folder %TEMP%\libdtusb-drivertest\<dll name>, reused by every
     * run: a copy of the DLL, its dtusb.ini, the log and the settings */
    char dir[MAX_PATH], dll[MAX_PATH], ini[MAX_PATH], fw[MAX_PATH], tmp[MAX_PATH];
    const char *base = strrchr(argv[1], '\\');
    const char *base2 = strrchr(argv[1], '/');
    if (base2 > base) base = base2;
    base = base ? base + 1 : argv[1];
    GetTempPathA(sizeof tmp, tmp);
    snprintf(dir, sizeof dir, "%slibdtusb-drivertest", tmp);
    CreateDirectoryA(dir, NULL);
    snprintf(dir, sizeof dir, "%slibdtusb-drivertest\\%.*s", tmp,
             (int)(strchr(base, '.') ? strchr(base, '.') - base : (int)strlen(base)), base);
    CreateDirectoryA(dir, NULL);
    snprintf(dll, sizeof dll, "%s\\test.nv", dir);
    DeleteFileA(dll);
    snprintf(dll, sizeof dll, "%s\\dtusbd.log", dir);
    DeleteFileA(dll);
    snprintf(dll, sizeof dll, "%s\\%s", dir, base);
    if (!CopyFileA(argv[1], dll, FALSE)) {
        printf("FAIL: cannot copy %s\n", argv[1]);
        return 1;
    }
    GetFullPathNameA(argv[2], sizeof fw, fw, NULL);
    snprintf(ini, sizeof ini, "%s\\dtusb.ini", dir);
    FILE *f = fopen(ini, "w");
    fprintf(f, "[dtusb]\nfirmware=%s\nsettings=test.nv\nlog=dtusbd.log\naudio=0\n", fw);
    fclose(f);

    HMODULE h = LoadLibraryA(dll);
    if (!h) {
        printf("FAIL: cannot load %s (error %lu)\n", dll, GetLastError());
        return 1;
    }
    CheckWdmStatus = (fn_v)need(h, "USBDT_CheckWdmStatus");
    CloseSynth = (fn_v)need(h, "USBDT_CloseSynth");
    GetFirmwareVersion = (fn_v)need(h, "USBDT_GetFirmwareVersion");
    OpenSynth = (fn_v)need(h, "USBDT_OpenSynth");
    ReadByte = (fn_v)need(h, "USBDT_ReadByte");
    ReadyCheck = (fn_v)need(h, "USBDT_ReadyCheck");
    ShutUp = (fn_v)need(h, "USBDT_ShutUp");
    RawWriteByte = (fn_i)need(h, "USBDT_RawWriteByte");
    RawWriteByteImmediate = (fn_i)need(h, "USBDT_RawWriteByteImmediate");
    SelectLanguage = (fn_i)need(h, "USBDT_SelectLanguage");
    WriteByte = (fn_i)need(h, "USBDT_WriteByte");
    WriteString = (fn_s)need(h, "USBDT_WriteString");
    RegisterWindowIndexes = (fn_w)need(h, "USBDT_RegisterWindowIndexes");
    const char *others[] = { "USBDT_DisableReadByte", "USBDT_ForceIndexRead", "USBDT_HaltIndexes",
                             "USBDT_PauseSpeech", "USBDT_ResumeIndexes", "USBDT_ResumeSpeech" };
    for (int i = 0; i < 6; i++) need(h, others[i]);
    check((fn_any)GetProcAddress(h, MAKEINTRESOURCEA(18)) == (fn_any)WriteByte &&
          (fn_any)GetProcAddress(h, MAKEINTRESOURCEA(7)) == (fn_any)OpenSynth,
          "all 19 functions exported, with the original ordinals");

    /* the original opens the unit when loaded; ours starts it on first use */
    check(CheckWdmStatus() == 1, "unit present (CheckWdmStatus)");
    check(ReadyCheck() == 1, "unit ready (ReadyCheck)");
    check(GetFirmwareVersion() == 0x206, "GetFirmwareVersion is the EZ-USB version 0x206");
    check(OpenSynth() == 1, "OpenSynth");

    unsigned engine = 0, firmware = 0;
    check(version_query(&engine, &firmware) && engine == 0x463C && firmware == 0x213,
          "version query through ReadByte: engine 0x463C, firmware 0x213");
    unsigned char v[3];
    RawWriteByteImmediate(0x16);
    check(read_bytes(v, 3, 2000) == 3 && v[0] == 'v' && (v[1] | v[2] << 8) == 0x206,
          "EZ-USB command 0x16 replies 'v' and its version 0x206");

    /* index marks posted to a window, when they are heard */
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "drivertest";
    RegisterClassA(&wc);
    HWND wnd = CreateWindowExA(0, "drivertest", "", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL,
                               wc.hInstance, NULL);
    check(RegisterWindowIndexes(wnd, WM_DTUSB) == 1, "RegisterWindowIndexes");
    const char *s = "[:index mark 7]Hello there, this is the emulated unit.[:index mark 9]\v";
    WriteString(s, (int)strlen(s));
    DWORD t7 = wait_posted("[:index 7]", 5000), t9 = wait_posted("[:index 9]", 10000);
    check(t7 && t9, "index marks reach the window as \"[:index n]\" text");
    check(t9 - t7 > 1500, "the closing index arrives after the sentence has been played");

    /* WriteByte filtering: a byte above 0x7E is dropped, so the command
     * still parses */
    const char *cmd = "[:index m\xE9" "ark 3]Ok.\v";
    for (const char *p = cmd; *p; p++) WriteByte((unsigned char)*p);
    check(wait_posted("[:index 3]", 5000) != 0, "WriteByte drops bytes above 0x7E, as the original");

    /* ShutUp stops speech: the index at the end never comes */
    s = "[:index mark 1]This is a long sentence that keeps the unit talking for several "
        "seconds, so that it can be interrupted half way through.[:index mark 2]\v";
    WriteString(s, (int)strlen(s));
    wait_posted("[:index 1]", 5000);
    Sleep(800);
    ShutUp();
    check(wait_posted("[:index 2]", 8000) == 0, "ShutUp stops speech");

    /* language switch: following text waits for the new module */
    SelectLanguage(4);
    s = "[:index mark 5]Bonjour.\v";
    WriteString(s, (int)strlen(s));
    check(wait_posted("[:index 5]", 15000) != 0, "SelectLanguage(4), then French speech");
    SelectLanguage(0);
    s = "[:index mark 6]Back in English.\v";
    WriteString(s, (int)strlen(s));
    check(wait_posted("[:index 6]", 15000) != 0, "SelectLanguage(0) back to US English");
    RegisterWindowIndexes(NULL, WM_DTUSB);

    /* dictionary download handshake as the utility does it, but aborted
     * with 'e' instead of programmed with 'p' */
    unsigned char data[300], r[2];
    unsigned sum = 0;
    for (int i = 0; i < (int)sizeof data; i++) {
        data[i] = (unsigned char)(i * 37 + 11);
        sum += data[i];
    }
    ShutUp();
    RawWriteByte(1);
    RawWriteByte('u');
    Sleep(50);
    RawWriteByte(sizeof data & 0xFF);
    RawWriteByte(sizeof data >> 8);
    for (int i = 0; i < (int)sizeof data; i++) RawWriteByte(data[i]);
    int got = read_bytes(r, 2, 5000);
    check(got == 2 && (unsigned)(r[0] | r[1] << 8) == (sum & 0xFFFF),
          "dictionary download: the unit replies with the 16-bit sum of the data");
    RawWriteByte('e');
    check(read_bytes(r, 1, 3000) == 1 && r[0] == 'f', "download aborted with 'e', unit replies 'f'");

    /* EZ-USB command 7 restarts the speech processor */
    RawWriteByteImmediate(7);
    Sleep(1500);
    engine = firmware = 0;
    check(version_query(&engine, &firmware) && firmware == 0x213, "unit answers again after reset");

    /* close and reopen */
    check(CloseSynth() == 1 && CheckWdmStatus() == 0, "CloseSynth closes the device");
    check(WriteByte('x') == 0, "writes are refused while closed");
    check(OpenSynth() == 1 && version_query(&engine, &firmware) && firmware == 0x213,
          "OpenSynth again, unit still answers");
    CloseSynth();

    char logpath[MAX_PATH];
    snprintf(logpath, sizeof logpath, "%s\\dtusbd.log", dir);
    f = fopen(logpath, "r");
    char line[2048];
    int log_ok = 0, reset_logged = 0;
    while (f && fgets(line, sizeof line, f)) {
        if (strstr(line, "USBDT_WriteString(\"[:index mark 7]Hello")) log_ok = 1;
        if (strstr(line, "resetting the unit")) reset_logged = 1;
    }
    if (f) fclose(f);
    check(log_ok && reset_logged, "dtusb.ini settings used (log written)");

    printf("%s (scratch folder %s)\n", failures ? "FAILED" : "all passed", dir);
    return failures ? 1 : 0;
}
