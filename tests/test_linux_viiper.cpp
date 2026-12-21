#include "platform/linux/BackendPad.h"
#include "platform/linux/Options.h"
#include "platform/linux/EvdevRumble.h"
#include <atomic>

#include <algorithm>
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
    auto patchVersion = proc<void(*)(std::uint32_t)>(lib, "MockPatchVersion");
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

    // Never contact a real desktop server during the simulated USB tests.
    // Simulate PipeWire/PulseAudio properties, four-channel volume and mute.
    const auto sinkFixture = root / "sinks.txt";
    const auto mixerLog = root / "mixer.log";
    const auto queryLog = root / "queries.log";
    const auto fakePactl = root / "pactl";
    std::ofstream(fakePactl) << R"SH(#!/bin/sh
case "$1" in
  list) cat "$ASB_TEST_SINKS"; printf "list\n" >> "$ASB_TEST_QUERY_LOG";;
  set-sink-volume|set-sink-mute) printf '%s %s %s\n' "$1" "$2" "$3" >> "$ASB_TEST_MIXER_LOG";;
  *) exit 1;;
esac
)SH";
    fs::permissions(fakePactl, fs::perms::owner_all);
    const std::string testPath = root.string() + ":" + (std::getenv("PATH") ? std::getenv("PATH") : "/usr/bin:/bin");
    setenv("PATH", testPath.c_str(), 1);
    setenv("ASB_TEST_SINKS", sinkFixture.c_str(), 1);
    setenv("ASB_TEST_MIXER_LOG", mixerLog.c_str(), 1);
    setenv("ASB_TEST_QUERY_LOG", queryLog.c_str(), 1);
    const auto writeSinks = [&](unsigned rearVolume, bool mute, bool present = true) {
        const auto tmp = root / "sinks.tmp";
        std::ofstream file(tmp);
        file << "Sink #1\n  Name: speakers\n  Mute: yes\n  Volume: front-left: 100 / 1% / -30 dB\n"
             << "  Properties:\n    alsa.card = \"2\"\n"
             << "Sink #2\n  Name: other-controller\n  Mute: yes\n  Volume: front-left: 100 / 1% / -30 dB\n"
             << "  Properties:\n    api.alsa.card = \"9\"\n    sysfs.path = \"/devices/another-controller/sound/card9\"\n";
        if (present) {
            file << "Sink #3\n  Name: virtual-dualsense\n  Mute: " << (mute ? "yes" : "no")
                 << "\n  Volume: front-left: 65536 / 100% / 0.00 dB, front-right: 65536 / 100% / 0.00 dB, "
                 << "rear-left: " << rearVolume << " / 100% / 0.00 dB, rear-right: 65536 / 100% / 0.00 dB\n"
                 << "  Properties:\n    api.alsa.card = \"9\"\n    alsa.card = \"9\"\n"
                 << "    sysfs.path = \"/devices/vhci_hcd.0/usb1/1-1/1-1:1.0/sound/card9\"\n";
        }
        file.close();
        fs::rename(tmp, sinkFixture);
    };
    const auto readLog = [&] {
        std::ifstream file(mixerLog);
        return std::string(std::istreambuf_iterator<char>(file), {});
    };
    const auto waitLog = [&](const std::string& wanted) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            if (readLog() == wanted) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return readLog() == wanted;
    };
    // ALSA can appear before PipeWire creates the actual sink. Start with
    // only unrelated sinks and let the worker discover the target later.
    writeSinks(65535, true, false);
    std::string error, warning;
    const std::array<std::uint8_t,6> address{1,2,3,4,5,2};
    std::array<std::uint8_t,33> hidFrame{};
    hidFrame[0] = 1; hidFrame[1] = 30; hidFrame[3] = 0x08; hidFrame[4] = 0x04;
    hidFrame[6] = 90; hidFrame[3+16] = 0x21; hidFrame[3+27] = 100;
    std::array<std::uint8_t,19> envelope{};
    envelope[0] = 2; envelope[1] = 16; envelope[3] = 7;
    envelope[7] = 0x34; envelope[8] = 0x12;
    std::array<std::uint8_t,31> bands{};
    std::copy(envelope.begin(), envelope.end(), bands.begin());
    bands[1] = 28;
    for (unsigned i = 0; i < 6; ++i) {
        bands[19+2*i] = static_cast<std::uint8_t>(i+1);
        bands[20+2*i] = 0x10;
    }
    std::array<std::uint8_t,39> wave{};
    wave[0] = 3; wave[1] = 36; wave[3] = 9; wave[7] = 0xFE; wave[8] = 0xFF;
    std::array<std::uint8_t,99> wide{};
    wide[0] = 4; wide[1] = 96; wide[3] = 10; wide[7] = 0x80; wide[8] = 0x01;
    wide[3+68] = 123; wide[3+92] = 0x80; wide[3+93] = 1;

    {
        ViiperDevice pad(argv[1], root);
        check(pad.create(address,true,true,error), error.c_str());
        check(pad.started() && resources()==3, "USB/IP selected once initialized");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!fs::exists(queryLog) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        check(fs::exists(queryLog), "volume worker starts while waiting for PipeWire sink");
        check(readLog().empty(), "no unrelated mixer adjusted before the sink exists");
        writeSinks(65535, true);
        const std::string initial = "set-sink-volume virtual-dualsense 100%\nset-sink-mute virtual-dualsense 0\n";
        check(waitLog(initial), "late PipeWire sink is restored to unity and unmuted");
        writeSinks(65536, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(1150));
        check(readLog() == initial, "unity volume is not repeatedly set");
        writeSinks(12000, false);
        check(waitLog(initial + "set-sink-volume virtual-dualsense 100%\n"), "changed volume restored during the session");
        writeSinks(65536, false);

        DualSenseInputState state; state.lx=42; state.buttons=button::kCross; state.gyroX=-100; state.chargeState=2;
        check(pad.update(state,error), error.c_str());
        check(input()[0]==42 && input()[7]==button::kCross && input()[19]==156 && input()[20]==255
              && input()[32]==0xC2, "input and 2k waveform flag encoded");
        std::thread callbackThread([&] {
            emit(hidFrame.data(),hidFrame.size());
            emit(envelope.data(),envelope.size());
            emit(bands.data(),bands.size());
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
            case 2: check(f.kind==FeedbackKind::AudioHaptics && f.audioSequence==7 && f.leftEnergy==0x1234 && !f.hasAudioFrequencyBands,
                          "audio envelope intact"); break;
            case 3: check(f.kind==FeedbackKind::AudioHaptics && f.leftEnergy==0x1234 &&
                          f.hasAudioFrequencyBands && f.bandEnergy==std::array<std::uint16_t,2>{0x1001,0x1002} &&
                          f.bandPeak==std::array<std::uint16_t,2>{0x1003,0x1004} &&
                          f.bandTransient==std::array<std::uint16_t,2>{0x1005,0x1006},
                          "frequency band trailer intact"); break;
            case 4: check(f.kind==FeedbackKind::AudioHapticWaveform && f.leftHapticSamples[0]==-2,
                          "1k waveform intact"); break;
            case 5: check(f.kind==FeedbackKind::AudioHapticWaveform2k && f.leftHapticSamples2k[0]==384 &&
                          f.hasRawAudioMeasurements && f.rawAudioPeaks[0]==123 && f.rawAudioFrames==384,
                          "2k waveform and diagnostics intact"); break;
            default: check(false,"unexpected frame");
            }
        };
        check(pad.dispatch(handler,error,1) && count==1, "bounded dispatch");
        check(poll(&fd,1,0)==1, "remaining queue stays readable");
        check(pad.dispatch(handler,error) && count==5, "all frame types delivered");
        check(poll(&fd,1,0)==0 && pad.outputs()==1 && pad.audioFrames()==4, "queue drain and counters");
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
        // Opt-out also applies if there is a matching low-volume sink.
        pad.setForceAudioVolume(false);
        writeSinks(1000, true);
        const auto beforeOptOut = readLog();
        check(pad.create(address,false,false,error),error.c_str());
        check(input()[32]==0x20, "non-Pro frequency-band opt-in");
        check(pad.update(state,error) && input()[32]==0x22,
              "frequency-band flag retained in subsequent input updates");
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        check(readLog() == beforeOptOut, "disabled volume lock never adjusts mixer");
        pad.close();
        patchVersion(14);
        check(pad.create(address,false,false,error),error.c_str());
        check(input()[32]==0, "ASB14 retains legacy envelope mode");
        pad.close();
        patchVersion(15);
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
        audio.rightEnergy=audio.rightPeak=audio.rightTransient=65535;
        audio.hasAudioFrequencyBands=true;
        audio.bandEnergy=audio.bandPeak=audio.bandTransient={65535,0};
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        rumble.handle(audio);
        check(waitFor([&] { return left>0 && right==25*257; }), "low-frequency audio on either channel mixes with ordinary rumble");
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
