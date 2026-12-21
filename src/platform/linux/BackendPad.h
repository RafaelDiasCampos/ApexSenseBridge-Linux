#pragma once

#include "platform/linux/UhidDevice.h"
#include "platform/linux/ViiperDevice.h"

namespace asb::platform::linux_backend {

// Backend selection is a one-time session decision: switching a game-visible
// device while a game is open may break its controller and audio handles.
class BackendPad final : public VirtualPad {
public:
    BackendPad() = default;
    BackendPad(std::string library, std::filesystem::path sysfs, int uhidFd)
        : uhid_(uhidFd), viiper_(std::move(library), std::move(sysfs)) {}
    bool create(const std::array<std::uint8_t, 6>& address, Backend choice,
                bool waveform, bool waveform2k, std::string& error, std::string& fallbackReason);
    bool dispatch(const Handler& h, std::string& e, unsigned budget = 64) override {
        return active_ && active_->dispatch(h, e, budget);
    }
    bool update(const dualsense::DualSenseInputState& s, std::string& e) override {
        return active_ && active_->update(s, e);
    }
    void close() noexcept override {
        if (active_) active_->close();
        active_ = nullptr;
    }
    bool started() const noexcept override { return active_ && active_->started(); }
    int nativeHandle() const noexcept override { return active_ ? active_->nativeHandle() : -1; }
    std::uint64_t outputs() const noexcept override { return active_ ? active_->outputs() : 0; }
    std::uint64_t audioFrames() const noexcept override { return active_ ? active_->audioFrames() : 0; }
    std::uint64_t droppedFeedback() const noexcept override { return active_ ? active_->droppedFeedback() : 0; }
    std::string_view name() const noexcept override { return active_ ? active_->name() : "none"; }
    void setVerbose(bool enabled) noexcept { viiper_.setVerbose(enabled); }
    void setForceAudioVolume(bool enabled) noexcept { viiper_.setForceAudioVolume(enabled); }
    void setTraceHandler(TraceHandler handler) override {
        uhid_.setTraceHandler(handler);
        viiper_.setTraceHandler(std::move(handler));
    }
private:
    UhidDevice uhid_;
    ViiperDevice viiper_;
    VirtualPad* active_ = nullptr;
};

} // namespace asb::platform::linux_backend
