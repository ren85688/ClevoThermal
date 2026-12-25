// Screen capture used when PrintScreen is pressed while this (elevated) app is
// in the foreground: the shell's Snipping Tool hotkey cannot drive an elevated
// foreground window, so the key is handled here and the desktop is copied to the
// clipboard instead.
#pragma once

#include <cstdint>
#include <vector>

namespace cfc {

// Captures the whole virtual screen as a packed 32-bpp CF_DIB image in memory.
// Exposed for tests and used by capture_screen_to_clipboard().
bool capture_screen_dib(std::vector<std::uint8_t>* dib);

bool capture_screen_to_clipboard();

// Test hook: -1 disables fault injection. 0..7 makes the next capture fail at a
// specific GDI/clipboard step (CreateDCW, CreateCompatibleDC,
// CreateCompatibleBitmap, SelectObject, BitBlt, GetDIBits, GlobalAlloc,
// OpenClipboard). Only used by the error-path tests.
void set_screenshot_failure_step_for_testing(int step);

} // namespace cfc
