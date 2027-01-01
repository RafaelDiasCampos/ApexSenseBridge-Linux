#include "core/ApexProfileRestoreGuard.h"
#include "core/ApexMotionDiagnosticGuard.h"
#include "dualsense/AdaptiveTriggerBridge.h"
#include "dualsense/LightbarBridge.h"
#include "dualsense/RumbleBridge.h"
#include "dualsense/EffectStrength.h"
#include "flydigi/Apex5Device.h"
#include "flydigi/Apex5Input.h"
#include "flydigi/Apex5Protocol.h"
#include "platform/linux/EvdevRumble.h"
#include "platform/linux/EvdevGrab.h"
#include "platform/linux/AsyncDiagnostics.h"
#include "platform/linux/BridgeLifecycle.h"
#include "platform/linux/InputPump.h"
#include "platform/linux/FeedbackBridge.h"
#include "platform/linux/InputStream.h"
#include "platform/linux/RuntimeSupport.h"
#include "platform/linux/BackendPad.h"

#include <algorithm>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <poll.h>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unistd.h>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
namespace linux_backend = asb::platform::linux_backend;
volatile std::sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }

using linux_backend::Options;

void require(bool ok, const std::string& error) {
    if (!ok) throw std::runtime_error(error.empty() ? "Operation failed" : error);
}

void controllerRequire(bool ok, const std::string& error) {
    if (!ok) throw linux_backend::ControllerUnavailable(error.empty() ? "Controller unavailable" : error);
}

struct BridgeContext {
    const Options& options;
    linux_backend::StatusFile& telemetry;
    Clock::time_point started = Clock::now();
    Clock::time_point deadline;
    std::ofstream traceFile;
    linux_backend::AsyncDiagnostics diagnostics;
    linux_backend::ControllerSelector selector;
    linux_backend::DeferredSettings settings;
    linux_backend::BackendPad virtualPad;
    linux_backend::FeedbackState feedback;
    linux_backend::IdlePad idle;

    BridgeContext(const Options& o, linux_backend::StatusFile& status)
        : options(o), telemetry(status),
          deadline(o.command == "bridge" && o.timed ? started + std::chrono::seconds(o.seconds) : Clock::time_point::max()),
          selector(o.device), idle(virtualPad, feedback) {
        virtualPad.setVerbose(o.verbose);
        virtualPad.setForceAudioVolume(o.forceAudioVolume);
        if (!o.traceFile.empty()) {
            traceFile.open(o.traceFile, std::ios::out | std::ios::trunc);
            require(traceFile.is_open(), "Cannot open HID trace file: " + o.traceFile);
            traceFile << "ApexSenseBridge Linux HID trace v10 (persistent virtual controller, automatic reconnect)\n" << std::flush;
            require(bool(traceFile), "Cannot write HID trace: " + o.traceFile);
            virtualPad.setTraceHandler([this](std::string_view line) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
                diagnostics.submit([this, elapsed, line = std::string(line)] {
                    traceFile << elapsed << "ms " << line << '\n' << std::flush;
                    require(bool(traceFile), "Cannot write HID trace");
                });
            });
        }
    }
    void checkIdle() { if (idle.failed()) throw std::runtime_error(idle.error()); }
    bool ended() const { return stopping || Clock::now() >= deadline; }
    void wait() {
        for (unsigned i = 0; i < 5 && !ended(); ++i) {
            checkIdle();
            if (diagnostics.failed()) throw std::runtime_error(diagnostics.error());
            std::this_thread::sleep_for(100ms);
        }
    }
};

