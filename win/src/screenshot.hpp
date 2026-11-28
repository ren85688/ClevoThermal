// Screen capture used when PrintScreen is pressed while this (elevated) app is
// in the foreground: the shell's Snipping Tool hotkey cannot drive an elevated
// foreground window, so the key is handled here and the desktop is copied to the
// clipboard instead.
#pragma once

namespace cfc {

bool capture_screen_to_clipboard();

} // namespace cfc
