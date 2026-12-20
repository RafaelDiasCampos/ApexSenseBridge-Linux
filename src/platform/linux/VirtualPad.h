#pragma once

#include "dualsense/DualSenseFeedback.h"
#include "dualsense/DualSenseInput.h"

#include <functional>
#include <string>
#include <string_view>

namespace asb::platform::linux_backend {

enum class Backend { Auto, UsbIp, Uhid };

// The input pump and reconnect worker have sole event-loop ownership in turn.
// Foreign backend callbacks must enqueue feedback rather than call the pump.
class VirtualPad {
public:
    using Handler = std::function<void(const dualsense::DualSenseFeedback&)>;
    using TraceHandler = std::function<void(std::string_view)>;
    virtual ~VirtualPad() = default;
    virtual bool dispatch(const Handler& handler, std::string& error, unsigned budget = 64) = 0;
    virtual bool update(const dualsense::DualSenseInputState& state, std::string& error) = 0;
    virtual void close() noexcept = 0;
    virtual bool started() const noexcept = 0;
    virtual int nativeHandle() const noexcept = 0;
    virtual std::uint64_t outputs() const noexcept = 0;
    virtual std::uint64_t audioFrames() const noexcept { return 0; }
    virtual std::uint64_t droppedFeedback() const noexcept { return 0; }
    virtual std::string_view name() const noexcept = 0;
    virtual void setTraceHandler(TraceHandler handler) = 0;
};

} // namespace asb::platform::linux_backend
