// Fake C-shared ABI: exercises Linux wrapper without USB or root privileges.
#include <array>
#include <cstdint>
#include <cstring>

using Handle = std::uintptr_t;
using RawCallback = void(*)(std::uintptr_t, const std::uint8_t*, std::uint32_t);
using LogCallback = void(*)(int, const char*);
static RawCallback callback, savedCallback;
static std::uintptr_t context, savedContext;
static bool failAttach;
static std::uint32_t patchVersion = 15;
static int openServers, openBuses, openDevices;
static std::array<std::uint8_t, 33> input;

extern "C" {
std::uint32_t GetVIIPERASBPatchVersion() { return patchVersion; }
std::uint8_t NewUSBServerASBLoopback(void*, Handle* out, LogCallback) { ++openServers; *out = 1; return true; }
std::uint8_t CloseUSBServer(Handle) { --openServers; return true; }
std::uint8_t CreateUSBBus(Handle, std::uint32_t* out) { ++openBuses; *out = 1; return true; }
std::uint8_t RemoveUSBBus(Handle, std::uint32_t) { --openBuses; return true; }
std::uint8_t CreateDualSenseDevice(Handle, Handle* out, std::uint32_t, std::uint8_t attach, std::uint16_t, std::uint16_t, void*) {
    if (!attach || failAttach) return false;
    ++openDevices; *out = 2; return true;
}
std::uint8_t RemoveDualSenseDevice(Handle) { --openDevices; return true; }
std::uint8_t SetDualSenseASBInputState(Handle, std::uint8_t* bytes, std::uint32_t size) {
    if (size != input.size()) return false;
    std::memcpy(input.data(), bytes, size);
    return true;
}
std::uint8_t SetDualSenseASBRawOutputCallback(Handle, RawCallback cb, std::uintptr_t ctx) {
    callback = cb; context = ctx;
    if (cb) { savedCallback = cb; savedContext = ctx; }
    return true;
}
void MockEmit(const std::uint8_t* bytes, std::uint32_t size) { if (callback) callback(context, bytes, size); }
void MockEmitLate(const std::uint8_t* bytes, std::uint32_t size) { if (savedCallback) savedCallback(savedContext, bytes, size); }
const std::uint8_t* MockInput() { return input.data(); }
void MockPatchVersion(std::uint32_t version) { patchVersion = version; }
void MockFailAttach(bool fail) { failAttach = fail; }
int MockOpenResources() { return openServers + openBuses + openDevices; }
}
