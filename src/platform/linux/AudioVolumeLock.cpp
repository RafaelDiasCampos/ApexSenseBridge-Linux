// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/linux/AudioVolumeLock.h"

#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fcntl.h>
#include <mutex>
#include <optional>
#include <poll.h>
#include <regex>
#include <signal.h>
#include <spawn.h>
#include <sstream>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace asb::platform::linux_backend {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

std::optional<std::string> pactl(std::stop_token stop, std::vector<std::string> args) {
    if (stop.stop_requested()) return std::nullopt;
    int pipeFd[2];
    if (::pipe2(pipeFd, O_CLOEXEC) != 0) return std::nullopt;
    if (::fcntl(pipeFd[0], F_SETFL, O_NONBLOCK) != 0) {
        ::close(pipeFd[0]); ::close(pipeFd[1]); return std::nullopt;
    }
    // No shell; fixed program and separately passed arguments. Use C locale
    // for predictable pactl field names without changing the bridge's locale.
    std::vector<char*> argv;
    char program[] = "pactl";
    argv.push_back(program);
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    std::vector<char*> env;
    char locale[] = "LC_ALL=C";
    for (auto p = environ; *p; ++p)
        if (!std::string_view(*p).starts_with("LC_ALL=")) env.push_back(*p);
    env.push_back(locale);
    env.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions) != 0) {
        ::close(pipeFd[0]); ::close(pipeFd[1]); return std::nullopt;
    }
    int rc = ::posix_spawn_file_actions_adddup2(&actions, pipeFd[1], STDOUT_FILENO);
    if (!rc) rc = ::posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t child = -1;
    if (!rc) rc = ::posix_spawnp(&child, program, &actions, nullptr, argv.data(), env.data());
    ::posix_spawn_file_actions_destroy(&actions);
    ::close(pipeFd[1]);
    if (rc != 0) { ::close(pipeFd[0]); return std::nullopt; }

    std::string output;
    bool exited = false, eof = false, failed = false;
    int status = 0;
    const auto deadline = Clock::now() + 1500ms;
    while (!stop.stop_requested() && Clock::now() < deadline) {
        if (!eof) {
            char buffer[4096];
            const auto count = ::read(pipeFd[0], buffer, sizeof(buffer));
            if (count > 0) {
                output.append(buffer, static_cast<std::size_t>(count));
                if (output.size() > 1024 * 1024) { failed = true; break; }
            } else if (count == 0) eof = true;
            else if (errno != EAGAIN && errno != EINTR) { failed = true; break; }
        }
        if (!exited) {
            const auto result = ::waitpid(child, &status, WNOHANG);
            if (result == child) exited = true;
            else if (result < 0 && errno != EINTR) {
                if (errno == ECHILD) exited = true; // Already reaped; never signal a reused PID.
                failed = true; break;
            }
        }
        if (exited && eof) break;
        pollfd fd{pipeFd[0], POLLIN, 0};
        // A closed pipe is always ready, so wait without it while reaping.
        (void)::poll(eof ? nullptr : &fd, eof ? 0 : 1, 25);
    }
    ::close(pipeFd[0]);
    if (!exited) {
        ::kill(child, SIGKILL);
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    }
    if (failed || !exited || !eof || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return std::nullopt;
    return output;
}

std::string_view trim(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r");
    if (first == value.npos) return {};
    return value.substr(first, value.find_last_not_of(" \t\r") - first + 1);
}

struct Sink {
    std::string name;
    bool muted = false, muteKnown = false, volumeKnown = false, fullVolume = false;
    std::optional<std::string> card, apiCard, sysfsPath;
};

