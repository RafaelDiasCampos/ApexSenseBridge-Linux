#pragma once

#include <filesystem>
#include <thread>

namespace asb::platform::linux_backend {

// Best-effort desktop mixer enforcement, never on the input/feedback thread.
// The paths must identify the ALSA card already matched to this virtual USB
// device, not a generic DualSense name or a default system audio sink.
class AudioVolumeLock {
public:
    AudioVolumeLock() = default;
    ~AudioVolumeLock() { stop(); }
    AudioVolumeLock(const AudioVolumeLock&) = delete;
    AudioVolumeLock& operator=(const AudioVolumeLock&) = delete;

    void start(std::filesystem::path cardLink, std::filesystem::path cardPath, bool verbose);
    void stop() noexcept;

private:
    std::jthread worker_;
};

} // namespace asb::platform::linux_backend