// Restore settings after normal stop, startup failure, signal or exception.
// No settings are saved to flash. SIGKILL/power loss cannot run this cleanup.
class SessionRestore {
public:
    SessionRestore(asb::flydigi::Apex5Device& device, std::uint8_t slot,
                   asb::flydigi::InputTransportStatus transport, linux_backend::SessionStatus* status,
                   linux_backend::DeferredSettings* settings, bool manageProfile)
        : device_(device), profile_(device, slot), transport_(transport), motion_(device),
          status_(status), originalSlot_(slot), settings_(settings), manageProfile_(manageProfile) {
        if (!manageProfile_) profile_.dismiss();
        if (settings_) {
            settings_->pending = settings_->profilePending = manageProfile_;
            settings_->apex6MotionPending = false; settings_->model = device.identity()->deviceType();
            settings_->originalSlot = slot; settings_->transport = transport;
            settings_->rgb.reset();
        }
    }
    ~SessionRestore() { (void)restore(); }
    bool enableLightbar(std::uint8_t slot, unsigned maxBrightness, bool required) {
        lightbar_ = std::make_unique<asb::dualsense::LightbarBridge>(device_, slot,
            asb::dualsense::LightbarBridgeOptions{20ms, true, static_cast<std::uint8_t>(maxBrightness)});
        if (lightbar_->failed()) {
            const auto error = "Could not initialize RGB: " + lightbar_->error();
            if (required || device_.identity()->isApex5()) controllerRequire(false, error);
            std::cerr << error << "; continuing without RGB sync.\n";
            lightbar_.reset();
            return false;
        }
        if (settings_) {
            settings_->rgbSlot = slot; settings_->rgb = lightbar_->backup();
            if (device_.identity()->isApex6()) settings_->pending = true;
        }
        return true;
    }
    asb::dualsense::LightbarBridge* lightbar() const { return lightbar_.get(); }
    linux_backend::FeedbackBridge& enableFeedback(const Options& options) {
        feedback_ = std::make_unique<linux_backend::FeedbackBridge>(device_, options);
        return *feedback_;
    }
    bool enableMotion(std::string& error) {
        const bool ok = motion_.enable(error);
        if (settings_ && motion_.needsApex6Restore()) {
            settings_->pending = settings_->apex6MotionPending = true;
        }
        return ok;
    }
    void enableBatteryRefresh(const linux_backend::InputPipeline& pipeline) {
        battery_ = std::make_unique<linux_backend::BatteryRefresh>(device_,
            device_.identity()->isApex6() ? 15s : 30s, pipeline.batteryReplies());
    }
    std::uint64_t batteryFailures() const { return battery_ ? battery_->failures() : 0; }
    void disconnected() noexcept {
        if (done_) return;
        done_ = true; succeeded_ = false;
        profile_.dismiss();
        motion_.dismissApex6();
        try {
            if (battery_) battery_->stop();
            if (lightbar_) lightbar_->stopWithoutRestore();
            std::string ignored;
            if (feedback_) (void)feedback_->stop(ignored);
            else device_.stopAsyncWrites();
        } catch (...) { /* Original settings remain in the deferred checkpoint. */ }
        if (status_) status_->cleanupOk = false;
    }
    bool restore() noexcept {
        if (done_) return succeeded_;
        done_ = true;
        try {
            if (battery_) battery_->stop();
            std::string error;
            const auto attempt = [&](bool ok, const char* description) {
                if (!ok) {
                    std::cerr << description << ": " << error << '\n'; succeeded_ = false;
                    if (status_) status_->error += std::string(description) + ": " + error + "\n";
                }
                error.clear();
            };
            if (feedback_) attempt(feedback_->stop(error), "Could not stop controller feedback");
            else if (device_.identity()->supportsAdaptiveTriggers()) {
                attempt(device_.stopRumble(error), "Could not stop rumble");
                attempt(device_.clearAll(error), "Could not clear triggers");
            }
            // Stop/join the RGB worker before restoring profiles and routing.
            if (lightbar_) {
                lightbar_->restore();
                error = lightbar_->error();
                attempt(!lightbar_->failed(), "Could not complete RGB synchronization/restore lighting");
            }
            attempt(motion_.restore(error), "Could not restore motion routing");
            if (manageProfile_) {
                const bool profileOk = profile_.restore(error);
                attempt(profileOk, "Could not restore onboard profile");
                if (profileOk && status_) status_->activeProfile = originalSlot_ + 1;
                profile_.dismiss(); // Avoid a later profile application undoing transport restoration.
            }
            if (device_.identity()->isApex5()) {
                // Profile effects/routing may be applied about one second after ACK.
                std::this_thread::sleep_for(1100ms);
                attempt(device_.setInputTransport(transport_.controllerData, transport_.rawData, error),
                        "Could not restore input routing; reconnect the controller");
            }
        } catch (...) {
            profile_.dismiss();
            succeeded_ = false;
            std::cerr << "Controller cleanup failed; reconnect the controller.\n";
            if (status_) status_->error += "Controller cleanup failed; reconnect the controller.\n";
        }
        if (settings_ && succeeded_) { settings_->pending = settings_->profilePending = settings_->apex6MotionPending = false; settings_->rgb.reset(); }
        if (status_) status_->cleanupOk = succeeded_;
        return succeeded_;
    }
private:
    asb::flydigi::Apex5Device& device_;
    asb::ApexProfileRestoreGuard profile_;
    asb::flydigi::InputTransportStatus transport_;
    asb::ApexMotionDiagnosticGuard motion_;
    std::unique_ptr<asb::dualsense::LightbarBridge> lightbar_;
    std::unique_ptr<linux_backend::BatteryRefresh> battery_;
    std::unique_ptr<linux_backend::FeedbackBridge> feedback_;
    linux_backend::SessionStatus* status_;
    std::uint8_t originalSlot_;
    linux_backend::DeferredSettings* settings_;
    bool manageProfile_ = false;
    bool done_ = false, succeeded_ = true;
};

std::optional<asb::dualsense::DualSenseInputState> readState(linux_backend::InputStream& stream,
                                                          linux_backend::InputPipeline& pipeline,
                                                          std::chrono::milliseconds timeout) {
    std::array<std::uint8_t, 4096> buffer{};
    std::size_t size = 0;
    std::string error;
    const auto status = stream.read(buffer, timeout, size, error);
    controllerRequire(status != asb::platform::HidReadStatus::Error, error);
    if (status != asb::platform::HidReadStatus::Data) return std::nullopt;
    return pipeline.decode({buffer.data(), size});
}

std::optional<asb::dualsense::DualSenseInputState> initialState(linux_backend::InputStream& stream,
                                                           linux_backend::InputPipeline& pipeline, Clock::time_point sessionDeadline) {
    const auto deadline = std::min(Clock::now() + 1500ms, sessionDeadline);
    unsigned reports = 0;
    while (!stopping && Clock::now() < deadline) {
        if (auto state = readState(stream, pipeline, 20ms); state && ++reports >= 3) return state;
    }
    return std::nullopt;
}

// Stable, locally administered synthetic address, unique for each USB location.
std::array<std::uint8_t, 6> addressFor(const asb::HidDeviceInfo& info) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto c : info.containerId + info.serial) { hash ^= static_cast<unsigned>(c); hash *= 1099511628211ULL; }
    std::array<std::uint8_t, 6> address{};
    for (unsigned i = 0; i < 5; ++i) address[i] = static_cast<std::uint8_t>(hash >> (8 * i));
    address[5] = 0x02;
    return address;
}

