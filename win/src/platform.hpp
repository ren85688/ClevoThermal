// Windows platform helpers shared by the whole application.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <filesystem>
#include <string>

namespace cfc {

// Directory that holds cfc.exe. Config, log and driver files live next to it.
std::filesystem::path exe_dir();

// True when the current process token is a member of the local Administrators
// group. The EC is reached through a kernel driver, so this must be true.
bool is_admin();

// Set by the /sim command line switch: no driver, no hardware, synthetic data.
bool simulation_mode();
void set_simulation_mode(bool on);

std::string to_utf8(const std::wstring& w);
std::wstring to_utf16(const std::string& s);

// Relaunches this executable elevated (UAC) with the same arguments.
// Returns false when the user declined or the launch failed.
bool relaunch_elevated();

// Directory to keep writable state in: next to the exe when that directory is
// writable, otherwise %LOCALAPPDATA%\ClevoFanControl.
std::filesystem::path data_dir();

// True when a file can be created in dir (used to decide where config.toml
// lives when the exe sits in a read-only folder such as Program Files).
bool dir_writable(const std::filesystem::path& dir);

} // namespace cfc
