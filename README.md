# ApexSenseBridge for Linux

[![Linux build](https://github.com/RafaelDiasCampos/ApexSenseBridge-Linux/actions/workflows/linux.yml/badge.svg)](https://github.com/RafaelDiasCampos/ApexSenseBridge-Linux/actions/workflows/linux.yml)

A foreground Linux bridge that makes a Flydigi Apex controller appear as a USB
DualSense and translates game feedback back to the physical controller. Start
it before playing and leave it running. There is no GUI or game detection.

Based on **[ReynArts/ApexSenseBridge](https://github.com/ReynArts/ApexSenseBridge)**,
starting from upstream commit [`1adf78d`](https://github.com/ReynArts/ApexSenseBridge/commit/1adf78dacbfcc6eb6f2f41ae7cc8060962e148b6).
The portable core is updated through upstream stable commit
[`ccecef8`](https://github.com/ReynArts/ApexSenseBridge/commit/ccecef8b73312034e11766197ad015977347d4ec)
(1.1.0). Windows-only tray, updater and driver changes are intentionally excluded.
The original project supplies the controller protocols, trigger translators and
Apex 6 Pro haptic renderer. This repository adds Linux VIIPER/USB-IP and HID/UHID backends,
input isolation, command-line tools and Linux integration tests. Upstream history
and source notices are retained. The exact baseline commit is linked in the
[protocol documentation](docs/wiki/Controller-Protocol.md).

**Tested by the user on an Apex 5 in Overwatch and Warframe.** Apex 4 and the
Apex 6 family have automated protocol/integration coverage, but have not yet
been physically validated with this Linux port. Firmware and connection mode
can affect compatibility; the table describes implemented support.

## Supported devices and features

| Feature | Apex 4 | Apex 5 | Apex 6 | Apex 6 Pro / PBZ |
| --- | --- | --- | --- | --- |
| USB / 2.4 GHz receiver | DInput mode | PC/XInput or DInput | PC/XInput mode | PC/XInput mode |
| Buttons, sticks, independent LT/RT | Yes | Yes | Yes | Yes |
| Game adaptive-trigger effects | FORCEADAPT resistance | FORCEADAPT resistance | No supported trigger hardware | Translated voice-coil trigger haptics |
| Standard grip rumble | Yes | Yes | If kernel driver exposes `FF_RUMBLE` | Yes, voice-coil renderer |
| Gyroscope and accelerometer | Experimental upstream calibration | Yes | Not decoded | Vendor IMU when advertised |
| Game-controlled RGB | Not implemented | Yes | Not implemented | Opt-in |
| Temporary onboard profile selection | Not implemented | Slots 1–4, restored on exit | Not implemented | Slots 1–4, restored on exit |
| Battery reporting | Unavailable | Yes | When firmware reports it | When firmware reports it |
| Manual touchpad gesture profiles | Yes | Yes | Yes | Yes |

Other implemented features include adjustable trigger/rumble/gyro strength,
manual controller selection, direct hardware tests, JSON diagnostics, optional
HID tracing and status snapshots. Physical gamepad events are isolated while
the virtual controller is active. Fresh inputs are forwarded immediately;
feedback writes and diagnostic I/O run separately to keep them out of the input
path. See [model details](docs/linux-models.md), [features](docs/linux-features.md)
and [latency notes](docs/linux-latency.md).

RGB follows colors sent by the game to the virtual DualSense lightbar. It does
not add effects to games that do not send lightbar commands. The bridge backs
up the Apex 5 lighting configuration and restores it on exit. Apex 6 Pro RGB
is explicitly enabled with `--sync-lightbar`; these are stored firmware writes,
so the upstream 1.5-second minimum delay, color tolerance and 300-update limit
are retained. Its backup lives under `$XDG_STATE_HOME/ApexSenseBridge/` (default
`~/.local/state/ApexSenseBridge/`), keyed to the receiver serial/USB location.
A subsequent RGB-enabled session can recover a backup after a crash; keep the
same receiver connected to the same port for recovery.

### Changes in 1.1.0

- Revised Apex 5 per-zone and rhythmic trigger emulation (default on; disable
  with `--no-zone-emulation`) and adaptive Apex 4 rumble write pacing.
- Revised Apex 6 Pro trigger renderer, bursts and release muting, plus native
  diagnostic presets and live trigger travel (`test-triggers --sweep` for
  scripted travel).
- Apex 6 Pro IMU, profile selection and optional RGB, with independent Linux
  metadata and evdev input; Apex 6 battery refresh when the firmware reports it.
- Manual `alan-wake-2` touchpad profile (View tap / hold -> right / left click).
- `--lightbar-max-brightness 0..100` caps color brightness without raising the
  controller's saved brightness.

The VIIPER backend exposes the complete USB DualSense, including 48 kHz
four-channel audio. Its ASB15 Linux extensions provide frequency-band envelope
feedback for Apex 4/5 and standard Apex 6, and preserve native waveform feedback
for Apex 6 Pro. Older ASB14 libraries keep the original spatial envelope mapping.
1 kHz PCM is the default; `--pcm-rate 2000` opts into experimental 2 kHz
rendering. UHID is still available for conventional HID feedback.

## Build and install

Requirements: Linux with `hidraw`, `uhid`, `evdev` and `hid-playstation`, a C++20
compiler, CMake 3.20+, Make or Ninja, and Python 3 for the test suite and Steam
launcher. An offline UHID-only build needs only the C/C++ system runtime.
The optional VIIPER build additionally requires Git, Go 1.26.2 or later,
a C compiler (cgo), and access to Go module dependencies.

```sh
git clone https://github.com/RafaelDiasCampos/ApexSenseBridge-Linux.git
cd ApexSenseBridge-Linux
make VIIPER=ON
make test VIIPER=ON
sudo make PREFIX=/usr install
sudo make install-udev
```

With `PREFIX=/usr`, `make install` puts `ApexSenseBridge` and
`apexsensebridge-steam` in `/usr/bin`, plus licenses and setup files under
`/usr/share/ApexSenseBridge`. This matches the Arch package install path.
Build as your normal user first; the install target never compiles as root.
`install-udev` installs the device permission rule and a module-load file for
future boots. Complete the one-time setup below before running.

For a user-only binary installation, use `make install PREFIX="$HOME/.local"`;
the system device-permission setup still needs administrator access. For a
system install with the same `/usr/bin` path as the Arch package, configure
CMake with `/usr` explicitly:

```sh
cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build-linux --parallel
sudo cmake --install build-linux
```

`BUILD_DIR`, `BUILD_TYPE`, `JOBS`, `PREFIX` and staging `DESTDIR` are configurable
in the Makefile. Use `-DBUILD_TESTING=OFF` with CMake to build only the native
bridge without the Python test dependency. Use `make VIIPER=OFF` for an
offline UHID-only build, or configure CMake with `-DASB_BUILD_VIIPER=ON`
for the full backend. For a cached/pinned VIIPER checkout use
`VIIPER_SOURCE_DIR=/path/to/VIIPER` (Make) or
`-DASB_VIIPER_SOURCE_DIR=/path/to/VIIPER` (CMake). The build always uses
VIIPER commit `6b71b148a2243fab77ee1a46f4e22e00bd7d5a04` and the upstream
ASB14 patch, plus Linux-only attachment, connection cleanup, USB/IP framing, optional
envelope pacing and ASB15 frequency-band patches. The shared library is loaded dynamically, so a
missing library does not break a UHID build.

The [build action](https://github.com/RafaelDiasCampos/ApexSenseBridge-Linux/actions/workflows/linux.yml)
compiles and tests Debug and Release builds on Ubuntu 24.04. Its downloadable
artifact contains the Release binary, setup files, documentation, licenses and
the corresponding source. Build locally if your distribution's runtime is
older than the artifact's runtime. CI tests use simulated devices; they do not
replace hardware testing.

## Create a release manually

Open **[Actions → Linux release](https://github.com/RafaelDiasCampos/ApexSenseBridge-Linux/actions/workflows/release.yml)
→ Run workflow**. Select `main`, enter a new tag such as `linux-v10`, optionally
mark it as a prerelease, and run it. The workflow builds and tests the selected
revision, then creates the tag and publishes a GitHub release with the Linux
package and SHA-256 checksum. Existing tags/releases are never overwritten.
It uses GitHub's built-in token; no additional secret is needed. Releases only
run manually, not on pushes or tags. Keep version identifiers in `--version`
aligned with your chosen release series when preparing later versions.

## One-time device permissions

From the repository directory:

```sh
sudo make install-udev
sudo modprobe uhid
sudo modprobe hid-playstation
sudo udevadm control --reload-rules
sudo udevadm trigger --subsystem-match=misc --sysname-match=uhid
sudo udevadm settle
```

Reconnect the controller/receiver, then run the bridge as your normal desktop
user. The rules grant the active local desktop session access, rather than
making every input device world-writable. Headless sessions need their own
ACL/group configuration. `install-udev` also loads the required modules at
future boots through `/etc/modules-load.d/apexsensebridge.conf`. It does not reload rules or reconnect
devices automatically.

## Audio haptics and backend selection

By default (`--backend auto`), the bridge tries VIIPER first. It verifies that
Linux enumerates both the matching HID controller and an ALSA USB audio card.
If the library is absent, attachment is denied, or either interface fails
to enumerate, it reports the reason and uses UHID instead. The choice remains
fixed through physical Flydigi reconnects; if the virtual USB device disappears
during a game, the bridge stops instead of silently replacing the game's device.

On Arch Linux, install the optional runtime utilities and load the modules:

```sh
sudo pacman -S usbip sudo libpulse
sudo modprobe vhci-hcd
sudo modprobe snd-usb-audio
sudo modprobe hid-playstation
ApexSenseBridge diagnose
```

USB/IP attachment needs permission to attach a device to the kernel's virtual
USB host. The bridge tries normal `usbip` first, then noninteractive
`sudo -n` for the fixed system `usbip` executable, limited by the invocation
to IPv4 loopback. It does not prompt for a password or run the bridge as root.
For a manual session, authorize sudo in the same terminal before running:

```sh
sudo -v
ApexSenseBridge --backend usbip --verbose
```

If your sudo policy uses terminal-specific credentials, Steam may not inherit
the authorization. For unattended Steam launches an administrator may explicitly
allow loopback-only USB/IP attachment using `visudo`. For example, on Arch
with sudo 1.9.10+ (replace `USERNAME` with the intended account):

```sudoers
USERNAME ALL=(root) NOPASSWD: /usr/bin/usbip ^--tcp-port [0-9]{1,5} attach -r 127[.]0[.]0[.]1 -b [0-9]+-[0-9]+$
```

This is **optional** and grants that user the ability to attach arbitrary
locally served USB/IP devices, not just ApexSenseBridge. Do not grant broad
passwordless sudo, make the vhci sysfs node world-writable, or run the whole
bridge as root. The package never installs a sudoers rule.

```sh
ApexSenseBridge --backend auto          # default: VIIPER, else UHID
ApexSenseBridge --backend usbip         # strict USB audio; fail if unavailable
ApexSenseBridge --backend uhid          # existing HID-only implementation
ApexSenseBridge --backend usbip --pcm-rate 2000  # experimental Apex 6 Pro
```

Audio haptics must be supplied by the game. Channels 1/2 are speaker/headphone
audio and channels 3/4 are left/right haptics. Keep your usual speakers/headset
as the default sound output; do not redirect the game's entire soundtrack to
the controller. VIIPER has no physical speaker playback path in this bridge.

By default the bridge uses `pactl` (PipeWire-Pulse or PulseAudio; Arch:
`libpulse`, Debian/Ubuntu: `pulseaudio-utils`) to keep the matching virtual
controller's sink at 100% (all channels, 0 dB) and unmuted. It checks
approximately once per second on a separate worker, including when the sink
appears late or is changed during gameplay. It never sets the default sink or
touches unrelated speakers/headphones. This is best-effort; direct ALSA
playback, game-specific stream volume and systems without pactl are unaffected.
For PipeWire, the PulseAudio-compatible server (`pipewire-pulse`) must be
running for this adjustment to work. The `pactl` tool is a runtime dependency
of the volume lock, not of the standalone UHID backend.
Use `--no-force-audio-volume` to leave the desktop mixer untouched or
`--force-audio-volume` to explicitly enable the default. With `--verbose`,
the bridge reports when the lock succeeds.

For troubleshooting, check that `aplay -l` and PipeWire show the controller,
and that `--verbose` or `--telemetry-json status.json` reports increasing
`audio_frames` in a game with native DualSense audio haptics. Steam Input should
be disabled. Some Wine/Proton versions and games may not select the audio
endpoint. For testing PipeWire vs direct ALSA timing on conventional grip
motors, launch with `ASB_PACE_USB_AUDIO=1 ApexSenseBridge --backend usbip --verbose`.
This experimental opt-in paces USB isochronous completions to the audio packet
clock without changing PCM waveform negotiation or haptic gain. Omit the
environment variable to compare with the original timing. Verbose output also
includes decoded audio envelope peaks and physical motor-write counts.
On an Apex 5 over its 2.4 GHz receiver, the USB/IP controller,
input/trigger/RGB feedback, four-channel ALSA card and direct rear-channel
audio-to-rumble playback have been tested successfully. The native rumble
mapping is left/strong and right/weak, not two equivalent spatial actuators.
Native game/Proton audio compatibility, other controller models, frequency
band tuning and latency still need real-hardware validation. Automated tests
simulate the patched C ABI and Linux device enumeration.

### Frequency-based audio rumble

For conventional rumble (Apex 4/5 and standard Apex 6 with kernel rumble), the
ASB15 library separates the original 48 kHz rear-channel PCM into bands with
a 100 Hz crossover, a 15 Hz DC/very-low-frequency cutoff and a 500 Hz upper
cutoff. Each band uses RMS, peak and rising-transient measurements in the
existing 5 ms envelope windows. The stronger measurement of the two haptic
channels drives the corresponding motor, so duplicated or opposite-phase
audio does not double or cancel the effect. Low frequencies drive the strong
motor; high frequencies drive the weak motor, regardless of stereo side.
The filter frequencies are initial tuning values, not the physical motor
frequencies. Standard HID rumble still uses left/strong and right/weak.
The conventional motor gain limit is 500%; the existing silence and timeout
handling is unchanged. Apex 6 Pro retains 1/2 kHz stereo PCM and its spatial
envelope fallback. ASB14 libraries still work with the former envelope mapping.

With the bridge running in USB/IP mode, use ALSA's four-channel speaker test
(replace `Controller` with the card ID from `aplay -l` if necessary):

```sh
# 40 Hz on either haptic channel: predominantly strong motor
speaker-test -D hw:Controller,0 -c 4 -r 48000 -F S16_LE -t sine -f 40 -s 3 -S 30
speaker-test -D hw:Controller,0 -c 4 -r 48000 -F S16_LE -t sine -f 40 -s 4 -S 30
# 250 Hz on either haptic channel: predominantly weak motor
speaker-test -D hw:Controller,0 -c 4 -r 48000 -F S16_LE -t sine -f 250 -s 3 -S 30
speaker-test -D hw:Controller,0 -c 4 -r 48000 -F S16_LE -t sine -f 250 -s 4 -S 30
```

Compare the two frequencies and both haptic channels; a tone at the crossover
may drive both motors. Stop each playback before starting the next. Use
moderate amplitude initially. Rebuild both the executable and the patched
library to enable the new conversion.

## Play

```sh
ApexSenseBridge list
ApexSenseBridge test-triggers
ApexSenseBridge
```

Start the bridge before the game. In Steam, choose the game's **Properties →
Controller → Disable Steam Input** so native DualSense feedback can reach the
bridge. Enable adaptive triggers in the game if it has a setting. Keep the
bridge running; **Ctrl+C stops it and restores controller settings**. No special
HID override launch options were needed in the confirmed Overwatch setup.

The bridge waits quietly when no controller is connected, rescanning every
half-second. If the controller sleeps or disconnects, it releases virtual
buttons/triggers, keeps the same virtual DualSense alive, and resumes after
reconnection. Game trigger effects and the last lightbar color are retained;
old rumble is not replayed. Original Apex 5 settings are restored before starting
a fresh session, so an interrupted RGB/profile change does not become the new
baseline. No per-input scan delay is added.

After the first connection, selection follows the same USB device by serial
or USB location, even if its `/dev/hidrawN` number changes. For devices without a
unique serial, reconnect to the same USB port. Switching from cable to receiver,
pairing a different model, or choosing another controller may require a restart.
`--once` retains the old one-shot behavior for troubleshooting. `--seconds N`
limits the entire bridge lifetime, including time spent waiting.

## Start automatically with a Steam game

After installation and device setup, open the game's **Properties → General →
Launch Options** and enter:

```text
/usr/bin/apexsensebridge-steam -- %command%
```

Also set **Properties → Controller → Disable Steam Input**, and enable native
adaptive triggers in the game when available. The launcher starts Steam's
game/Proton command immediately and runs the bridge in the background. It does not wait for a controller or bridge readiness. The
bridge keeps scanning and connects when you turn the controller on. Even a
bridge startup failure does not prevent the game from starting. When the game
command exits, the launcher stops its bridge with normal settings restoration.
Steam's Stop button stops both. Close any manually running bridge before using
this launcher. Games must support controller hotplug to pick up a controller
that appears after they start.

Bridge settings go before `--`. Existing game wrappers go after it:

```text
/usr/bin/apexsensebridge-steam --touchpad-profile warframe -- %command%
/usr/bin/apexsensebridge-steam --strength 75 -- gamemoderun %command%
```

Use an absolute path for a custom installation, for example
`/home/you/.local/bin/apexsensebridge-steam`. Quote paths containing spaces. Logging is disabled by default; bridge output is
discarded. Add `--log /absolute/path.log` before `--` to save bridge output to a
file, overwritten each run. The launcher keeps Steam's environment for the game and removes runtime library overrides only from the
native bridge. Games whose launch command exits immediately after spawning a
separate launcher may need the bridge run manually instead. Flatpak Steam needs
access to the installed binaries, Python and controller nodes; these host launch
instructions assume a native Steam installation. Valve documents the
[Launch Options field](https://help.steampowered.com/en/faqs/view/7D01-D2DD-D75E-2955).

Normal bridge runs print startup, shutdown, warnings and errors. They do not
continually print statistics or trigger effects. Add `--verbose` to see those:

```sh
ApexSenseBridge --verbose
ApexSenseBridge --strength 75 --rumble-strength 50
ApexSenseBridge --no-lightbar
ApexSenseBridge --touchpad-profile warframe
ApexSenseBridge --telemetry-json status.json
ApexSenseBridge --trace-hid bridge-hid.log
ApexSenseBridge --help
```

Tracing and JSON status files are explicit opt-ins and work without `--verbose`.
Explicit diagnostic commands such as `input-status` and `test-gyro` display their
requested samples; `--json` provides machine-readable diagnostic output.

```sh
ApexSenseBridge diagnose --json
ApexSenseBridge identify --json
ApexSenseBridge input-status --seconds 5
ApexSenseBridge test-rumble --seconds 2
ApexSenseBridge test-gyro
ApexSenseBridge test-rgb --color 00AAFF
```

For Apex 5 motor isolation diagnostics, stop the bridge and compare the
vendor HID output with the native PC/XInput gamepad's kernel FF_RUMBLE:

```sh
ApexSenseBridge test-rumble --left 100 --right 0 --seconds 3 --verbose
ApexSenseBridge test-rumble --left 0 --right 100 --seconds 3 --verbose
ApexSenseBridge test-rumble --native-rumble --left 100 --right 0 --seconds 3
ApexSenseBridge test-rumble --native-rumble --left 0 --right 100 --seconds 3
```

The native diagnostic requires a writable FF_RUMBLE gamepad matched to the
verified Apex 5 USB parent; it does not change profiles or start the bridge.
These tests distinguish the vendor-command path from the kernel gamepad path,
but neither successful writes nor simulated tests establish which physical
motors actually vibrate. If the native behavior is different, report which
channel and connection mode were used before changing the production mapping.

Consult [Linux setup and troubleshooting](docs/linux.md) if permissions, Proton
or duplicate device enumeration cause trouble. While the bridge is running,
test the **virtual DualSense** in Steam's input tester. The physical Flydigi may
still be listed but appear unresponsive because its gamepad events are grabbed.
Direct HIDAPI consumers can bypass that isolation. Use `--device /dev/hidrawN`
when several supported controllers are connected.

## Scope and differences from the original project

This Linux port does **not** implement the original Windows tray/GUI, game
process detection, automatic game profiles, Playnite integration, Windows
installer/driver management.
The checkout contains only the Linux runtime, tests, diagnostics, setup files
and documentation. Upstream history and attribution remain available in Git.

Native DualSense PCM/audio haptics require the VIIPER/USB-IP backend.
UHID has no USB audio endpoint. Apex 4/5 and standard Apex 6 (when
`FF_RUMBLE` is exposed) approximate audio with their existing motors; only
Apex 6 Pro's compatible voice-coil hardware reproduces waveforms.
Standard motor rumble and supported adaptive-trigger effects work independently.
Bluetooth and Switch mode are unsupported. Standard Apex 6 motion, RGB and
profile control are not implemented. There is no gyro-to-mouse mapper, arbitrary
button remapper or extra physical touchpad. Apex 4/5 use raw controls, so custom
onboard remaps, curves and extra paddles are not fully reproduced by this port.

Games must actually emit native DualSense effects. A game that only sends
XInput rumble cannot provide weapon-specific adaptive triggers through this
bridge. This project does not inject into game processes.

Cleanup handles normal exit, supported stop signals and errors. A power loss or
`SIGKILL` cannot run cleanup; reconnect the controller if settings or effects
remain active. Run `reset` to stop supported trigger/rumble effects. If you exit while the
controller is absent, its settings cannot be restored; reconnect or power-cycle
it. Reconnect checkpoints last only while the bridge process stays alive.

## Controller protocol and contributing

The [controller protocol wiki](https://github.com/RafaelDiasCampos/ApexSenseBridge-Linux/wiki/Controller-Protocol)
documents V1/V2/V3 framing, model identification, input layouts, triggers,
rumble, RGB and routing. Its [versioned source](docs/wiki/Controller-Protocol.md)
is kept with the code. These are reverse-engineered implementation notes,
not an official Flydigi specification.

Useful reports include the model, firmware, connection/mode, bridge version,
`diagnose --json` and the exact failing feature. Capture traces only when needed
and inspect them before sharing; they may contain controller activity or device
identifiers. Please distinguish physical results from simulated test results.

## License and credits

Distributed under [GPL-3.0-or-later](LICENSE); the full GPL text is included in
[packaging/linux/VIIPER-LICENSE.txt](packaging/linux/VIIPER-LICENSE.txt). See
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for upstream, VIIPER and other
component notices. Existing per-file licenses are retained. This is an
independent community project, unaffiliated with Flydigi, Sony or the games.
