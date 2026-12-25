#include "disk.hpp"

#include "disk_cache.hpp"
#include "timed_executor.hpp"

#include <windows.h>
#include <winioctl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace cfc::disk {
namespace {

// Use the SDK definitions from <winioctl.h> directly. Hand-copied versions of
// these structures/ids got both the property ids and the descriptor layout
// wrong, which silently broke the SATA/SAS fallback temperature path.
static_assert(sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA) == 40,
              "STORAGE_PROTOCOL_SPECIFIC_DATA ABI changed");
static_assert(offsetof(STORAGE_TEMPERATURE_DATA_DESCRIPTOR, TemperatureInfo) == 24,
              "STORAGE_TEMPERATURE_DATA_DESCRIPTOR ABI changed");
static_assert(offsetof(STORAGE_TEMPERATURE_INFO, Temperature) == 2,
              "STORAGE_TEMPERATURE_INFO ABI changed");
// Bytes before AdditionalParameters in STORAGE_PROPERTY_QUERY (PropertyId + QueryType).
constexpr std::size_t kQueryHeaderBytes = 8;
constexpr std::size_t kProtocolInBytes =
    kQueryHeaderBytes + sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA);

struct Cache {
    struct Device {
        int index = 0;
        std::wstring model;
        std::wstring path;
    };

    ULONGLONG at = 0;
    EnumerationPolicy enumeration;
    std::vector<Device> devices;
    std::vector<DiskTemp> disks;
    std::string why;
};

std::mutex g_mu;
Cache g_cache;
// Set by invalidate_cache() and consumed by the next native read while it holds
// g_mu. A plain atomic flag keeps the UI thread from ever blocking on g_mu,
// which a hung storage ioctl may hold for the whole timed-out call.
std::atomic<bool> g_invalidate_requested{false};

std::wstring model_of(HANDLE h) {
    STORAGE_PROPERTY_QUERY q{};
    q.PropertyId = StorageDeviceProperty;
    q.QueryType = PropertyStandardQuery;
    alignas(STORAGE_DEVICE_DESCRIPTOR) std::array<unsigned char, 1024> buf{};
    DWORD ret = 0;
    if (!::DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf.data(),
                           static_cast<DWORD>(buf.size()), &ret, nullptr))
        return {};
    if (ret < sizeof(STORAGE_DEVICE_DESCRIPTOR))
        return {};
    const auto* d = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(buf.data());
    auto text = [&](ULONG offset, std::size_t limit) -> std::wstring {
        if (offset == 0 || offset >= ret)
            return {};
        const char* start = reinterpret_cast<const char*>(buf.data() + offset);
        std::string s(start, strnlen(start, limit));
        std::wstring w(s.begin(), s.end());
        while (!w.empty() && (w.back() == L' ' || w.back() == L'\0'))
            w.pop_back();
        return w;
    };
    std::wstring vendor = text(d->VendorIdOffset, 64);
    std::wstring product = text(d->ProductIdOffset, 128);
    std::wstring model = vendor;
    if (!product.empty()) {
        if (!model.empty())
            model += L' ';
        model += product;
    }
    return model;
}

// NVMe SMART / Health log page (0x02) through the protocol-specific property.
// Composite temperature is bytes 1-2 of the log page, in Kelvin.
bool nvme_temperature(HANDLE h, int* celsius) {
    STORAGE_PROPERTY_QUERY q{};
    q.PropertyId = StorageAdapterProtocolSpecificProperty;
    q.QueryType = PropertyStandardQuery;
    STORAGE_PROTOCOL_SPECIFIC_DATA spec{};
    spec.ProtocolType = ProtocolTypeNvme;
    spec.DataType = NVMeDataTypeLogPage; // 2
    spec.ProtocolDataRequestValue = 2;   // SMART / health log page
    spec.ProtocolDataRequestSubValue = 0;
    spec.ProtocolDataOffset = sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA);
    spec.ProtocolDataLength = 512;
    std::array<unsigned char, kProtocolInBytes> in{};
    std::memcpy(in.data(), &q, kQueryHeaderBytes);
    std::memcpy(in.data() + kQueryHeaderBytes, &spec, sizeof(spec));

    // Output: STORAGE_PROTOCOL_DATA_DESCRIPTOR (8-byte Version/Size header)
    // followed by the echoed STORAGE_PROTOCOL_SPECIFIC_DATA (40 bytes) and then
    // the 512-byte log page at ProtocolDataOffset.
    alignas(STORAGE_PROTOCOL_SPECIFIC_DATA)
        std::array<unsigned char, kProtocolInBytes + 512> out{};
    DWORD ret = 0;
    if (!::DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, in.data(),
                           static_cast<DWORD>(in.size()), out.data(),
                           static_cast<DWORD>(out.size()), &ret, nullptr))
        return false;
    if (ret < kProtocolInBytes)
        return false;
    const auto* got = reinterpret_cast<const STORAGE_PROTOCOL_SPECIFIC_DATA*>(out.data() + 8);
    if (got->ProtocolDataOffset < sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA) ||
        got->ProtocolDataLength < 3)
        return false;
    const std::size_t data_at = 8 + got->ProtocolDataOffset;
    if (data_at + 3 > ret)
        return false;
    const unsigned kelvin = out[data_at + 1] | (out[data_at + 2] << 8);
    if (kelvin < 200 || kelvin > 420)
        return false;
    const int value = static_cast<int>(kelvin - 273);
    if (value < 0 || value > 120)
        return false;
    *celsius = value;
    return true;
}

