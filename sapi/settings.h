/* Settings of the DECtalk USB SAPI 5 voices.
 *
 * Adapted from Panthera Speech's SAPI driver (sapi/settings.h),
 * Copyright (c) 2026 Tamas Geczy, MIT License: see sapi/README.md.
 */
#pragma once
#include <windows.h>
#include <string>
#include <utility>
#include <vector>

namespace dtusb_sapi {
#define SETTINGS_FOLDER L"libdtusb"
#define SETTINGS_FILE L"sapi.toml"

/* Read fresh per utterance: this user's settings file, then the machine's,
 * one typed value at a time.  See settings.cpp. */
DWORD setting_dword(const wchar_t *name, DWORD fallback);
std::wstring setting_string(const wchar_t *name, const wchar_t *fallback);

/* The file itself, for anything that writes one.  A value is a number or a
 * string; a table is the file's lines in order, duplicates and all. */
struct SettingValue {
    bool isString;
    std::wstring text;
    long long number;
};
typedef std::vector<std::pair<std::wstring, SettingValue> > SettingsTable;

void settings_parse(const std::wstring &toml, SettingsTable &out);
std::wstring settings_serialize(const SettingsTable &table);
bool settings_read_file(const std::wstring &path, SettingsTable &out);
bool settings_write_file(const std::wstring &path, const SettingsTable &table);
/* Where the two files live: %APPDATA%\libdtusb\sapi.toml and
 * %ProgramData%\libdtusb\settings\sapi.toml, unless the environment says otherwise
 * (DTUSB_SAPI_SETTINGS_USER / _MACHINE, read once, for tests). */
std::wstring settings_user_path();
std::wstring settings_machine_path();
}
