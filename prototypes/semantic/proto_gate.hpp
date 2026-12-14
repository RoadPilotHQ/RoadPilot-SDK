// Decides what the semantic prototype hands to the game. Stricter than the production plugin:
// it is locked until a client has sent an explicit disarm (neutral) message, and any error
// locks it again. Platform independent; time is injected.
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>

#include "input_protocol.hpp"
#include "input_state.hpp"

namespace roadpilot::proto {

using input::Output;
using input::ParseStatus;

// Upper limits of the prototype, well below full deflection.
constexpr float kMaxThrottle = 0.3f;
constexpr float kMaxBrake = 0.6f;
constexpr float kMaxSteering = 0.5f;
// A command older than this releases everything.
constexpr std::uint64_t kCommandTimeoutMs = 150;
// A longer pause between game frames (menu, pause, loading) releases everything.
constexpr std::uint64_t kMaxFrameGapMs = 500;

class ProtoGate {
 public:
  ProtoGate();

  // A raw pipe message (RoadPilot input protocol). Enabled commands are ignored while locked.
  ParseStatus handle_message(const std::uint8_t* data, std::size_t size, std::uint64_t now_ms);

  // Releases everything until the next explicit disarm message.
  void lock();

  // Values for this game frame.
  Output poll(std::uint64_t now_ms);

  bool locked();

 private:
  void lock_locked();
  bool stale_locked(std::uint64_t now_ms) const;

  std::mutex mutex_;
  input::InputState state_;
  bool locked_ = true;
  bool armed_ = false;
  bool polled_ = false;
  std::uint64_t last_command_ms_ = 0;
  std::uint64_t last_poll_ms_ = 0;
};

}  // namespace roadpilot::proto