std::vector<Sink> matchingSinks(const std::string& output, std::string_view card,
                                const std::filesystem::path& cardPath) {
    // The stable raw PulseAudio unity value is 65536, even when the displayed
    // percentage rounds to 100%. Check every channel, not just the first.
    const std::regex volumePattern(R"(:\s*([0-9]+)\s*/)");
    std::vector<Sink> result;
    Sink sink;
    bool active = false;
    const auto finish = [&] {
        if (!active || sink.name.empty() || !sink.muteKnown || !sink.volumeKnown) return;
        if ((!sink.card && !sink.apiCard) || (sink.card && *sink.card != card) ||
            (sink.apiCard && *sink.apiCard != card)) return;
        // PulseAudio may expose a sysfs path relative to /sys, too. When
        // present it must identify the same card/interface, not another USB
        // device whose ALSA number happens to match.
        if (sink.sysfsPath && sink.sysfsPath->starts_with("/devices/")) {
            const auto real = cardPath.string();
            const auto path = *sink.sysfsPath;
            const auto deviceOffset = real.find("/devices/");
            if (!real.ends_with(path) && real.find(path + "/") == std::string::npos &&
                (deviceOffset == std::string::npos || !path.starts_with(real.substr(deviceOffset) + "/"))) return;
        }
        result.push_back(sink);
    };
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        const auto field = trim(line);
        if (field.starts_with("Sink #")) {
            finish(); sink = {}; active = true;
        } else if (active && field.starts_with("Name:")) {
            sink.name = trim(field.substr(5));
        } else if (active && field.starts_with("Mute:")) {
            const auto value = trim(field.substr(5));
            sink.muteKnown = value == "yes" || value == "no";
            sink.muted = value == "yes";
        } else if (active && field.starts_with("Volume:")) {
            sink.fullVolume = true;
            for (std::sregex_iterator i(line.begin(), line.end(), volumePattern), end; i != end; ++i) {
                sink.volumeKnown = true;
                sink.fullVolume &= (*i)[1].str() == "65536";
            }
        } else if (active) {
            const auto equal = field.find('=');
            if (equal == field.npos) continue;
            const auto key = trim(field.substr(0, equal));
            auto value = trim(field.substr(equal + 1));
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
                value.remove_prefix(1); value.remove_suffix(1);
            }
            if (key == "alsa.card") sink.card = value;
            if (key == "api.alsa.card") sink.apiCard = value;
            if (key == "sysfs.path") sink.sysfsPath = value;
        }
    }
    finish();
    return result;
}

bool sameCard(const std::filesystem::path& link, const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::canonical(link, ec) == path && !ec;
}
} // namespace

void AudioVolumeLock::start(std::filesystem::path cardLink, std::filesystem::path cardPath, bool verbose) {
    stop();
    const auto name = cardLink.filename().string();
    if (!name.starts_with("card") || name.size() <= 4) return;
    const auto card = name.substr(4);
    unsigned number = 0;
    const auto parsed = std::from_chars(card.data(), card.data() + card.size(), number);
    if (parsed.ec != std::errc{} || parsed.ptr != card.data() + card.size()) return;

    worker_ = std::jthread([link = std::move(cardLink), path = std::move(cardPath), card, verbose](std::stop_token stop) {
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        bool announced = false, warned = false;
        unsigned misses = 0;
        while (!stop.stop_requested() && sameCard(link, path)) {
            try {
                const auto listing = pactl(stop, {"list", "sinks"});
                const auto sinks = listing ? matchingSinks(*listing, card, path) : std::vector<Sink>{};
                bool ok = !sinks.empty();
                for (const auto& sink : sinks) {
                    if (stop.stop_requested() || !sameCard(link, path)) return;
                    if (!sink.fullVolume)
                        ok &= pactl(stop, {"set-sink-volume", sink.name, "100%"}).has_value();
                    if (stop.stop_requested() || !sameCard(link, path)) return;
                    if (sink.muted)
                        ok &= pactl(stop, {"set-sink-mute", sink.name, "0"}).has_value();
                }
                if (ok) {
                    misses = 0;
                    warned = false;
                    if (!announced && verbose)
                        std::fprintf(stderr, "Virtual DualSense audio volume locked to 100%% (ALSA card %s).\n", card.c_str());
                    announced = true;
                } else if (!stop.stop_requested() && ++misses >= 5 && !warned) {
                    std::fprintf(stderr, "Could not enforce virtual DualSense audio volume (ALSA card %s); check pactl and the active audio profile. Retrying.\n", card.c_str());
                    warned = true;
                    announced = false;
                }
            } catch (...) {
                // An optional desktop mixer failure must not stop haptics.
                if (!warned) std::fprintf(stderr, "Virtual DualSense audio volume enforcement failed; retrying.\n");
                warned = true;
            }
            cv.wait_for(lock, stop, 1s, [] { return false; });
        }
    });
}

void AudioVolumeLock::stop() noexcept {
    if (!worker_.joinable()) return;
    worker_.request_stop();
    worker_.join();
}

} // namespace asb::platform::linux_backend