bool property_temperature(HANDLE h, STORAGE_PROPERTY_ID property, int* celsius) {
    STORAGE_PROPERTY_QUERY q{};
    q.PropertyId = property;
    q.QueryType = PropertyStandardQuery;
    alignas(STORAGE_TEMPERATURE_DATA_DESCRIPTOR) std::array<
        unsigned char,
        offsetof(STORAGE_TEMPERATURE_DATA_DESCRIPTOR, TemperatureInfo) +
            sizeof(STORAGE_TEMPERATURE_INFO) * 4>
        out{};
    DWORD ret = 0;
    if (!::DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), out.data(),
                           static_cast<DWORD>(out.size()), &ret, nullptr))
        return false;
    if (ret < offsetof(STORAGE_TEMPERATURE_DATA_DESCRIPTOR, TemperatureInfo) +
                  sizeof(STORAGE_TEMPERATURE_INFO))
        return false;
    const auto* desc = reinterpret_cast<const STORAGE_TEMPERATURE_DATA_DESCRIPTOR*>(out.data());
    if (desc->InfoCount == 0)
        return false;
    // STORAGE_TEMPERATURE_INFO::Temperature is already in degrees Celsius.
    const int value = desc->TemperatureInfo[0].Temperature;
    if (value <= 0 || value > 120)
        return false;
    *celsius = value;
    return true;
}

bool temperature_of(HANDLE h, int* celsius) {
    return nvme_temperature(h, celsius) ||
           property_temperature(h, StorageDeviceTemperatureProperty, celsius) ||
           property_temperature(h, StorageAdapterTemperatureProperty, celsius);
}

int system_disk() {
    wchar_t win[MAX_PATH] = {};
    if (!::GetSystemDirectoryW(win, MAX_PATH))
        return -1;
    wchar_t root[8] = {};
    swprintf(root, 8, L"\\\\.\\%c:", towupper(win[0]));
    HANDLE v = ::CreateFileW(root, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                             nullptr);
    if (v == INVALID_HANDLE_VALUE)
        return -1;
    // A single DISK_EXTENT buffer fails with ERROR_MORE_DATA on volumes that
    // span several disks (spanned/dynamic volumes). Start with room for 16
    // extents and grow if Windows asks for more.
    std::vector<unsigned char> buffer(sizeof(VOLUME_DISK_EXTENTS) +
                                      sizeof(DISK_EXTENT) * 15);
    int disk = -1;
    for (int attempt = 0; attempt < 3; attempt++) {
        DWORD ret = 0;
        if (::DeviceIoControl(v, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, buffer.data(),
                              static_cast<DWORD>(buffer.size()), &ret, nullptr)) {
            if (ret >= sizeof(VOLUME_DISK_EXTENTS)) {
                const auto* ext = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(buffer.data());
                if (ext->NumberOfDiskExtents > 0)
                    disk = static_cast<int>(ext->Extents[0].DiskNumber);
            }
            break;
        }
        if (::GetLastError() != ERROR_MORE_DATA)
            break;
        const DWORD needed =
            ret > buffer.size() && ret < 1024 * 1024 ? ret : static_cast<DWORD>(buffer.size() * 2);
        if (needed <= buffer.size())
            break;
        buffer.resize(needed);
    }
    ::CloseHandle(v);
    return disk;
}