int runAttempt(BridgeContext& context, const asb::HidDeviceInfo* chosen = nullptr) {
    const auto& options = context.options;
    auto& telemetry = context.telemetry;
    auto& traceFile = context.traceFile;
    auto& diagnostics = context.diagnostics;
    const auto traceStart = context.started;
    if (options.command == "help") { linux_backend::printHelp(); return 0; }
    if (options.command == "version") { std::cout << "ApexSenseBridge " ASB_RELEASE_LABEL " Linux v10\n"; return 0; }
    std::string error;
    auto candidates = chosen ? std::vector<asb::HidDeviceInfo>{*chosen} : asb::flydigi::Apex5Device::findCandidates(error);
    require(error.empty(), error);
    if (options.command == "list") {
        if (options.json) { std::cout << linux_backend::candidatesJson(candidates) << '\n'; return 0; }
        for (const auto& info : candidates) {
            std::cout << std::filesystem::path(info.path).string() << "  VID:PID "
                      << std::hex << std::setfill('0') << std::setw(4) << info.vendorId << ':'
                      << std::setw(4) << info.productId << std::dec
                      << "  input=" << info.inputReportLength << " output=" << info.outputReportLength << '\n';
        }
        if (candidates.empty()) std::cout << "No Apex 4/5/6 vendor interfaces found. Connect USB/2.4 GHz and wake the controller.\n";
        else std::cout << "Candidates only; the controller model is verified before any trigger writes.\n";
        return 0;
    }
    if (options.command == "diagnose") {
        const bool uhid = ::access("/dev/uhid", R_OK | W_OK) == 0;
        const bool driver = std::filesystem::exists("/sys/bus/hid/drivers/playstation");
        const bool vhci = std::filesystem::exists("/sys/module/vhci_hcd");
        const bool audio = std::filesystem::exists("/sys/module/snd_usb_audio");
        const bool usbip = ::access("/usr/bin/usbip", X_OK) == 0 || ::access("/usr/sbin/usbip", X_OK) == 0;
        if (options.json)
            std::cout << "{\"uhid_read_write\":" << (uhid ? "true" : "false")
                      << ",\"hid_playstation_registered\":" << (driver ? "true" : "false")
                      << ",\"vhci_hcd_loaded\":" << (vhci ? "true" : "false")
                      << ",\"snd_usb_audio_loaded\":" << (audio ? "true" : "false")
                      << ",\"usbip_available\":" << (usbip ? "true" : "false")
                      << ",\"devices\":" << linux_backend::candidatesJson(candidates) << "}\n";
        else {
            std::cout << "UHID read/write access: " << (uhid ? "yes" : "no; check module and udev rules")
                      << "\nPlayStation HID driver registered: " << (driver ? "yes" : "no; check hid-playstation support")
                      << "\nUSB/IP tool installed: " << (usbip ? "yes" : "no")
                      << "\nUSB/IP client module loaded: " << (vhci ? "yes" : "no")
                      << "\nUSB audio module loaded: " << (audio ? "yes" : "no")
                      << "\nApex candidates and permissions: " << linux_backend::candidatesJson(candidates) << '\n';
        }
        return 0;
    }
    if (!chosen && !options.device.empty()) {
        std::erase_if(candidates, [&](const auto& info) { return std::filesystem::path(info.path) != options.device; });
    }
    require(!candidates.empty(), "No matching Apex vendor interface. Run 'ApexSenseBridge list'; use USB/2.4 GHz, not Bluetooth.");
    require(candidates.size() == 1, "More than one vendor interface found; select one with --device /dev/hidrawN.");
    auto device = asb::flydigi::Apex5Device::open(candidates.front(), error);
    require(device || !error.starts_with("Another bridge holds "), error);
    controllerRequire(device.has_value(), error);
    controllerRequire(device->verifyIdentity(error, [&context] { return context.ended(); }, true), error);
    if (options.command == "bridge") {
        context.selector.remember(device->info(), device->identity()->deviceType());
        controllerRequire(context.settings.recover(*device, error), error);
    }
    const bool apex5 = device->identity()->isApex5();
    const bool apex6 = device->identity()->isApex6();
    const bool realtime = device->identity()->supportsRealtimeHaptics();
    const bool pro = apex6 && device->identity()->supportsProfileSlots();
    const bool motionCapable = pro && asb::flydigi::apex6::hasImu(device->identity()->features());
    const bool manageProfile = apex5 || (pro && (options.apexProfile || options.command == "test-profile-switch"));
    if (!options.json && (options.command != "bridge" || options.verbose)) std::cout << device->identity()->describe() << " via " << device->identity()->connectionName() << std::endl;
    telemetry.status.device = std::filesystem::path(device->info().path).string();
    telemetry.status.connection = device->identity()->connectionName();
    telemetry.status.battery = device->identity()->batteryPercent();
    telemetry.status.chargeState = device->identity()->chargeState();
    telemetry.status.model = device->identity()->describe();
    telemetry.status.feedbackBackend = realtime ? "apex6-vcm" : apex6 ? "kernel-ff-rumble" : "forceadapt";
    telemetry.status.batteryAvailable = device->identity()->hasBatteryLevel();
    telemetry.status.motionSupported = !apex6 || motionCapable;
    telemetry.status.rgbSupported = apex5 || pro;
    if (options.command == "identify") {
        if (options.json) std::cout << linux_backend::identityJson(device->info(), *device->identity()) << '\n';
        else if (device->identity()->hasBatteryLevel()) std::cout << "Battery: " << unsigned(device->identity()->batteryPercent()) << "%"
                       << (device->identity()->isCharging() ? " (charging)" : "") << '\n';
        else std::cout << "Battery level unavailable for this model.\n";
        return 0;
    }
    if (context.ended()) { telemetry.status.cleanupOk = !context.settings.pending; return 0; }
    if (options.nativeRumble) {
        // Independent comparison: use the kernel gamepad belonging to this
        // verified Apex 5. No vendor rumble, profile, trigger or virtual-pad
        // changes are made during the native test.
        require(apex5, "--native-rumble currently requires a verified Apex 5");
        linux_backend::EvdevInput native;
        require(native.open(device->info(), false, error), error);
        require(native.hasRumble(), "The Apex 5 native gamepad does not expose writable FF_RUMBLE; select PC/XInput mode and check event-node permissions");
        linux_backend::EvdevRumble rumble(native.nativeHandle(), options.rumbleStrength);
        require(!rumble.failed(), rumble.error());
        telemetry.status.feedbackBackend = "kernel-ff-rumble";
        std::cout << "Native FF_RUMBLE via " << native.path() << ": strong="
                  << options.leftMotor << ", weak=" << options.rightMotor
                  << " (strength " << options.rumbleStrength << "%). Ctrl+C stops early.\n" << std::flush;
        rumble.set(options.leftMotor, options.rightMotor);
        const auto deadline = Clock::now() + std::chrono::seconds(options.seconds);
        while (!stopping && Clock::now() < deadline && !rumble.failed())
            std::this_thread::sleep_for(20ms);
        const bool stopped = rumble.stop(error);
        telemetry.status.cleanupOk = stopped;
        require(stopped, error);
        return 0;
    }
    require(apex5 || pro || (!options.apexProfile && options.command != "test-profile-switch"), "Onboard profile selection is supported on Apex 5 and Apex 6 Pro only");
    require(apex5 || pro || options.command != "test-rgb", "RGB synchronization is supported on Apex 5 and Apex 6 Pro only");
    require(apex5 || pro || !options.lightbarRequested, "RGB synchronization is supported on Apex 5 and Apex 6 Pro only");
    require(!apex6 || motionCapable || options.command != "test-gyro", "This Apex 6 does not advertise supported motion input");
    require(!apex6 || realtime || options.command != "test-triggers", "Standard Apex 6 has no supported adaptive-trigger hardware; Pro trigger haptics require a verified Pro identity");
    if (options.command == "reset") {
        if (realtime) require(device->disableApex6Haptics(error), error);
        else if (!apex6) {
            controllerRequire(device->clearAll(error), error);
            controllerRequire(device->stopRumble(error), error);
        }
        std::cout << (apex6 && !realtime ? "Standard Apex 6 rumble is owned and released by the bridge's kernel client.\n" : "Both trigger effects and grip rumble stopped.\n");
        return 0;
    }
    linux_backend::EvdevInput mappedInput;
    const bool needsMappedInput = options.command == "bridge" || options.command == "input-status" ||
        options.command == "test-gyro" || (options.command == "test-triggers" && !options.sweep) ||
        (options.command == "test-rumble" && !realtime);
    if (apex6 && needsMappedInput)
        controllerRequire(mappedInput.open(device->info(), options.command == "bridge" && options.grab, error), error);
    // On Apex 5 in PC/XInput mode, route grip rumble through the separate xpad
    // FF_RUMBLE interface so high-rate vibration cannot starve vendor HID raw input.
    std::optional<linux_backend::EvdevInput> apex5NativeRumble;
    if (apex5 && options.command == "bridge") {
        std::string nativeRumbleError;
        auto& candidate = apex5NativeRumble.emplace();
        if (!candidate.open(device->info(), options.grab, nativeRumbleError) || !candidate.hasRumble()) {
            apex5NativeRumble.reset();
        }
    }
    asb::flydigi::ProfileStatus profile{};
    asb::flydigi::InputTransportStatus transport{};
    if (manageProfile) {
        controllerRequire(device->readProfileStatus(profile, error), error);
        require(!profile.switchBank, "Switch profile bank is unsupported; select PC/XInput or DInput mode.");
        if (apex5) controllerRequire(device->readInputTransportStatus(transport, error), error);
    }
    SessionRestore restore(*device, profile.slot, transport, &telemetry.status,
                           options.command == "bridge" ? &context.settings : nullptr, manageProfile);
    try {
        telemetry.status.originalProfile = manageProfile ? profile.slot + 1 : 0;
        telemetry.status.activeProfile = manageProfile ? profile.slot + 1 : 0;
        auto activeSlot = options.apexProfile.value_or(profile.slot);
        if (options.command == "test-profile-switch" && !options.apexProfile) activeSlot = (profile.slot + 1) % 4;
        if (activeSlot != profile.slot) {
            controllerRequire(linux_backend::selectProfile(*device, activeSlot, error), error);
            telemetry.status.activeProfile = activeSlot + 1;
        }
        if (options.command == "test-profile-switch") {
            std::cout << "Temporary onboard profile: " << unsigned(activeSlot + 1) << "; original: " << unsigned(profile.slot + 1) << '\n' << std::flush;
            const auto deadline = Clock::now() + std::chrono::seconds(options.seconds);
            while (!stopping && Clock::now() < deadline) std::this_thread::sleep_for(20ms);
            return restore.restore() ? 0 : 1;
        }
        if (context.ended()) return restore.restore() ? 0 : 1;
        if (!apex6) {
            controllerRequire(device->clearAll(error), error);
            controllerRequire(device->stopRumble(error), error);
        }
        auto& feedbackBridge = restore.enableFeedback(options);
        if (apex5NativeRumble) feedbackBridge.enableEvdevRumble(apex5NativeRumble->nativeHandle());
        if (apex6 && !realtime && mappedInput.hasRumble()) feedbackBridge.enableEvdevRumble(mappedInput.nativeHandle());
        if (apex6 && !realtime && !mappedInput.hasRumble()) {
            telemetry.status.feedbackBackend = "unavailable";
            if (!options.json) std::cout << "Kernel FF_RUMBLE is unavailable; forwarding controls without feedback.\n";
        }
        feedbackBridge.setLogHandler([&diagnostics, verbose = options.verbose](std::string_view line) {
            if (!verbose) return;
            diagnostics.submit([line = std::string(line)] { std::cerr << line << '\n'; });
        });
        if (options.command == "test-rumble") {
            require(feedbackBridge.diagnosticGrips(options.leftMotor, options.rightMotor, error), error);
            if (options.verbose && apex5) {
                const auto low = asb::dualsense::scaleRumbleStrength(options.leftMotor, options.rumbleStrength);
                const auto high = asb::dualsense::scaleRumbleStrength(options.rightMotor, options.rumbleStrength);
                const auto report = asb::flydigi::buildRumble(low, high);
                std::cout << "Apex 5 vendor HID write accepted: low=" << unsigned(low)
                          << ", high=" << unsigned(high) << "; report:";
                for (const auto byte : report)
                    std::cout << ' ' << std::hex << std::setw(2) << std::setfill('0') << unsigned(byte);
                std::cout << std::dec << std::setfill(' ') << '\n' << std::flush;
            }
            if (realtime) require(feedbackBridge.start(error), error);
            std::cout << "Mild grip rumble for " << options.seconds << " seconds. Ctrl+C stops early.\n" << std::flush;
            const auto deadline = Clock::now() + std::chrono::seconds(options.seconds);
            while (!stopping && Clock::now() < deadline && !feedbackBridge.failed()) std::this_thread::sleep_for(20ms);
            feedbackBridge.poll();
            if (feedbackBridge.failed()) controllerRequire(false, feedbackBridge.error());
            return restore.restore() ? 0 : 1;
        }
        if (options.command == "test-triggers") {
            require(realtime || (!options.sweep && !asb::dualsense::apex6WeaponPresetFromName(options.mode)),
                    "Weapon presets and --sweep require a verified Apex 6 Pro");
            auto testOptions = options;
            testOptions.strength = 100; // The selected feedback backend applies gain once.
            for (const auto side : {asb::TriggerSide::Left, asb::TriggerSide::Right}) {
                if ((options.side == "lt" && side == asb::TriggerSide::Right) ||
                    (options.side == "rt" && side == asb::TriggerSide::Left)) continue;
                if (realtime) require(feedbackBridge.diagnosticApex6Trigger(side, error), error);
                else require(feedbackBridge.diagnosticTrigger(linux_backend::triggerTestCommand(testOptions, side), error), error);
            }
            if (realtime) require(feedbackBridge.start(error), error);
            std::cout << options.mode << " on " << options.side << ", level " << options.level << " for " << options.seconds << " seconds. Ctrl+C stops early.\n" << std::flush;
            const auto began = Clock::now();
            const auto deadline = began + std::chrono::seconds(options.seconds);
            if (realtime) std::cout << (options.sweep ? "Scripted trigger sweep.\n" : "Press and release the selected trigger during the test.\n") << std::flush;
            while (!stopping && Clock::now() < deadline && !feedbackBridge.failed()) {
                if (!realtime) { std::this_thread::sleep_for(20ms); continue; }
                if (options.sweep) {
                    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count();
                    const auto position = asb::dualsense::apex6TestSweepPosition(elapsed);
                    feedbackBridge.updateTriggerPositions(options.side == "rt" ? 0 : position,
                                                          options.side == "lt" ? 0 : position);
                    std::this_thread::sleep_for(10ms);
                } else {
                    auto physical = mappedInput.snapshot();
                    feedbackBridge.updateTriggerPositions(physical.l2, physical.r2);
                    pollfd ready{mappedInput.nativeHandle(), POLLIN, 0};
                    const auto result = mappedInput.buffered() ? 1 : ::poll(&ready, 1, 10);
                    require(result >= 0 || errno == EINTR, "Cannot wait for trigger travel");
                    if (result > 0) {
                        std::optional<asb::dualsense::DualSenseInputState> sample;
                        require(mappedInput.read(sample, error) != asb::platform::HidReadStatus::Error, error);
                        if (sample) feedbackBridge.updateTriggerPositions(sample->l2, sample->r2);
                    }
                }
            }
            feedbackBridge.poll();
            if (feedbackBridge.failed()) controllerRequire(false, feedbackBridge.error());
            if (realtime) std::cout << "Haptic frames: " << feedbackBridge.hapticFrames() << '\n';
            return restore.restore() ? 0 : 1;
        }

        if ((apex5 || pro) && ((options.command == "bridge" &&
            (apex5 ? options.lightbar : options.lightbarRequested)) || options.command == "test-rgb"))
            restore.enableLightbar(activeSlot, options.lightbarBrightness, options.command == "test-rgb");
        auto* lightbar = restore.lightbar();
        if (options.command == "test-rgb") {
            std::vector<std::array<std::uint8_t, 3>> colors{{255, 0, 0}, {0, 255, 0}, {0, 0, 255}};
            if (options.color) colors = {*options.color};
            for (const auto& color : colors) {
                if (stopping) break;
                asb::dualsense::DualSenseFeedback feedback;
                feedback.hasLightbar = true;
                feedback.lightbarRed = color[0]; feedback.lightbarGreen = color[1]; feedback.lightbarBlue = color[2];
                const auto previousWrites = lightbar->stats().writes;
                lightbar->handle(feedback);
                const auto deadline = Clock::now() + 3s;
                while (!stopping && !lightbar->failed() && lightbar->stats().writes == previousWrites && Clock::now() < deadline)
                    std::this_thread::sleep_for(2ms);
                controllerRequire(!lightbar->failed(), lightbar->error());
                if (stopping) break;
                require(lightbar->stats().writes > previousWrites, "RGB update timed out");
                std::cout << "RGB: " << unsigned(color[0]) << ',' << unsigned(color[1]) << ',' << unsigned(color[2]) << '\n' << std::flush;
                const auto until = Clock::now() + std::chrono::seconds(options.seconds);
                while (!stopping && Clock::now() < until) std::this_thread::sleep_for(20ms);
            }
            return restore.restore() ? 0 : 1;
        }

        linux_backend::InputStream inputStream;
        linux_backend::InputPipeline pipeline(*device->identity(), options);
        std::optional<asb::dualsense::DualSenseInputState> input;
        if (apex6) {
            input = mappedInput.snapshot();
            controllerRequire(inputStream.open(device->info(), error), error);
            if (motionCapable) {
                std::string motionError;
                if (!restore.enableMotion(motionError)) {
                    telemetry.status.motionSupported = false;
                    require(options.command != "test-gyro", motionError);
                    std::cerr << "Motion unavailable: " << motionError << '\n';
                }
            }
        }
        else {
            controllerRequire(inputStream.open(device->info(), error), error);
            if (apex5) controllerRequire(device->setInputTransport(true, true, error), error);
            input = initialState(inputStream, pipeline, context.deadline);
        }
        if (apex5 && !input && !context.ended()) {
            // Firmware can acknowledge raw input while not emitting it; restart once.
            controllerRequire(device->setInputTransport(true, false, error), error);
            controllerRequire(device->setInputTransport(true, true, error), error);
            input = initialState(inputStream, pipeline, context.deadline);
        }
        if (context.ended()) return restore.restore() ? 0 : 1;
        controllerRequire(input.has_value(), "Apex raw input did not start. For Apex 4 use DInput; wake/reconnect the controller and close other controller tools.");
        if (apex5 || apex6) restore.enableBatteryRefresh(pipeline);

        if (options.command == "test-gyro" || options.command == "input-status") {
            if (!options.json) std::cout << "Move the controls and rotate/tilt the controller. Gyro sensitivity: " << options.gyroStrength << "%.\n";
            const auto deadline = Clock::now() + std::chrono::seconds(options.seconds);
            auto lastInput = Clock::now(), lastPrint = Clock::now() - 200ms;
            std::uint64_t reports = 0, rotationReports = 0;
            while (!stopping && Clock::now() < deadline) {
                std::optional<asb::dualsense::DualSenseInputState> state;
                if (apex6) {
                    pollfd ready{mappedInput.nativeHandle(), POLLIN, 0};
                    const int result = mappedInput.buffered() ? 1 : ::poll(&ready, 1, 20);
                    require(result >= 0 || errno == EINTR, "Cannot wait for gamepad input");
                    if (result > 0) require(mappedInput.read(state, error) != asb::platform::HidReadStatus::Error, error);
                } else state = readState(inputStream, pipeline, 20ms);
                if (apex6) {
                    std::array<std::uint8_t, 4096> packet{};
                    for (unsigned i = 0; i < 32; ++i) {
                        std::size_t size = 0;
                        const auto result = inputStream.read(packet, 0ms, size, error);
                        require(result != asb::platform::HidReadStatus::Error, error);
                        if (result != asb::platform::HidReadStatus::Data) break;
                        if (pipeline.consumeApex6Metadata({packet.data(), size}, Clock::now())) {
                            ++reports;
                            const auto fused = pipeline.mergeApex6Metadata(state.value_or(*input), Clock::now());
                            if (fused.gyroX || fused.gyroY || fused.gyroZ) ++rotationReports;
                        }
                    }
                }
                if (state) {
                    input = state;
                    lastInput = Clock::now();
                    ++reports;
                    if (state->gyroX || state->gyroY || state->gyroZ) ++rotationReports;
                }
                require(apex6 || Clock::now() - lastInput < 1500ms, "Apex motion input stopped");
                if (Clock::now() - lastPrint >= 200ms) {
                    auto displayed = pipeline.mergeApex6Metadata(*input, Clock::now());
                    if (options.json) std::cout << linux_backend::inputJson(displayed) << '\n' << std::flush;
                    else {
                        if (options.command == "input-status") std::cout << "Buttons: " << input->buttons << " dpad: " << unsigned(input->dpad)
                            << " sticks: " << unsigned(input->lx) << ',' << unsigned(input->ly) << ',' << unsigned(input->rx) << ',' << unsigned(input->ry)
                            << " LT/RT: " << unsigned(input->l2) << '/' << unsigned(input->r2) << " battery: " << unsigned(displayed.batteryPercent) << "%  ";
                        std::cout << "Gyro: " << displayed.gyroX << ',' << displayed.gyroY << ',' << displayed.gyroZ
                                  << "  Accel: " << displayed.accelX << ',' << displayed.accelY << ',' << displayed.accelZ << '\n' << std::flush;
                    }
                    lastPrint = Clock::now();
                }
            }
            if (!options.json) std::cout << "Sensor reports: " << reports << "; reports with rotation: " << rotationReports << '\n';
            if (!options.json && !stopping && !rotationReports)
                std::cout << "No rotation observed. Try again while rotating the controller; check that gyro strength is above zero.\n";
            return restore.restore() ? 0 : 1;
        }

        linux_backend::EvdevGrab grab;
        const std::string alreadyGrabbed = apex6 ? mappedInput.path()
            : (apex5NativeRumble ? apex5NativeRumble->path() : std::string{});
        if (options.grab) controllerRequire(grab.acquire(device->info(), error, alreadyGrabbed), error);
        else std::cerr << "Exclusive physical input disabled; duplicate game input is possible.\n";
        // No feedback callback may wait behind a whole RGB transaction. Wireless
        // pacing is retained; wired writes also run off the input/event thread.
        feedbackBridge.updateTriggerPositions(input->l2, input->r2);
        controllerRequire(feedbackBridge.start(error), error);
        context.idle.stop();
        context.checkIdle();
        auto& virtualPad = context.virtualPad;
        if (virtualPad.nativeHandle() < 0) {
            std::string fallbackReason;
            const bool waveform = device->identity()->supportsRealtimeHaptics();
            require(virtualPad.create(addressFor(device->info()), options.backend,
                                      waveform, options.pcmRate == 2000, error, fallbackReason), error);
            if (!fallbackReason.empty())
                std::cerr << "VIIPER unavailable: " << fallbackReason << ". Falling back to UHID (no audio haptics).\n";
            std::cout << "Virtual controller backend: " << virtualPad.name()
                      << (virtualPad.name() == "usbip" ? " (native USB audio haptics)" : " (HID only)") << '\n' << std::flush;
        }
        telemetry.status.virtualBackend = virtualPad.name();
        const auto startupDeadline = Clock::now() + 5s;
        const auto feedback = [&](const asb::dualsense::DualSenseFeedback& data) {
            context.feedback.remember(data);
            feedbackBridge.handle(data);
            if (lightbar) lightbar->handle(data);
        };
        while (!context.ended() && !virtualPad.started() && Clock::now() < startupDeadline) {
            require(virtualPad.dispatch(feedback, error), error);
            std::this_thread::sleep_for(1ms);
        }
        if (context.ended()) return restore.restore() ? 0 : 1;
        require(virtualPad.started(), "The kernel did not start the virtual DualSense. Check UHID/hid-playstation support.");
        require(virtualPad.update(pipeline.render(*input, Clock::now()), error), error);
        feedback(context.feedback.snapshot());
        if (!options.verbose) std::cout << device->identity()->describe() << " via " << device->identity()->connectionName() << '\n';
        std::cout << "Bridge running. Launch your game with Steam Input disabled. Ctrl+C stops.\n" << std::flush;
        if (options.verbose) {
            std::cout << "Gyro sensitivity: " << options.gyroStrength << "%; RGB synchronization: "
                      << (lightbar ? "enabled" : "disabled") << "; rumble strength: " << options.rumbleStrength << "%\n" << std::flush;
            std::cout << "Touchpad profile: " << asb::dualsense::touchpadGestureProfileName(options.touchpadProfile)
                      << "; onboard profile: " << (manageProfile ? std::to_string(activeSlot + 1) : "unmodified") << '\n' << std::flush;
            std::cout << "Feedback: " << telemetry.status.feedbackBackend << "; motion: " << (telemetry.status.motionSupported ? "enabled" : "unavailable") << "; RGB: " << (telemetry.status.rgbSupported ? "available" : "unavailable on this model") << "\n" << std::flush;
            if (apex5NativeRumble)
                std::cout << "Rumble backend: native kernel FF_RUMBLE (" << apex5NativeRumble->path() << ")\n" << std::flush;
        }
        if (traceFile.is_open()) std::cout << "HID trace: " << options.traceFile << '\n' << std::flush;
        auto lastStatus = Clock::now();
        auto pumpStorage = apex6
            ? std::make_unique<linux_backend::InputPump>(mappedInput, pipeline, virtualPad, *input, &inputStream)
            : std::make_unique<linux_backend::InputPump>(inputStream, pipeline, virtualPad, *input);
        auto& pump = *pumpStorage;
        const auto deadline = context.deadline;
        const auto sampleStatus = [&] {
            auto& s = telemetry.status;
            const auto triggersStats = feedbackBridge.triggerStats();
            const auto rgb = lightbar ? lightbar->stats() : asb::dualsense::LightbarBridgeStats{};
            const auto vibration = feedbackBridge.rumbleStats();
            const auto writes = device->asyncWriteStats();
            const auto touch = pipeline.gestureStats();
            const auto inputStats = pump.stats();
            s.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - traceStart).count();
            s.touchpadProfile = asb::dualsense::touchpadGestureProfileName(options.touchpadProfile);
            s.batteryAvailable = pipeline.identity().hasBatteryLevel();
            s.battery = pipeline.identity().batteryPercent(); s.chargeState = pipeline.identity().chargeState();
            s.inputs = inputStats.reports; s.outputs = virtualPad.outputs(); s.translations = triggersStats.translated;
            s.unsupported = triggersStats.unsupported; s.motion = inputStats.motion;
            s.inputForwarded = inputStats.forwarded; s.inputHeartbeats = inputStats.heartbeats;
            s.diagnosticDrops = diagnostics.dropped();
            s.hapticFrames = feedbackBridge.hapticFrames();
            s.audioFrames = virtualPad.audioFrames();
            s.feedbackDrops = virtualPad.droppedFeedback();
            s.rgbUpdates = rgb.updates; s.rgbWrites = rgb.writes; s.rgbErrors = rgb.writeFailures;
            s.rumbleUpdates = vibration.updates; s.rumbleWrites = vibration.writes;
            s.usbWrites = writes.writes + s.hapticFrames; s.coalesced = writes.coalesced; s.retries = device->asyncWriteRetries();
            s.touchTaps = touch.replayedTaps; s.touchSwipes = touch.swipes; s.batteryRefreshFailures = restore.batteryFailures();
        };
        const auto observeInput = [&](const asb::dualsense::DualSenseInputState& state) {
            feedbackBridge.updateTriggerPositions(state.l2, state.r2);
        };
        telemetry.status.phase = "running";
        telemetry.status.error.clear();
        ++telemetry.status.connections;
        sampleStatus();
        diagnostics.submitRequired([snapshot = telemetry] { snapshot.write(); });
        bool rgbFailureReported = false;
        while (!stopping && Clock::now() < deadline) {
            if (!pump.step(feedback, observeInput, error)) {
                if (pump.physicalFailure()) throw linux_backend::ControllerUnavailable(error);
                require(false, error);
            }
            // Avoid taking error-string mutexes on every healthy input sample.
            feedbackBridge.poll();
            if (feedbackBridge.failed()) controllerRequire(false, feedbackBridge.error());
            controllerRequire(!device->takeAsyncWriteError(error), error);
            if (lightbar && lightbar->failed()) {
                if (!apex6) controllerRequire(false, lightbar->error());
                else if (!rgbFailureReported) {
                    // Pro RGB is a stored write. A protocol failure must not
                    // repeatedly restart/retry the bridge just for lighting.
                    rgbFailureReported = true;
                    std::cerr << "RGB synchronization stopped: " << lightbar->error() << '\n';
                }
            }
            if (diagnostics.failed()) require(false, diagnostics.error());
            const auto now = Clock::now();
            if ((options.verbose || !options.telemetryJson.empty() || traceFile.is_open()) && now - lastStatus >= 5s) {
                const auto stats = feedbackBridge.triggerStats();
                const auto rgb = lightbar ? lightbar->stats() : asb::dualsense::LightbarBridgeStats{};
                const auto vibration = feedbackBridge.rumbleStats();
                const auto motorWrites = device->rumbleWriteStats().writes;
                sampleStatus();
                // Capture values, never references to the mapper/device. Only the
                // worker formats output and performs filesystem/terminal writes.
                diagnostics.submit([snapshot = telemetry, stats, rgb, vibration, motorWrites, &traceFile, verbose = options.verbose] {
                    const auto& s = snapshot.status;
                    snapshot.write();
                    linux_backend::printPeriodicStatus(std::cout, s, verbose);
                    if (verbose && vibration.audioFrames != 0) {
                        std::cout << "Audio envelope: active/processed=" << vibration.audioActiveFrames
                                  << '/' << vibration.audioFrames
                                  << "; max energy L/R=" << vibration.maximumLeftEnergy << '/' << vibration.maximumRightEnergy
                                  << "; max peak L/R=" << vibration.maximumLeftPeak << '/' << vibration.maximumRightPeak
                                  << "; low/medium/high frames=" << vibration.audioLowFrames << '/' << vibration.audioMediumFrames << '/' << vibration.audioHighFrames
                                  << "; last audio motors=" << unsigned(vibration.lastAudioLowFrequency) << '/' << unsigned(vibration.lastAudioHighFrequency)
                                  << "; last requested motors=" << unsigned(vibration.lastLowFrequency) << '/' << unsigned(vibration.lastHighFrequency)
                                  << "; physical motor writes=" << motorWrites << '\n' << std::flush;
                    }
                    if (traceFile.is_open()) {
                        traceFile << "STATUS inputs=" << s.inputs << " outputs=" << s.outputs
                                  << " translations=" << stats.translated << " active=" << stats.active
                                  << " unsupported=" << stats.unsupported << " motion=" << s.motion
                                  << " rgb_updates=" << rgb.updates << " rgb_writes=" << rgb.writes
                                  << " rgb_errors=" << rgb.writeFailures << " rumble_updates=" << vibration.updates
                                  << " rumble_writes=" << vibration.writes << " battery=" << s.battery
                                  << " touch_swipes=" << s.touchSwipes
                                  << " battery_refresh_errors=" << s.batteryRefreshFailures
                                  << " input_forwarded=" << s.inputForwarded << " input_heartbeats=" << s.inputHeartbeats
                                  << " diagnostic_drops=" << s.diagnosticDrops
                                  << " backend=" << s.feedbackBackend << " haptic_frames=" << s.hapticFrames
                                  << " battery_available=" << s.batteryAvailable << '\n';
                        traceFile.flush();
                        require(bool(traceFile), "Cannot write HID trace");
                    }
                });
                lastStatus = now;
            }
        }
        context.idle.start(); // Neutral reports and feature replies continue during cleanup.
        const bool restored = restore.restore();
        context.idle.stop();
        context.checkIdle();
        sampleStatus();
        diagnostics.finish();
        if (diagnostics.failed()) require(false, diagnostics.error());
        if (traceFile.is_open()) traceFile << "STOP cleanup=" << (restored ? "ok" : "error")
            << " input_forwarded=" << telemetry.status.inputForwarded
            << " diagnostic_drops=" << diagnostics.dropped() << '\n';
        if (restored) std::cout << "Stopped. Original controller settings restored.\n";
        if (options.verbose && diagnostics.dropped()) std::cout << diagnostics.dropped()
            << " diagnostic records skipped to keep input responsive.\n";
        return restored ? 0 : 1;
    } catch (const linux_backend::ControllerUnavailable&) {
        if (options.command == "bridge" && !options.once) {
            context.idle.start();
            restore.disconnected();
        }
        throw;
    } catch (...) {
        context.idle.start(); // Release held input even during fatal-error cleanup.
        throw;
    }
}

