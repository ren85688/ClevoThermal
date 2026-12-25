// Shared helper for resolving DLL exports with explicit function-pointer
// signatures. GetProcAddress returns FARPROC (void (*)()), which triggers
// -Wcast-function-type on every call site; keeping the cast in one small
// template keeps the build warning-free without weakening other diagnostics.
#pragma once

#include <windows.h>

namespace cfc {

template <class Fn>
inline Fn dll_symbol(HMODULE mod, const char* name) {
    const FARPROC proc = ::GetProcAddress(mod, name);
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-function-type"
#endif
    return reinterpret_cast<Fn>(reinterpret_cast<void (*)()>(proc));
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
}

} // namespace cfc