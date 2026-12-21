// SPDX-License-Identifier: GPL-3.0-or-later
// C ABI adapted from upstream ASB WindowsLibViiperVirtualDualSense.cpp.
#include "platform/linux/ViiperDevice.h"
#include "platform/linux/AudioVolumeLock.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <deque>
#include <dlfcn.h>
#include <fstream>
#include <mutex>
#include <sys/eventfd.h>
#include <thread>
#include <unordered_map>
#include <unistd.h>

namespace asb::platform::linux_backend {
namespace {
using namespace std::chrono_literals;
using Handle = std::uintptr_t;
using ViiperBool = std::uint8_t;
using RawCallback = void(*)(std::uintptr_t, const std::uint8_t*, std::uint32_t);
using LogCallback = void(*)(int, const char*);

// The optional C callback can run on a Go worker. Use stderr, not the
// normal status/JSON stream, and suppress debug-level per-URB messages.
void viiperLog(int level, const char* message) noexcept {
    if (level >= 0 && message) std::fprintf(stderr, "[viiper] %s\n", message);
}

struct ServerConfig {
    char* address;
    std::uint64_t connectionTimeoutMs, deviceConnectTimeoutMs;
    std::uint32_t writeBatchFlushMs;
};
struct MetaState {
    const char* serial;
    const char* mac;
    const char* board;
    std::uint8_t battery;
    double temperature, voltage;
    const char* color;
};

struct FeedbackQueue {
    explicit FeedbackQueue(int fd) : fd(fd) {}
    ~FeedbackQueue() { ::close(fd); }
    const int fd;
    std::mutex mutex;
    std::deque<dualsense::DualSenseFeedback> frames;
    std::atomic_uint64_t outputs{0}, audio{0}, dropped{0};
};

std::mutex registryMutex;
std::unordered_map<std::uintptr_t, std::shared_ptr<FeedbackQueue>> registry;
std::atomic<std::uintptr_t> nextToken{1};

void rawOutput(std::uintptr_t token, const std::uint8_t* bytes, std::uint32_t size) noexcept {
    // A callback copied by Go before unregistering may arrive late. Resolve a
    // token to shared ownership, never dereference a potentially destroyed pad.
    try {
        std::shared_ptr<FeedbackQueue> queue;
        {
            std::lock_guard lock(registryMutex);
            auto found = registry.find(token);
            if (found == registry.end()) return;
            queue = found->second;
        }
        if (!bytes || size < 3 || size != 3U + bytes[1] + (unsigned(bytes[2]) << 8)) {
            ++queue->dropped;
            return;
        }
        dualsense::DualSenseFeedback frame{};
        if (!dualsense::decodeViiperFeedbackFrame(bytes[0], {bytes + 3, size - 3}, frame)) {
            ++queue->dropped;
            return;
        }
        const bool hid = frame.kind == dualsense::FeedbackKind::HidOutput;
        if (hid) ++queue->outputs; else ++queue->audio;
        std::lock_guard lock(queue->mutex);
        constexpr std::size_t capacity = 64;
        if (queue->frames.size() == capacity) {
            // Drop old audio before HID control updates. Never accumulate an
            // unbounded PCM backlog or let audio evict a trigger/LED report.
            const auto audio = std::find_if(queue->frames.begin(), queue->frames.end(), [](const auto& f) {
                return f.kind != dualsense::FeedbackKind::HidOutput;
            });
            if (audio != queue->frames.end()) queue->frames.erase(audio);
            else if (hid) queue->frames.pop_front();
            else { ++queue->dropped; return; }
            ++queue->dropped;
        }
        const bool wake = queue->frames.empty();
        queue->frames.push_back(frame);
        if (wake) {
            const std::uint64_t one = 1;
            ssize_t result;
            do { result = ::write(queue->fd, &one, sizeof(one)); } while (result < 0 && errno == EINTR);
        }
    } catch (...) {
        // C++ exceptions must not escape through cgo.
    }
}

template <typename Fn>
bool resolve(void* lib, const char* symbol, Fn& fn, std::string& error) {
    fn = reinterpret_cast<Fn>(::dlsym(lib, symbol));
    if (fn) return true;
    error = std::string("libVIIPER lacks ASB export ") + symbol;
    return false;
}

std::string macString(const std::array<std::uint8_t, 6>& address) {
    char value[18]{};
    std::snprintf(value, sizeof(value), "%02x:%02x:%02x:%02x:%02x:%02x",
                  address[5], address[4], address[3], address[2], address[1], address[0]);
    return value;
}

std::string readLine(const std::filesystem::path& path) {
    std::ifstream file(path);
    std::string line;
    std::getline(file, line);
    return line;
}

// Require the new HID device AND an ALSA card belonging to its USB parent.
// A successful usbip invocation alone does not prove the audio driver bound.
struct UsbDeviceStatus { std::filesystem::path hid, cardLink, cardPath; };
UsbDeviceStatus findAudioDevice(const std::filesystem::path& sysfs, const std::string& mac) {
    namespace fs = std::filesystem;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(sysfs / "bus/hid/devices", ec)) {
        if (!entry.path().filename().string().starts_with("0003:054C:0CE6.")) continue;
        std::ifstream info(entry.path() / "uevent");
        std::string line;
        bool identity = false;
        while (std::getline(info, line)) {
            std::transform(line.begin(), line.end(), line.begin(), [](unsigned char c) { return std::tolower(c); });
            if (line == "hid_uniq=" + mac) identity = true;
        }
        if (!identity) continue;
        auto path = fs::canonical(entry.path(), ec);
        if (ec) continue;
        const auto hidPath = path;
        if (hidPath.string().find("/vhci_hcd.") == std::string::npos) continue;
        for (; !path.empty() && path != path.root_path(); path = path.parent_path()) {
            if (readLine(path / "idVendor") != "054c" || readLine(path / "idProduct") != "0ce6") continue;
            for (const auto& card : fs::directory_iterator(sysfs / "class/sound", ec)) {
                if (!card.path().filename().string().starts_with("card")) continue;
                const auto real = fs::canonical(card.path(), ec);
                if (!ec && real.string().starts_with(path.string() + "/")) return {hidPath, card.path(), real};
            }
            return {hidPath, {}, {}};
        }
    }
    return {};
}
} // namespace

