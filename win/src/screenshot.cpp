#include "screenshot.hpp"

#include "log.hpp"

#include <windows.h>

#include <atomic>
#include <cstring>

namespace cfc {
namespace {

constexpr int kFailCreateDc = 0;
constexpr int kFailCreateMemDc = 1;
constexpr int kFailCreateBitmap = 2;
constexpr int kFailSelectObject = 3;
constexpr int kFailBitBlt = 4;
constexpr int kFailGetDIBits = 5;
constexpr int kFailGlobalAlloc = 6;
constexpr int kFailOpenClipboard = 7;

std::atomic<int> g_fail_step{-1};

bool fail_step(int step) {
    return g_fail_step.load(std::memory_order_relaxed) == step;
}

} // namespace

void set_screenshot_failure_step_for_testing(int step) {
    g_fail_step.store(step, std::memory_order_relaxed);
}

bool capture_screen_dib(std::vector<std::uint8_t>* dib) {
    if (!dib)
        return false;
    dib->clear();

    const int x = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int y = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int w = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int h = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (w <= 0 || h <= 0)
        return false;

    // CF_DIB carries a DWORD image size (BITMAPINFOHEADER.biSizeImage), so guard
    // the 32-bpp multiplication against overflow before allocating.
    const std::uint64_t image_size_64 =
        static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h) * 4ULL;
    if (image_size_64 > 0xFFFFFFFFULL - sizeof(BITMAPINFOHEADER))
        return false;
    const DWORD image_size = static_cast<DWORD>(image_size_64);

    HDC screen = nullptr;
    HDC mem = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    bool selected = false;
    bool ok = false;

    do {
        if (fail_step(kFailCreateDc))
            break;
        screen = ::CreateDCW(L"DISPLAY", nullptr, nullptr, nullptr);
        if (!screen)
            break;

        if (fail_step(kFailCreateMemDc))
            break;
        mem = ::CreateCompatibleDC(screen);
        if (!mem)
            break;

        if (fail_step(kFailCreateBitmap))
            break;
        bmp = ::CreateCompatibleBitmap(screen, w, h);
        if (!bmp)
            break;

        if (fail_step(kFailSelectObject))
            break;
        old = ::SelectObject(mem, bmp);
        if (!old || old == HGDI_ERROR) {
            old = nullptr;
            break;
        }
        selected = true;

        const BOOL blt = fail_step(kFailBitBlt)
                             ? FALSE
                             : ::BitBlt(mem, 0, 0, w, h, screen, x, y, SRCCOPY);

        // GetDIBits requires the bitmap not to be selected into a device context.
        // Keep `old`/`selected` intact if deselect fails so cleanup retries it.
        if (::SelectObject(mem, old)) {
            selected = false;
            old = nullptr;
        }
        if (!blt)
            break;

        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = h; // bottom-up DIB, the CF_DIB convention
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        bi.bmiHeader.biSizeImage = image_size;

        dib->resize(sizeof(BITMAPINFOHEADER) + static_cast<std::size_t>(image_size));
        std::memcpy(dib->data(), &bi.bmiHeader, sizeof(BITMAPINFOHEADER));
        // screen is a valid reference DC for GetDIBits; passing nullptr made
        // the call fail and produced a black/empty CF_DIB on some systems.
        const int lines = fail_step(kFailGetDIBits)
                              ? 0
                              : ::GetDIBits(screen, bmp, 0, static_cast<UINT>(h),
                                            dib->data() + sizeof(BITMAPINFOHEADER), &bi,
                                            DIB_RGB_COLORS);
        if (lines != h)
            break;
        ok = true;
    } while (false);

    if (mem && selected && old)
        ::SelectObject(mem, old);
    if (bmp)
        ::DeleteObject(bmp);
    if (mem)
        ::DeleteDC(mem);
    if (screen)
        ::DeleteDC(screen);
    if (!ok)
        dib->clear();
    return ok;
}

bool capture_screen_to_clipboard() {
    std::vector<std::uint8_t> dib;
    if (!capture_screen_dib(&dib)) {
        error("screen capture failed");
        return false;
    }

    HGLOBAL handle = nullptr;
    bool ok = false;
    do {
        if (fail_step(kFailGlobalAlloc))
            break;
        handle = ::GlobalAlloc(GMEM_MOVEABLE, dib.size());
        if (!handle)
            break;
        void* bits = ::GlobalLock(handle);
        if (!bits)
            break;
        std::memcpy(bits, dib.data(), dib.size());
        ::GlobalUnlock(handle);

        if (fail_step(kFailOpenClipboard))
            break;
        if (!::OpenClipboard(nullptr))
            break;
        bool stored = false;
        if (::EmptyClipboard()) {
            // Ownership of the block moves to the clipboard on success.
            stored = ::SetClipboardData(CF_DIB, handle) != nullptr;
            if (stored)
                handle = nullptr;
        }
        ::CloseClipboard();
        ok = stored;
    } while (false);

    if (handle)
        ::GlobalFree(handle);

    if (ok)
        log("screen captured to clipboard");
    else
        error("screen capture failed");
    return ok;
}

} // namespace cfc