bool read_disk(int number, DiskTemp* out) {
    const std::wstring path = L"\\\\.\\PhysicalDrive" + std::to_wstring(number);
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    const std::wstring model = model_of(h);
    int value = 0;
    const bool ok = temperature_of(h, &value);
    ::CloseHandle(h);
    if (!ok)
        return false;
    out->index = number;
    out->celsius = value;
    out->model = model;
    return true;
}

bool read_temperature(const std::wstring& path, int* celsius) {
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    const bool ok = temperature_of(h, celsius);
    ::CloseHandle(h);
    return ok;
}

} // namespace

namespace {
TimedExecutor& executor() {
    static TimedExecutor* const instance =
        new TimedExecutor(std::chrono::milliseconds(3500), "disk temperature read");
    return *instance;
}
} // namespace

bool read_all_native(std::vector<DiskTemp>* out, std::string* why, unsigned cache_ms) {
    std::lock_guard lock(g_mu);
    if (g_invalidate_requested.exchange(false, std::memory_order_acq_rel)) {
        g_cache.at = 0;
        g_cache.devices.clear();
        g_cache.disks.clear();
        g_cache.why.clear();
        g_cache.enumeration.reset();
    }
    const ULONGLONG now = ::GetTickCount64();
    const unsigned cache = cache_ms < 500 ? 500 : cache_ms;
    if (g_cache.at && now >= g_cache.at && now - g_cache.at < cache) {
        if (out)
            *out = g_cache.disks;
        if (g_cache.disks.empty() && why)
            *why = g_cache.why;
        return !g_cache.disks.empty();
    }
    g_cache.disks.clear();

    // Opening PhysicalDrive0..31, querying model strings and probing SMART are
    // enumeration work. 32 slots cover machines with many NVMe/SATA drives while
    // missing slots still fail fast (the device does not exist).
    constexpr int kMaxPhysicalDrives = 32;
    const bool have_devices = !g_cache.devices.empty();
    if (g_cache.enumeration.due(now, have_devices)) {
        g_cache.devices.clear();
        std::vector<int> order;
        const int sys = system_disk();
        if (sys >= 0 && sys < kMaxPhysicalDrives)
            order.push_back(sys);
        for (int i = 0; i < kMaxPhysicalDrives; i++) {
            if (i != sys)
                order.push_back(i);
        }
        for (int number : order) {
            DiskTemp t{};
            if (!read_disk(number, &t))
                continue;
            g_cache.devices.push_back(
                {number, t.model, L"\\\\.\\PhysicalDrive" + std::to_wstring(number)});
            g_cache.disks.push_back(std::move(t));
        }
        // Record the attempt even when it found nothing. This is what prevents
        // repeated enumeration on machines without temperature-capable disks.
        g_cache.enumeration.note_attempt(now);
    } else {
        if (have_devices) {
            for (const auto& device : g_cache.devices) {
                int celsius = 0;
                if (read_temperature(device.path, &celsius))
                    g_cache.disks.push_back({device.index, celsius, device.model});
            }
            // All known disks vanished or failed once: allow one early topology
            // refresh on the next uncached call. If that attempt again yields no
            // devices it is recorded and waits kEmptyRetryMs instead of looping.
            if (g_cache.disks.empty())
                g_cache.enumeration.note_all_samples_failed();
        }
    }

    g_cache.at = now;
    g_cache.why = g_cache.disks.empty() ? "没有硬盘报告温度" : std::string();
    if (why && !g_cache.why.empty())
        *why = g_cache.why;
    if (out)
        *out = g_cache.disks;
    return !g_cache.disks.empty();
}

bool read_all(std::vector<DiskTemp>* out, std::string* why, unsigned cache_ms) {
    struct Result {
        bool ok = false;
        std::vector<DiskTemp> disks;
        std::string why;
    };
    auto result = std::make_shared<Result>();
    if (!executor().run([result, cache_ms] {
            result->ok = read_all_native(&result->disks, &result->why, cache_ms);
        })) {
        if (why)
            *why = "磁盘温度读取超时；设备调用可能卡死";
        return false;
    }
    if (out)
        *out = std::move(result->disks);
    if (!result->ok && why)
        *why = result->why;
    return result->ok;
}

bool unresponsive() { return executor().unresponsive(); }

void invalidate_cache() {
    // Non-blocking: the next read_all_native() call (on the timed executor
    // thread) drops the cache before sampling. Taking g_mu here could freeze
    // the caller behind a hung storage ioctl.
    g_invalidate_requested.store(true, std::memory_order_release);
}

} // namespace cfc::disk
