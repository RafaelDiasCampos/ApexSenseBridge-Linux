#include "platform/linux/FeedbackBridge.h"
#include "dualsense/EffectStrength.h"
#include <stdexcept>

namespace asb::platform::linux_backend {
using namespace std::chrono_literals;

FeedbackBridge::FeedbackBridge(flydigi::Apex5Device& device, const Options& options) : device_(device), options_(options) {
    if (!device.identity()) throw std::runtime_error("Controller feedback requires verified identity");
    if (device.identity()->supportsAdaptiveTriggers()) {
        triggers_ = std::make_unique<dualsense::AdaptiveTriggerBridge>(device, options.strength, options.zoneEmulation);
        triggers_->setZoneUnits(dualsense::productionZoneUnits());
        rumble_ = std::make_unique<dualsense::RumbleBridge>(device, haptics::HapticConfig{}, options.rumbleStrength);
    } else if (device.identity()->supportsRealtimeHaptics()) {
        apex6_ = std::make_unique<dualsense::Apex6HapticBridge>(device, haptics::HapticConfig{}, options.command != "test-triggers", options.strength, options.rumbleStrength, 100, 0, 100, options.pcmRate);
    }
}
FeedbackBridge::~FeedbackBridge() { std::string ignored; (void)stop(ignored); }
bool FeedbackBridge::start(std::string& error) {
    stopped_ = false;
    if (apex6_) return apex6_->start(error);
    return !triggers_ || device_.startAsyncWrites(error, device_.asyncWritePolicy().value_or(flydigi::AsyncWritePolicy{1ms, 0ms}));
}
bool FeedbackBridge::stop(std::string& error) {
    if (stopped_) return true;
    stopped_ = true;
    if (apex6_) return apex6_->stop(error);
    if (triggers_) triggers_->quiesce();
    device_.stopAsyncWrites();
    std::string triggerError, rumbleError;
    const bool triggerOk = !triggers_ || device_.clearAll(triggerError);
    const bool rumbleOk = evdev_ ? evdev_->stop(rumbleError)
                                 : (!rumble_ || device_.stopRumble(rumbleError));
    error = triggerError + (triggerError.empty() || rumbleError.empty() ? "" : "; ") + rumbleError;
    return triggerOk && rumbleOk;
}
void FeedbackBridge::enableEvdevRumble(int fd) {
    evdev_ = std::make_unique<EvdevRumble>(fd, options_.rumbleStrength);
    rumble_.reset();
}
void FeedbackBridge::enableEvdevRumble(EvdevRumble::Writer writer) {
    evdev_ = std::make_unique<EvdevRumble>(std::move(writer), options_.rumbleStrength);
    rumble_.reset();
}
bool FeedbackBridge::failed() const { return (triggers_ && triggers_->failed()) || (rumble_ && rumble_->failed()) || (apex6_ && apex6_->failed()) || (evdev_ && evdev_->failed()); }
std::string FeedbackBridge::error() const {
    if (triggers_ && triggers_->failed()) return triggers_->error();
    if (rumble_ && rumble_->failed()) return rumble_->error();
    if (apex6_ && apex6_->failed()) return apex6_->error();
    return evdev_ && evdev_->failed() ? evdev_->error() : "";
}
void FeedbackBridge::handle(const dualsense::DualSenseFeedback& feedback) {
    if (triggers_) triggers_->handle(feedback);
    if (rumble_) rumble_->handle(feedback);
    if (apex6_) apex6_->handle(feedback);
    if (evdev_) evdev_->handle(feedback);
}
void FeedbackBridge::poll() { if (rumble_) rumble_->poll(); if (evdev_) evdev_->poll(); }
void FeedbackBridge::updateTriggerPositions(std::uint8_t left, std::uint8_t right) {
    if (triggers_) triggers_->updateTriggerPositions(left, right);
    if (apex6_) apex6_->updateTriggerPositions(left, right);
}
void FeedbackBridge::setLogHandler(std::function<void(std::string_view)> handler) { if (triggers_) triggers_->setLogHandler(std::move(handler)); }
bool FeedbackBridge::diagnosticTrigger(const ForceTriggerCommand& command, std::string& error) {
    if (apex6_) { apex6_->setDiagnosticTrigger(command); apex6_->updateTriggerPositions(255, 255); return true; }
    if (triggers_) return device_.setTriggerRaw(dualsense::scaleTriggerStrength(command, options_.strength), error);
    error = "This model has no supported adaptive/trigger-haptic hardware"; return false;
}
bool FeedbackBridge::diagnosticApex6Trigger(TriggerSide side, std::string& error) {
    if (!apex6_) { error = "This test requires a verified Apex 6 Pro"; return false; }
    if (const auto preset = dualsense::apex6WeaponPresetFromName(options_.mode)) {
        apex6_->setDiagnosticEffect(side, dualsense::makeApex6WeaponPreset(*preset, options_.level));
        return true;
    }
    using dualsense::Apex6TestEffect;
    auto effect = Apex6TestEffect::Off;
    if (options_.mode == "resistance") effect = Apex6TestEffect::Resistance;
    else if (options_.mode == "weapon") effect = Apex6TestEffect::Weapon;
    else if (options_.mode == "vibration") effect = Apex6TestEffect::Vibration;
    else if (options_.mode == "bow") effect = Apex6TestEffect::Bow;
    dualsense::DualSenseFeedback feedback{};
    auto bytes = dualsense::makeApex6TestTriggerEffect(effect, options_.level);
    if (side == TriggerSide::Left) { feedback.enableBits1 = 0x08; feedback.leftTriggerEffect = bytes; }
    else { feedback.enableBits1 = 0x04; feedback.rightTriggerEffect = bytes; }
    apex6_->handle(feedback);
    return true;
}
bool FeedbackBridge::diagnosticGrips(std::uint8_t left, std::uint8_t right, std::string& error) {
    if (apex6_) { apex6_->setDiagnosticGrips(left, right); return true; }
    if (evdev_) { evdev_->set(left, right); return true; }
    if (rumble_) return device_.setRumble(dualsense::scaleRumbleStrength(left, options_.rumbleStrength),
                                         dualsense::scaleRumbleStrength(right, options_.rumbleStrength), error);
    error = "The kernel gamepad driver does not expose FF_RUMBLE for this model"; return false;
}
dualsense::AdaptiveTriggerBridgeStats FeedbackBridge::triggerStats() const {
    if (triggers_) return triggers_->stats();
    dualsense::AdaptiveTriggerBridgeStats stats;
    if (apex6_) { const auto a = apex6_->stats(); stats.translated = a.triggerLeftUpdates + a.triggerRightUpdates; stats.active = a.triggerActiveUpdates; stats.unsupported = a.triggerUnsupported + a.triggerMalformed; }
    return stats;
}
dualsense::RumbleBridgeStats FeedbackBridge::rumbleStats() const {
    if (rumble_) return rumble_->stats();
    dualsense::RumbleBridgeStats stats;
    if (apex6_) { const auto a = apex6_->stats(); stats.updates = a.rumbleUpdates; stats.writes = a.framesWritten; }
    if (evdev_) { stats.updates = evdev_->updates(); stats.writes = evdev_->writes(); }
    return stats;
}
std::uint64_t FeedbackBridge::hapticFrames() const { return apex6_ ? apex6_->stats().framesWritten : 0; }

} // namespace asb::platform::linux_backend