int runSession(const Options& options, linux_backend::StatusFile& telemetry) {
    BridgeContext context(options, telemetry);
    if (options.command != "bridge" || options.once) return runAttempt(context);
    std::string lastMessage;
    const auto waiting = [&](std::string reason) {
        const bool reconnecting = context.virtualPad.nativeHandle() >= 0;
        const std::string phase = reconnecting ? "reconnecting" : "waiting";
        const auto message = reason.empty() ? "Waiting for an Apex controller. Connect or wake it; Ctrl+C stops."
            : "Controller unavailable: " + reason + " Waiting for reconnection.";
        if (message != lastMessage) {
            // A repeated retry stays quiet, even if the controller is asleep for hours.
            std::cout << message << '\n' << std::flush;
            lastMessage = message;
        }
        telemetry.status.phase = phase;
        telemetry.status.error = std::move(reason);
        telemetry.status.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - context.started).count();
        const auto snapshot = telemetry;
        context.diagnostics.submitRequired([snapshot] { snapshot.write(); });
    };
    waiting({});
    while (!context.ended()) {
        context.checkIdle();
        std::string error;
        const auto candidates = asb::flydigi::Apex5Device::findCandidates(error);
        require(error.empty(), error);
        const auto chosen = context.selector.select(candidates);
        if (chosen) {
            try { return runAttempt(context, &*chosen); }
            catch (const linux_backend::ControllerUnavailable& e) {
                if (context.ended()) break;
                context.idle.start();
                waiting(e.what());
            }
        }
        context.wait();
    }
    context.idle.stop();
    context.checkIdle();
    context.diagnostics.finish();
    if (context.diagnostics.failed()) throw std::runtime_error(context.diagnostics.error());
    telemetry.status.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - context.started).count();
    telemetry.status.cleanupOk = !context.settings.pending;
    if (context.settings.pending)
        std::cerr << "Stopped while the controller was unavailable; settings could not be restored. Reconnect or power-cycle it.\n";
    else std::cout << "Stopped.\n";
    return 0;
}

