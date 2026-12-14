// Manual test client of the semantic prototype: one axis, one value, for a short time, then
// neutral for two seconds, then disarm. It talks only to the prototype's pipe.
#include <windows.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "input_protocol.hpp"
#include "proto_gate.hpp"
#include "proto_names.hpp"

using namespace roadpilot;

namespace {

constexpr auto kHeartbeat = std::chrono::milliseconds(25);
constexpr auto kNeutralHold = std::chrono::seconds(2);

int usage() {
  std::printf(
      "usage: roadpilot-semantic-send <steering|throttle|brake> <value> <seconds> [delay]\n"
      "  steering -%.1f..%.1f (positive = left), throttle 0..%.1f, brake 0..%.1f\n"
      "  seconds 0.1..10, delay before arming 0..60 (default 5)\n",
      proto::kMaxSteering, proto::kMaxSteering, proto::kMaxThrottle, proto::kMaxBrake);
  return 2;
}

bool number(const char* text, double low, double high, double& out) {
  char* end = nullptr;
  out = std::strtod(text, &end);
  // The margin lets a limit typed in decimal pass its float constant.
  return end != text && *end == '\0' && std::isfinite(out) && out >= low - 1e-6 &&
         out <= high + 1e-6;
}

bool write(HANDLE pipe, const void* data, DWORD size) {
  DWORD written = 0;
  return WriteFile(pipe, data, size, &written, nullptr) && written == size;
}

bool send(HANDLE pipe, const input::Command& command) {
  const auto message = input::encode_message_v2(command);
  return write(pipe, message.data(), static_cast<DWORD>(message.size()));
}

struct Reply {
  bool ok = false;
  bool polling = false;
  bool armed = false;
  float steering = 0.0f, throttle = 0.0f, brake = 0.0f;
};

Reply query(HANDLE pipe) {
  Reply r;
  const auto q = input::encode_status_query();
  if (!write(pipe, q.data(), static_cast<DWORD>(q.size()))) return r;
  std::uint8_t m[64] = {};
  DWORD got = 0;
  if (!ReadFile(pipe, m, sizeof(m), &got, nullptr) || got != input::kStatusSize) return r;
  r.ok = std::memcmp(m, "RPIA", 4) == 0;
  r.polling = (m[6] & input::kStatusGamePolling) != 0;
  r.armed = (m[6] & input::kStatusArmed) != 0;
  std::memcpy(&r.steering, m + 20, 4);
  std::memcpy(&r.throttle, m + 24, 4);
  std::memcpy(&r.brake, m + 28, 4);
  return r;
}

// Holds `command` for `duration`; false if the pipe fails or the plugin releases on its own.
bool hold(HANDLE pipe, const input::Command& command, std::chrono::duration<double> duration,
          const char* label) {
  const auto start = std::chrono::steady_clock::now();
  auto report = start + std::chrono::milliseconds(200);
  while (std::chrono::steady_clock::now() - start < duration) {
    if (!send(pipe, command)) return false;
    std::this_thread::sleep_for(kHeartbeat);
    if (std::chrono::steady_clock::now() < report) continue;
    report += std::chrono::milliseconds(500);
    const Reply r = query(pipe);
    if (!r.ok || !r.polling || !r.armed) {
      std::printf("stopped: the plugin released (game paused, or a command came late)\n");
      return false;
    }
    std::printf("%s %5.1f s: steering %+.3f throttle %.3f brake %.3f\n", label,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
                r.steering, r.throttle, r.brake);
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 4 || argc > 5) return usage();
  const bool steering = std::strcmp(argv[1], "steering") == 0;
  const bool throttle = std::strcmp(argv[1], "throttle") == 0;
  if (!steering && !throttle && std::strcmp(argv[1], "brake") != 0) return usage();
  const double low = steering ? -proto::kMaxSteering : 0.0;
  const double high = steering    ? proto::kMaxSteering
                      : throttle ? proto::kMaxThrottle
                                 : proto::kMaxBrake;
  double value = 0.0, seconds = 0.0, delay = 5.0;
  if (!number(argv[2], low, high, value) || !number(argv[3], 0.1, 10.0, seconds) ||
      (argc == 5 && !number(argv[4], 0.0, 60.0, delay))) {
    return usage();
  }

  const HANDLE pipe = CreateFileA(proto::kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
  if (pipe == INVALID_HANDLE_VALUE) {
    std::printf("cannot open %s: is the game running with the prototype plugin?\n",
                proto::kPipeName);
    return 1;
  }
  DWORD mode = PIPE_READMODE_MESSAGE;
  SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);

  input::Command neutral;  // enabled = false: the explicit neutral state
  bool ok = send(pipe, neutral);
  std::printf("arming %s %+.3f in %.0f s; put the game in front. Ctrl+C aborts.\n", argv[1],
              value, delay);
  std::this_thread::sleep_for(std::chrono::duration<double>(delay));
  ok = ok && send(pipe, neutral);
  const Reply before = query(pipe);
  if (!ok || !before.ok || !before.polling) {
    std::printf("not armed: the game does not poll the device (paused, menu or not active)\n");
    CloseHandle(pipe);
    return 1;
  }

  input::Command command;
  command.enabled = true;
  command.steering_enabled = steering;
  if (steering) command.steering = static_cast<float>(value);
  else if (throttle) command.throttle = static_cast<float>(value);
  else command.brake = static_cast<float>(value);
  input::Command zero = command;
  zero.throttle = zero.brake = zero.steering = 0.0f;

  ok = hold(pipe, command, std::chrono::duration<double>(seconds), "value  ") &&
       hold(pipe, zero, kNeutralHold, "neutral");
  send(pipe, neutral);
  CloseHandle(pipe);
  std::printf(ok ? "done, disarmed\n" : "ended early, disarmed\n");
  return ok ? 0 : 1;
}
