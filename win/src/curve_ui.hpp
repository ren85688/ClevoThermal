// Fan curve editor window.
#pragma once

#include <windows.h>

#include <string>

namespace cfc {

// Shows the modal editor for curve.toml. Returns true when the user saved, so
// the caller knows to reload the engine. Nothing is written on cancel.
bool show_curve_editor(HWND owner, HINSTANCE inst, const std::wstring& path);

} // namespace cfc