int run(const Options& options) {
    linux_backend::StatusFile telemetry(options.telemetryJson);
    telemetry.write(); // Validate the destination before touching controller settings.
    try {
        const int result = runSession(options, telemetry);
        telemetry.status.phase = result == 0 ? "stopped" : "error";
        if (result == 0 && options.command != "bridge" && telemetry.status.originalProfile == 0) telemetry.status.cleanupOk = true;
        telemetry.write();
        return result;
    } catch (const std::exception& error) {
        telemetry.status.phase = "error";
        telemetry.status.error = std::string(error.what()) + (telemetry.status.error.empty() ? "" : "\n" + telemetry.status.error);
        try { telemetry.write(); }
        catch (const std::exception& statusError) { std::cerr << "Telemetry: " << statusError.what() << '\n'; }
        throw;
    }
}
} // namespace

int main(int argc, char** argv) {
    struct sigaction action{};
    action.sa_handler = stop;
    sigemptyset(&action.sa_mask);
    // A closed output pipe must restore settings as well (e.g. --json | head).
    for (int signal : {SIGINT, SIGTERM, SIGHUP, SIGPIPE}) sigaction(signal, &action, nullptr);
    try { return run(linux_backend::parseOptions(argc, argv)); }
    catch (const std::exception& error) { std::cerr << "Error: " << error.what() << '\n'; return 1; }
}
