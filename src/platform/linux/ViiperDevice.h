#pragma once

#include "platform/linux/VirtualPad.h"

#include <filesystem>
#include <memory>

namespace asb::platform::linux_backend {

// Optional ASB-patched libVIIPER C ABI. No link-time or runtime requirement
// when using UHID. The C-shared Go runtime stays mapped for process lifetime.
class ViiperDevice final : public VirtualPad {
public:
    // Explicit paths are useful for testing and uninstalled builds.
    explicit ViiperDevice(std::string library = "libVIIPER.so",
                          std::filesystem::path sysfs = "/sys");
    ~ViiperDevice() override;
    ViiperDevice(const ViiperDevice&) = delete;
    ViiperDevice& operator=(const ViiperDevice&) = delete;

    bool create(const std::array<std::uint8_t, 6>& address, bool waveform,
                bool waveform2k, std::string& error);
    bool dispatch(const Handler&, std::string& error, unsigned budget = 64) override;
    bool update(const dualsense::DualSenseInputState&, std::string& error) override;
    void close() noexcept override;
    bool started() const noexcept override;
    bool canFallback() const noexcept;
    int nativeHandle() const noexcept override;
    std::uint64_t outputs() const noexcept override;
    std::uint64_t audioFrames() const noexcept override;
    std::uint64_t droppedFeedback() const noexcept override;
    std::string_view name() const noexcept override { return "usbip"; }
    void setTraceHandler(TraceHandler handler) override;
    void setVerbose(bool enabled) noexcept;
    void setForceAudioVolume(bool enabled) noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace asb::platform::linux_backend
