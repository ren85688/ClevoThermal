// DCHU FanMode (item 121) hand-off state machine for the PawnIO/DCHU backend.
//
// The firmware FanMode is kept separate from the three facts that used to share
// one flag:
//   original_saved_  - GetDCHU_Data_Buffer read and stored the original mode
//   write_attempted_ - SetDCHU_Data(Custom) was actually issued
//   custom_confirmed_- readback confirmed Custom is active right now
//   restored_        - a restore write was confirmed (no takeover active)
//
// Rules:
//   * Custom is never entered unless the original FanMode was captured.
//   * Once a Custom write was attempted, needs_restore() stays true until a
//     restore write is confirmed, even when the Custom readback failed.
//   * restore_original() only ever writes the captured value; without one it
//     fails loudly instead of pretending a restore succeeded.
#pragma once

#include <array>
#include <cstddef>
#include <cstring>
#include <format>
#include <functional>
#include <string>
#include <utility>

namespace cfc {

class DchuFanMode {
public:
    struct Io {
        // SetDCHU_Data(121, data, 4) and GetDCHU_Data_Buffer(121, out); both
        // return non-zero when the item store operation succeeded.
        std::function<int(unsigned char*, int)> set;
        std::function<int(unsigned char*)> get;
    };

    enum class EnterResult {
        Confirmed,    // readback shows the Custom FanMode
        ReadbackFailed, // Custom write issued, readback did not confirm it
        NotAllowed,   // original mode missing or DCHU entry points incomplete
    };

    explicit DchuFanMode(Io io = {}) : io_(std::move(io)) {}

    bool has_setter() const { return static_cast<bool>(io_.set); }
    bool has_getter() const { return static_cast<bool>(io_.get); }
    bool original_saved() const { return original_saved_; }
    bool write_attempted() const { return write_attempted_; }
    bool custom_confirmed() const { return custom_confirmed_; }
    bool restored() const { return restored_; }
    // True from the first issued Custom write until a restore is confirmed.
    // A failed Custom readback still needs the rollback.
    bool needs_restore() const { return write_attempted_ && !restored_; }
    const std::array<unsigned char, 4>& saved_mode() const { return saved_mode_; }
    const std::string& last_error() const { return last_error_; }

    bool capture_original() {
        if (!io_.get) {
            original_saved_ = false;
            last_error_ = "DCHU GetDCHU_Data_Buffer 不可用，无法读取原始风扇模式";
            return false;
        }
        unsigned char buf[64] = {};
        const int gr = io_.get(buf);
        if (gr == 0) {
            original_saved_ = false;
            last_error_ =
                std::format("DCHU GetDCHU_Data_Buffer(FanMode) returned 0 (ret={})", gr);
            return false;
        }
        std::memcpy(saved_mode_.data(), buf, saved_mode_.size());
        original_saved_ = true;
        last_error_.clear();
        return true;
    }

    EnterResult enter_custom() {
        const unsigned char custom[4] = {6, 0, 0, 1}; // FanMode 6 = Custom
        if (!original_saved_) {
            last_error_ = "未保存 DCHU 原始风扇模式，拒绝切换到 Custom";
            return EnterResult::NotAllowed;
        }
        if (!io_.set || !io_.get) {
            last_error_ = "DCHU Set/Get 接口不完整，拒绝切换到 Custom";
            return EnterResult::NotAllowed;
        }
        write_attempted_ = true; // before the call: a failed readback must still roll back
        restored_ = false;
        custom_confirmed_ = false;
        const int r = io_.set(const_cast<unsigned char*>(custom), 4);
        unsigned char check[64] = {};
        const int gr = io_.get(check);
        if (gr == 0 || std::memcmp(check, custom, sizeof(custom)) != 0) {
            last_error_ = std::format(
                "DCHU fan mode -> custom not confirmed (set ret={}, get ret={}, readback {},{},{},{})",
                r, gr, check[0], check[1], check[2], check[3]);
            return EnterResult::ReadbackFailed;
        }
        custom_confirmed_ = true;
        last_error_.clear();
        return EnterResult::Confirmed;
    }

    // Puts the captured original FanMode back and verifies the readback.
    // Without a captured value this fails; after a confirmed restore a repeat
    // call is a no-op with no extra write.
    bool restore_original() {
        if (!original_saved_) {
            last_error_ = "DCHU 原始风扇模式未捕获，不能用猜测值恢复";
            return false;
        }
        if (!needs_restore()) {
            restored_ = true;
            last_error_.clear();
            return true;
        }
        if (!io_.set || !io_.get) {
            last_error_ = "DCHU Set/Get 接口不完整，无法恢复原风扇模式";
            return false;
        }
        const int r = io_.set(saved_mode_.data(), 4);
        unsigned char check[64] = {};
        const int gr = io_.get(check);
        if (gr == 0 || std::memcmp(check, saved_mode_.data(), saved_mode_.size()) != 0) {
            last_error_ = std::format(
                "DCHU fan mode restore failed (set ret={}, get ret={}, want {},{},{},{}, "
                "readback {},{},{},{})",
                r, gr, saved_mode_[0], saved_mode_[1], saved_mode_[2], saved_mode_[3], check[0],
                check[1], check[2], check[3]);
            return false;
        }
        write_attempted_ = false;
        custom_confirmed_ = false;
        restored_ = true;
        last_error_.clear();
        return true;
    }

    // Release/destructor path: at most one restore write attempt per instance,
    // even if the release path is entered repeatedly. Returns whether the
    // firmware is back in the saved original mode (false if the one attempt
    // failed); it never repeats a dangerous write.
    bool restore_on_release() {
        if (release_handled_)
            return !needs_restore();
        release_handled_ = true;
        return restore_original();
    }

private:
    Io io_;
    bool original_saved_ = false;
    bool write_attempted_ = false;
    bool custom_confirmed_ = false;
    bool restored_ = false;
    bool release_handled_ = false;
    std::array<unsigned char, 4> saved_mode_{};
    std::string last_error_;
};

} // namespace cfc