struct ViiperDevice::Impl {
    explicit Impl(std::string lib, std::filesystem::path root) : library(std::move(lib)), sysfs(std::move(root)) {}
    std::string library;
    std::filesystem::path sysfs, hidPath;
    void* lib = nullptr;
    Handle server = 0, device = 0;
    std::uint32_t bus = 0;
    std::uintptr_t token = 0;
    bool ready = false, waveform = false, waveform2k = false, frequencyBands = false, fallbackSafe = true, verbose = false;
    std::shared_ptr<FeedbackQueue> queue;
    AudioVolumeLock volumeLock;
    bool forceAudioVolume = true;
    TraceHandler trace;
    std::size_t traceLines = 0;
    std::chrono::steady_clock::time_point nextHealthCheck{};

    ViiperBool (*newServer)(ServerConfig*, Handle*, LogCallback) = nullptr;
    ViiperBool (*closeServer)(Handle) = nullptr;
    ViiperBool (*createBus)(Handle, std::uint32_t*) = nullptr;
    ViiperBool (*removeBus)(Handle, std::uint32_t) = nullptr;
    ViiperBool (*createDevice)(Handle, Handle*, std::uint32_t, ViiperBool, std::uint16_t, std::uint16_t, MetaState*) = nullptr;
    ViiperBool (*removeDevice)(Handle) = nullptr;
    ViiperBool (*setInput)(Handle, std::uint8_t*, std::uint32_t) = nullptr;
    ViiperBool (*setCallback)(Handle, RawCallback, std::uintptr_t) = nullptr;
    std::uint32_t (*patchVersion)() = nullptr;
};

ViiperDevice::ViiperDevice(std::string lib, std::filesystem::path sysfs)
    : impl_(std::make_unique<Impl>(std::move(lib), std::move(sysfs))) {}
ViiperDevice::~ViiperDevice() { close(); }

