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
#include <string_view>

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

// ---- UTF-8 path helpers ---------------------------------------------------
// All paths handled by the app are UTF-8 strings. These helpers convert to a
// wide Win32 path (with the \\?\ prefix for absolute paths so names longer than
// MAX_PATH work) and perform file operations through the wide APIs, so non-ASCII
// user names and long paths do not depend on the process ANSI code page.

// Wide Win32 path for a UTF-8 path; absolute paths get the \\?\ prefix unless
// they contain "." / ".." components (which \\?\ would treat literally).
std::wstring win_path_utf8(const std::string& utf8_path);

bool file_exists_utf8(const std::string& utf8_path);
// Reads the whole file as-is (bytes). False when the file cannot be opened/read.
bool read_file_utf8(const std::string& utf8_path, std::string* out);
// Creates/truncates and writes all bytes, then flushes to disk.
bool write_file_utf8(const std::string& utf8_path, std::string_view data);
bool remove_file_utf8(const std::string& utf8_path);
bool move_file_replace_utf8(const std::string& from_utf8, const std::string& to_utf8);
bool copy_file_utf8(const std::string& from_utf8, const std::string& to_utf8);
// Like copy_file_utf8, but fails instead of overwriting an existing destination.
bool copy_file_new_utf8(const std::string& from_utf8, const std::string& to_utf8);
// True when the file exists and carries FILE_ATTRIBUTE_READONLY.
bool is_readonly_file_utf8(const std::string& utf8_path);
// "dir/file.toml" + "curve.toml" -> "dir/curve.toml" (pure string operation,
// keeps the separator style of the input).
std::string path_sibling_utf8(const std::string& file_path, const std::string& sibling_name);

} // namespace cfc
