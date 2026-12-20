#include "platform/linux/BackendPad.h"
#include "platform/linux/Options.h"
#include "platform/linux/EvdevRumble.h"
#include <atomic>

#include <array>
#include <chrono>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <thread>
#include <unistd.h>

using namespace asb::platform::linux_backend;
using namespace asb::dualsense;
namespace fs = std::filesystem;
void check(bool ok, const char* text) {
    if (!ok) { std::cerr << text << '\n'; std::exit(1); }
}

template<class Fn> Fn proc(void* lib, const char* symbol) {
    auto fn = reinterpret_cast<Fn>(dlsym(lib, symbol));
    check(fn != nullptr, symbol);
    return fn;
}

int main(int argc, char** argv) {
    check(argc == 2, "pass mock library path");
    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    check(lib != nullptr, "load mock C ABI");
    auto emit = proc<void(*)(const std::uint8_t*,std::uint32_t)>(lib, "MockEmit");
    auto late = proc<void(*)(const std::uint8_t*,std::uint32_t)>(lib, "MockEmitLate");
    auto input = proc<const std::uint8_t*(*)()>(lib, "MockInput");
    auto failAttach = proc<void(*)(bool)>(lib, "MockFailAttach");
    auto resources = proc<int(*)()>(lib, "MockOpenResources");

    char path[] = "/tmp/asb-viiper-test-XXXXXX";
    check(mkdtemp(path) != nullptr, "create simulated sysfs");
    const fs::path root(path);
    const auto usb = root / "devices/vhci_hcd.0/usb1/1-1";
    const auto hid = usb / "1-1:1.3/0003:054C:0CE6.0001";
    const auto audio = usb / "1-1:1.0/sound/card9";
    fs::create_directories(hid); fs::create_directories(audio);
    fs::create_directories(root / "bus/hid/devices"); fs::create_directories(root / "class/sound");
    std::ofstream(usb / "idVendor") << "054c\n";
    std::ofstream(usb / "idProduct") << "0ce6\n";
    std::ofstream(hid / "uevent") << "DRIVER=playstation\nHID_UNIQ=02:05:04:03:02:01\n";
    fs::create_directory_symlink(hid, root / "bus/hid/devices" / hid.filename());
    fs::create_directory_symlink(audio, root / "class/sound/card9");

    std::string error, warning;
    const std::array<std::uint8_t,6> address{1,2,3,4,5,2};
    std::array<std::uint8_t,33> hidFrame{};
    hidFrame[0] = 1; hidFrame[1] = 30; hidFrame[3] = 0x08; hidFrame[4] = 0x04;
    hidFrame[6] = 90; hidFrame[3+16] = 0x21; hidFrame[3+27] = 100;
    std::array<std::uint8_t,19> envelope{};
    envelope[0] = 2; envelope[1] = 16; envelope[3] = 7;
    envelope[7] = 0x34; envelope[8] = 0x12;
    std::array<std::uint8_t,39> wave{};
    wave[0] = 3; wave[1] = 36; wave[3] = 9; wave[7] = 0xFE; wave[8] = 0xFF;
    std::array<std::uint8_t,99> wide{};
    wide[0] = 4; wide[1] = 96; wide[3] = 10; wide[7] = 0x80; wide[8] = 0x01;
    wide[3+68] = 123; wide[3+92] = 0x80; wide[3+93] = 1;

    {
        ViiperDevice pad(argv[1], root);
        check(pad.create(address,true,true,error), error.c_str());
        check(pad.started() && resources()==3, "USB/IP selected once initialized");
        DualSenseInputState state; state.lx=42; state.buttons=button::kCross; state.gyroX=-100; state.chargeState=2;
        check(pad.update(state,error), error.c_str());
        check(input()[0]==42 && input()[7]==button::kCross && input()[19]==156 && input()[20]==255
              && input()[32]==0xC2, "input and 2k waveform flag encoded");
        std::thread callbackThread([&] {
            emit(hidFrame.data(),hidFrame.size());
            emit(envelope.data(),envelope.size());
            emit(wave.data(),wave.size());
            emit(wide.data(),wide.size());
        });
        callbackThread.join();
        pollfd fd{pad.nativeHandle(),POLLIN,0};
        check(poll(&fd,1,0)==1, "feedback wakes poll");
        unsigned count=0;
        const auto handler=[&](const DualSenseFeedback& f) {
            ++count;
            switch(count) {
            case 1: check(f.kind==FeedbackKind::HidOutput && f.leftTriggerEffect[0]==0x21 &&
                          f.rumbleLeft==90 && f.lightbarRed==100, "HID feedback intact"); break;
            case 2: check(f.kind==FeedbackKind::AudioHaptics && f.audioSequence==7 && f.leftEnergy==0x1234,
                          "audio envelope intact"); break;
            case 3: check(f.kind==FeedbackKind::AudioHapticWaveform && f.leftHapticSamples[0]==-2,
                          "1k waveform intact"); break;
            case 4: check(f.kind==FeedbackKind::AudioHapticWaveform2k && f.leftHapticSamples2k[0]==384 &&
                          f.hasRawAudioMeasurements && f.rawAudioPeaks[0]==123 && f.rawAudioFrames==384,
                          "2k waveform and diagnostics intact"); break;
            default: check(false,"unexpected frame");
            }
        };
        check(pad.dispatch(handler,error,1) && count==1, "bounded dispatch");
        check(poll(&fd,1,0)==1, "remaining queue stays readable");
        check(pad.dispatch(handler,error) && count==4, "all frame types delivered");
        check(poll(&fd,1,0)==0 && pad.outputs()==1 && pad.audioFrames()==3, "queue drain and counters");
        // Overflow keeps HID reports in preference to stale PCM.
        emit(hidFrame.data(),hidFrame.size());
        for(int i=0;i<80;++i) emit(wave.data(),wave.size());
        unsigned retainedHid=0, retained=0;
        check(pad.dispatch([&](const auto& f) { ++retained; retainedHid += f.kind==FeedbackKind::HidOutput; },error),
              "dispatch bounded queue");
        check(retained==64 && retainedHid==1 && pad.droppedFeedback()==17, "overflow bounded; HID preserved");
        const std::array<std::uint8_t,3> malformed{3,100,0};
        emit(malformed.data(),malformed.size());
        check(pad.droppedFeedback()==18, "malformed frame rejected");
        pad.close();
        late(wave.data(),wave.size()); // Simulate a delayed Go callback.
        check(resources()==0 && pad.nativeHandle()==-1, "all resources closed; late callback ignored");
        check(pad.create(address,false,false,error),error.c_str());
        check(input()[32]==0, "non-Pro envelope mode");
        pad.close();
    }
    failAttach(true);
    {
        int pipefd[2];
        check(pipe(pipefd)==0,"test UHID write endpoint");
        BackendPad pad(argv[1],root,pipefd[1]);
        check(pad.create(address,Backend::Auto,false,false,error,warning),error.c_str());
        check(pad.name()=="uhid" && !warning.empty() && resources()==0,"automatic fallback after USB/IP attach failure");
        ::close(pipefd[0]);
    }
    {
        int pipefd[2];
        check(pipe(pipefd)==0,"test strict USB/IP mode");
        BackendPad pad(argv[1],root,pipefd[1]);
        check(!pad.create(address,Backend::UsbIp,false,false,error,warning) &&
              pad.name()=="none" && resources()==0,"explicit USB/IP must fail rather than fall back");
        ::close(pipefd[0]);
    }
    {
        int pipefd[2];
        check(pipe(pipefd)==0,"test forced UHID");
        BackendPad pad(argv[1],root,pipefd[1]);
        check(pad.create(address,Backend::Uhid,false,false,error,warning) && pad.name()=="uhid" &&
              warning.empty() && resources()==0,"forced UHID bypasses VIIPER");
        ::close(pipefd[0]);
    }
    failAttach(false);
    // Standard Apex 6 motors approximate native audio envelopes. Verify the
    // audio timeout clears only audio, preserving ordinary game rumble.
    {
        std::atomic<std::uint16_t> left{0}, right{0};
        EvdevRumble rumble([&](auto l, auto r, auto&) { left=l; right=r; return true; },100);
        const auto waitFor = [&](const auto& predicate) {
            for (unsigned i=0; i<100 && !predicate(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return predicate();
        };
        // Exercise exactly the single-channel native diagnostic path.
        rumble.set(100, 0);
        check(waitFor([&] { return left==100*257 && right==0; }), "native strong-only diagnostic");
        rumble.set(0, 100);
        check(waitFor([&] { return left==0 && right==100*257; }), "native weak-only diagnostic");
        rumble.set(0, 0);
        check(waitFor([&] { return left==0 && right==0; }), "native diagnostic stop");
        DualSenseFeedback standard{};
        standard.enableBits1=1; standard.rumbleRight=25;
        rumble.handle(standard);
        check(waitFor([&] { return right==25*257; }), "standard rumble reaches evdev");
        DualSenseFeedback audio{};
        audio.kind=FeedbackKind::AudioHaptics;
        audio.leftEnergy=audio.leftPeak=audio.leftTransient=65535;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        rumble.handle(audio);
        check(waitFor([&] { return left>0 && right==25*257; }), "PCM envelope mixes with ordinary rumble");
        std::this_thread::sleep_for(std::chrono::milliseconds(110));
        rumble.poll();
        check(waitFor([&] { return left==0 && right==25*257; }), "stale audio expires without clearing game rumble");
        check(rumble.stop(error), error.c_str());
    }
    // An attached HID device without audio is not a successful VIIPER start;
    // if a kernel import refuses to disappear we must not duplicate it.
    fs::remove(root / "class/sound/card9");
    {
        ViiperDevice pad(argv[1],root);
        check(!pad.create(address,false,false,error) && !pad.canFallback() &&
              resources()==0, "failed audio enumeration and stale USB device block duplicate fallback");
    }
    fs::remove_all(root);
    dlclose(lib);
    std::cout << "VIIPER ABI, USB audio readiness, feedback queue, PCM, cleanup and backend fallback passed\n";
}
