#include "screenshot.hpp"

#include "log.hpp"

#include <windows.h>

#include <cstring>

namespace cfc {

bool capture_screen_to_clipboard() {
    const int x = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int y = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int w = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int h = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (w <= 0 || h <= 0)
        return false;

    HDC screen = ::CreateDCW(L"DISPLAY", nullptr, nullptr, nullptr);
    if (!screen)
        return false;
    HDC mem = ::CreateCompatibleDC(screen);
    HBITMAP bmp = ::CreateCompatibleBitmap(screen, w, h);
    HGDIOBJ old = ::SelectObject(mem, bmp);
    const BOOL blt = ::BitBlt(mem, 0, 0, w, h, screen, x, y, SRCCOPY);
    // GetDIBits requires the bitmap not to be selected into a device context.
    ::SelectObject(mem, old);

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = h; // bottom-up DIB, the CF_DIB convention
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    const DWORD image_size = static_cast<DWORD>(w) * static_cast<DWORD>(h) * 4u;
    HGLOBAL handle = ::GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + image_size);
    bool ok = false;
    if (handle) {
        void* bits = ::GlobalLock(handle);
        if (bits) {
            std::memcpy(bits, &bi.bmiHeader, sizeof(BITMAPINFOHEADER));
            const int lines = ::GetDIBits(nullptr, bmp, 0, static_cast<UINT>(h),
                                          static_cast<BYTE*>(bits) + sizeof(BITMAPINFOHEADER),
                                          &bi, DIB_RGB_COLORS);
            ok = blt && lines == h;
            if (ok) {
                if (::OpenClipboard(nullptr)) {
                    ::EmptyClipboard();
                    // Ownership of the block moves to the clipboard.
                    ok = ::SetClipboardData(CF_DIB, handle) != nullptr;
                    ::CloseClipboard();
                } else {
                    ok = false;
                }
            }
            ::GlobalUnlock(handle);
        }
    }
    if (!ok && handle)
        ::GlobalFree(handle);

    ::DeleteObject(bmp);
    ::DeleteDC(mem);
    ::DeleteDC(screen);

    if (ok)
        log("screen captured to clipboard");
    else
        error("screen capture failed");
    return ok;
}

} // namespace cfc
