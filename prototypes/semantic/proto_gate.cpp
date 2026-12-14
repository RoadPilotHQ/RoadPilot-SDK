#include "proto_gate.hpp"

#include <algorithm>

namespace roadpilot::proto {

ProtoGate::ProtoGate() : state_(kCommandTimeoutMs, kCommandTimeoutMs) {}

void ProtoGate::lock_locked() {
  locked_ = true;
  armed_ = false;
  state_.disarm();
}

void ProtoGate::lock() {
  std::lock_guard<std::mutex> guard(mutex_);
  lock_locked();
}

bool ProtoGate::locked() {
  std::lock_guard<std::mutex> guard(mutex_);
  return locked_;
}

// A clock that went backwards counts as stale.
bool ProtoGate::stale_locked(std::uint64_t now_ms) const {
  return armed_ && (now_ms < last_command_ms_ || now_ms - last_command_ms_ > kCommandTimeoutMs);
}

ParseStatus ProtoGate::handle_message(const std::uint8_t* data, std::size_t size,
                                      std::uint64_t now_ms) {
  input::Command command;
  const ParseStatus status = input::parse_message(data, size, command);
  std::lock_guard<std::mutex> guard(mutex_);
  if (status != ParseStatus::Ok) {
    lock_locked();
  } else if (!command.enabled) {
    // The explicit neutral state: the only thing that unlocks.
    locked_ = false;
    armed_ = false;
    state_.disarm();
  } else if (stale_locked(now_ms)) {
    lock_locked();
  } else if (!locked_) {
    armed_ = state_.apply(command, now_ms);
    last_command_ms_ = now_ms;
  }
  return status;
}

Output ProtoGate::poll(std::uint64_t now_ms) {
  std::lock_guard<std::mutex> guard(mutex_);
  const bool gap =
      polled_ && (now_ms < last_poll_ms_ || now_ms - last_poll_ms_ > kMaxFrameGapMs);
  polled_ = true;
  last_poll_ms_ = now_ms;
  if (armed_ && (gap || stale_locked(now_ms))) lock_locked();
  if (!armed_) return Output{};
  Output out = state_.poll(now_ms);
  out.throttle = std::min(out.throttle, kMaxThrottle);
  out.brake = std::min(out.brake, kMaxBrake);
  out.steering = std::clamp(out.steering, -kMaxSteering, kMaxSteering);
  return out;
}

}  // namespace roadpilot::proto
