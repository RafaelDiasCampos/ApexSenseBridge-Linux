#include "platform/linux/BackendPad.h"

namespace asb::platform::linux_backend {

bool BackendPad::create(const std::array<std::uint8_t, 6>& address, Backend choice,
                        bool waveform, bool waveform2k, std::string& error, std::string& fallbackReason) {
    close();
    fallbackReason.clear();
    if (choice != Backend::Uhid) {
        if (viiper_.create(address, waveform, waveform2k, error)) {
            active_ = &viiper_;
            return true;
        }
        viiper_.close();
        if (choice == Backend::UsbIp || !viiper_.canFallback()) return false;
        fallbackReason = error;
        error.clear();
    }
    if (!uhid_.create(address, error)) {
        uhid_.close();
        if (!fallbackReason.empty()) error = "VIIPER: " + fallbackReason + "; UHID: " + error;
        return false;
    }
    active_ = &uhid_;
    return true;
}

} // namespace asb::platform::linux_backend