bool ViiperDevice::create(const std::array<std::uint8_t, 6>& address, bool waveform,
                          bool waveform2k, std::string& error) {
    close();
    auto& s = *impl_;
    s.fallbackSafe = true;
    const auto fail = [&](std::string message) {
        const auto hid = s.hidPath;
        close();
        // The kernel removes a USB/IP device asynchronously after TCP closes.
        // Do not create a second controller with an identical MAC if removal
        // has failed or is still pending.
        if (!hid.empty()) {
            std::error_code ec;
            const auto deadline = std::chrono::steady_clock::now() + 1s;
            while (std::filesystem::exists(hid, ec) && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(25ms);
            if (std::filesystem::exists(hid, ec)) {
                s.fallbackSafe = false;
                message += "; previous USB/IP device still exists. Inspect usbip port and detach it before retrying";
            }
        }
        error = std::move(message);
        return false;
    };
    s.lib = ::dlopen(s.library.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    if (!s.lib) return fail("Could not load patched libVIIPER.so: " + std::string(::dlerror()));
    if (!resolve(s.lib, "GetVIIPERASBPatchVersion", s.patchVersion, error) ||
        !resolve(s.lib, "NewUSBServerASBLoopback", s.newServer, error) ||
        !resolve(s.lib, "CloseUSBServer", s.closeServer, error) ||
        !resolve(s.lib, "CreateUSBBus", s.createBus, error) ||
        !resolve(s.lib, "RemoveUSBBus", s.removeBus, error) ||
        !resolve(s.lib, "CreateDualSenseDevice", s.createDevice, error) ||
        !resolve(s.lib, "RemoveDualSenseDevice", s.removeDevice, error) ||
        !resolve(s.lib, "SetDualSenseASBInputState", s.setInput, error) ||
        !resolve(s.lib, "SetDualSenseASBRawOutputCallback", s.setCallback, error)) return fail(error);
    if (s.patchVersion() < 14) return fail("libVIIPER requires ASB patch version 14 or newer");
    const int fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) return fail("Cannot create VIIPER feedback eventfd");
    try { s.queue = std::make_shared<FeedbackQueue>(fd); }
    catch (...) { ::close(fd); return fail("Cannot allocate VIIPER feedback queue"); }
    s.token = nextToken.fetch_add(1);
    { std::lock_guard lock(registryMutex); registry.emplace(s.token, s.queue); }
    // Unlike the Windows driver, Linux USB/IP supports binding explicitly to
    // IPv4 loopback. The server also rejects non-loopback clients.
    char listenAddress[] = "127.0.0.1:0";
    ServerConfig config{listenAddress, 30000, 5000, 1};
    if (!s.newServer(&config, &s.server, s.verbose ? viiperLog : nullptr) || !s.server)
        return fail("Could not start the local VIIPER USB/IP server");
    if (!s.createBus(s.server, &s.bus) || !s.bus)
        return fail("Could not create the VIIPER USB bus");

    const auto mac = macString(address);
    // Use the same controller identity as UHID and distinguish real pads.
    MetaState meta{};
    meta.mac = mac.c_str();
    if (!s.createDevice(s.server, &s.device, s.bus, true, 0, 0, &meta) || !s.device)
        return fail("USB/IP attach failed; install usbip, load vhci-hcd and authorize local USB/IP attachment (see README)");
    s.waveform = waveform;
    s.waveform2k = waveform && waveform2k;
    // ASB15 adds opt-in frequency-band envelopes. ASB14 remains usable
    // with the original spatial conversion if the installed library is old.
    s.frequencyBands = !waveform && s.patchVersion() >= 15;
    if (!s.setCallback(s.device, rawOutput, s.token))
        return fail("Could not register VIIPER feedback callback");
    auto input = dualsense::buildViiperInput({}, s.waveform, s.waveform2k, s.frequencyBands);
    if (!s.setInput(s.device, input.data(), static_cast<std::uint32_t>(input.size())))
        return fail("Could not initialize VIIPER input");

    const auto deadline = std::chrono::steady_clock::now() + 4s;
    bool audioReady = false;
    std::filesystem::path cardLink, cardPath;
    do {
        try {
            auto found = findAudioDevice(s.sysfs, mac);
            s.hidPath = std::move(found.hid);
            cardLink = std::move(found.cardLink);
            cardPath = std::move(found.cardPath);
            audioReady = !cardLink.empty();
        } catch (const std::filesystem::filesystem_error&) { s.hidPath.clear(); }
        if (audioReady) break;
        std::this_thread::sleep_for(50ms);
    } while (std::chrono::steady_clock::now() < deadline);
    if (!audioReady) {
        if (s.hidPath.empty())
            return fail("USB/IP attached but matching DualSense HID did not appear; check USB/IP enumeration and hid-playstation");
        return fail("USB/IP DualSense HID appeared, but its USB audio card did not; check snd-usb-audio");
    }
    if (s.forceAudioVolume) {
        try { s.volumeLock.start(std::move(cardLink), std::move(cardPath), s.verbose); }
        catch (...) { std::fprintf(stderr, "Could not start virtual DualSense audio volume enforcement.\n"); }
    }
    s.nextHealthCheck = std::chrono::steady_clock::now() + 1s;
    s.ready = true;
    if (s.trace) s.trace("CREATE USB/IP VIIPER DualSense with USB audio");
    if (s.verbose && !s.waveform) {
        viiperLog(0, s.frequencyBands
            ? "Audio rumble: frequency bands (100 Hz crossover, strong/weak)"
            : "Audio rumble: legacy spatial envelopes (ASB14 library)");
    }
    error.clear();
    return true;
}

void ViiperDevice::close() noexcept {
    auto& s = *impl_;
    s.ready = false;
    s.volumeLock.stop();
    // Remove token first, so even callbacks delayed until after this object is
    // destroyed cannot touch it. Pending callbacks keep only the queue alive.
    if (s.token) {
        std::lock_guard lock(registryMutex);
        registry.erase(s.token);
        s.token = 0;
    }
    if (s.device && s.setCallback) (void)s.setCallback(s.device, nullptr, 0);
    if (s.device && s.removeDevice) (void)s.removeDevice(s.device);
    if (s.bus && s.server && s.removeBus) (void)s.removeBus(s.server, s.bus);
    if (s.server && s.closeServer) (void)s.closeServer(s.server);
    s.device = s.bus = s.server = 0;
    s.queue.reset();
    s.hidPath.clear();
    if (s.lib) { ::dlclose(s.lib); s.lib = nullptr; } // RTLD_NODELETE retains Go runtime.
}
bool ViiperDevice::started() const noexcept { return impl_->ready; }
bool ViiperDevice::canFallback() const noexcept { return impl_->fallbackSafe; }
int ViiperDevice::nativeHandle() const noexcept { return impl_->queue ? impl_->queue->fd : -1; }
std::uint64_t ViiperDevice::outputs() const noexcept { return impl_->queue ? impl_->queue->outputs.load() : 0; }
std::uint64_t ViiperDevice::audioFrames() const noexcept { return impl_->queue ? impl_->queue->audio.load() : 0; }
std::uint64_t ViiperDevice::droppedFeedback() const noexcept { return impl_->queue ? impl_->queue->dropped.load() : 0; }
void ViiperDevice::setTraceHandler(TraceHandler handler) { impl_->trace = std::move(handler); }
void ViiperDevice::setVerbose(bool enabled) noexcept { impl_->verbose = enabled; }
void ViiperDevice::setForceAudioVolume(bool enabled) noexcept { impl_->forceAudioVolume = enabled; }

bool ViiperDevice::update(const dualsense::DualSenseInputState& state, std::string& error) {
    auto& s = *impl_;
    if (!s.ready) { error = "VIIPER DualSense is not connected"; return false; }
    const auto now = std::chrono::steady_clock::now();
    if (now >= s.nextHealthCheck) {
        std::error_code ec;
        if (!std::filesystem::exists(s.hidPath, ec)) { error = "USB/IP DualSense disappeared"; return false; }
        s.nextHealthCheck = now + 1s;
    }
    auto input = dualsense::buildViiperInput(state, s.waveform, s.waveform2k, s.frequencyBands);
    if (!s.setInput(s.device, input.data(), static_cast<std::uint32_t>(input.size()))) {
        error = "VIIPER DualSense input update failed"; return false;
    }
    return true;
}

bool ViiperDevice::dispatch(const Handler& handler, std::string& error, unsigned budget) {
    auto& s = *impl_;
    const auto queue = s.queue;
    if (!queue) { error = "VIIPER feedback queue is closed"; return false; }
    for (unsigned i = 0; i < budget; ++i) {
        dualsense::DualSenseFeedback frame;
        {
            std::lock_guard lock(queue->mutex);
            if (queue->frames.empty()) break;
            frame = queue->frames.front();
            queue->frames.pop_front();
            if (queue->frames.empty()) {
                std::uint64_t count;
                ssize_t result;
                do { result = ::read(queue->fd, &count, sizeof(count)); } while (result < 0 && errno == EINTR);
            }
        }
        if (s.trace && frame.kind == dualsense::FeedbackKind::HidOutput && s.traceLines++ < 8192)
            s.trace("VIIPER HID output enable=" + std::to_string(frame.enableBits1));
        if (handler) handler(frame);
    }
    return true;
}
} // namespace asb::platform::linux_backend
