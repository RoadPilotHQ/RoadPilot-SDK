// PROTOTYPE, not for normal use. A semantical SCS input device: each input feeds the game mix
// of the same name (controls.sii: semantical.<name>), with no controller selection and no
// binding. The game polls it as soon as the plugin is loaded, so ProtoGate keeps every value at
// neutral until a test client disarms and then arms it on the prototype's own pipe.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>

#include "amtrucks/scssdk_ats.h"
#include "amtrucks/scssdk_input_ats.h"
#include "eurotrucks2/scssdk_eut2.h"
#include "eurotrucks2/scssdk_input_eut2.h"
#include "pipe_server.hpp"
#include "proto_gate.hpp"
#include "proto_names.hpp"
#include "scssdk_input.h"

namespace {

using namespace roadpilot;

constexpr scs_u32_t kThrottleIndex = 0;
constexpr scs_u32_t kBrakeIndex = 1;
constexpr scs_u32_t kSteeringIndex = 2;
constexpr scs_u32_t kInputCount = 3;
constexpr std::uint64_t kPollingWindowMs = 500;

std::uint64_t now_ms() {
  using namespace std::chrono;
  return static_cast<std::uint64_t>(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

struct Plugin final : input::MessageSink {
  proto::ProtoGate gate;
  scs_log_t log = nullptr;
  std::unique_ptr<input::PipeServer> pipe;
  proto::Output frame{};  // snapshot taken once per game frame
  scs_u32_t next_input = kInputCount;
  bool was_armed = false;  // game thread only

  std::mutex status_mutex;  // guards status and last_frame_ms
  input::Status status;
  std::uint64_t last_frame_ms = 0;

  void on_connect() override {
    gate.lock();  // a new client inherits nothing
    std::lock_guard<std::mutex> lock(status_mutex);
    status.accepted = 0;
    status.rejected = 0;
    status.last_parse = input::ParseStatus::Ok;
  }

  std::size_t on_message(const std::uint8_t* data, std::size_t size, std::uint8_t* reply,
                         std::size_t reply_capacity) override {
    if (input::is_status_query(data, size)) {
      if (reply_capacity < input::kStatusSize) return 0;
      std::lock_guard<std::mutex> lock(status_mutex);
      input::Status current = status;
      current.game_polling = last_frame_ms != 0 && now_ms() - last_frame_ms <= kPollingWindowMs;
      const auto encoded = input::encode_status(current);
      std::memcpy(reply, encoded.data(), encoded.size());
      return encoded.size();
    }
    const input::ParseStatus parsed = gate.handle_message(data, size, now_ms());
    std::lock_guard<std::mutex> lock(status_mutex);
    status.last_parse = parsed;
    ++(parsed == input::ParseStatus::Ok ? status.accepted : status.rejected);
    return 0;
  }

  void on_disconnect() override { gate.lock(); }

  void message(const char* text) const {
    if (log) log(SCS_LOG_TYPE_message, text);
  }

  // Game thread, once per frame.
  void next_frame() {
    const std::uint64_t now = now_ms();
    frame = gate.poll(now);
    if (frame.enabled != was_armed) {
      was_armed = frame.enabled;
      message(was_armed ? "[roadpilot-semantic-proto] armed by the test client"
                        : "[roadpilot-semantic-proto] released, all inputs neutral");
    }
    std::lock_guard<std::mutex> lock(status_mutex);
    last_frame_ms = now;
    ++status.frames;
    status.armed = frame.enabled;
    status.steering_active = frame.steering_active;
    status.steering = frame.steering;
    status.throttle = frame.throttle;
    status.brake = frame.brake;
  }
};

std::unique_ptr<Plugin> g_plugin;

SCSAPI_VOID input_active_callback(const scs_u8_t active, const scs_context_t context) {
  Plugin& p = *static_cast<Plugin*>(context);
  if (!active) p.gate.lock();
  p.message(active ? "[roadpilot-semantic-proto] device activated by the game"
                   : "[roadpilot-semantic-proto] device deactivated by the game");
}

SCSAPI_RESULT input_event_callback(scs_input_event_t* const event_info, const scs_u32_t flags,
                                   const scs_context_t context) {
  Plugin& p = *static_cast<Plugin*>(context);
  if (flags & (SCS_INPUT_EVENT_CALLBACK_FLAG_first_in_frame |
               SCS_INPUT_EVENT_CALLBACK_FLAG_first_after_activation)) {
    p.next_frame();
    p.next_input = 0;
  }
  if (p.next_input >= kInputCount) return SCS_RESULT_not_found;

  // All inputs every frame, zeros included: an input that is not reported may keep its value.
  event_info->input_index = p.next_input;
  float value = 0.0f;
  switch (p.next_input) {
    case kThrottleIndex: value = p.frame.throttle; break;
    case kBrakeIndex: value = p.frame.brake; break;
    // Protocol: positive = left. The game's steering mix subtracts semantical.steering.
    case kSteeringIndex: value = 0.0f - p.frame.steering; break;
  }
  event_info->value_float.value = value;
  ++p.next_input;
  return SCS_RESULT_ok;
}

}  // namespace

SCSAPI_RESULT scs_input_init(const scs_u32_t version, const scs_input_init_params_t* const params) {
  if (version != SCS_INPUT_VERSION_1_00) return SCS_RESULT_unsupported;
  const auto* p = static_cast<const scs_input_init_params_v100_t*>(params);

  const char* game = p->common.game_id;
  if (std::strcmp(game, SCS_GAME_ID_EUT2) != 0 && std::strcmp(game, SCS_GAME_ID_ATS) != 0) {
    p->common.log(SCS_LOG_TYPE_error, "[roadpilot-semantic-proto] unsupported game");
    return SCS_RESULT_unsupported;
  }

  g_plugin = std::make_unique<Plugin>();
  g_plugin->log = p->common.log;
  g_plugin->message("[roadpilot-semantic-proto] PROTOTYPE plugin loaded");

  // The names are the game's mix names.
  static const scs_input_device_input_t inputs[kInputCount] = {
      {"aforward", "Prototype Throttle", SCS_VALUE_TYPE_float},
      {"abackward", "Prototype Brake", SCS_VALUE_TYPE_float},
      {"steering", "Prototype Steering", SCS_VALUE_TYPE_float},
  };
  scs_input_device_t device;
  std::memset(&device, 0, sizeof(device));
  device.name = "roadpilot_semantic_proto";
  device.display_name = "RoadPilot Semantic Prototype";
  device.type = SCS_INPUT_DEVICE_TYPE_semantical;
  device.input_count = kInputCount;
  device.inputs = inputs;
  device.callback_context = g_plugin.get();
  device.input_active_callback = input_active_callback;
  device.input_event_callback = input_event_callback;

  if (p->register_device(&device) != SCS_RESULT_ok) {
    p->common.log(SCS_LOG_TYPE_error, "[roadpilot-semantic-proto] unable to register device");
    g_plugin.reset();
    return SCS_RESULT_generic_error;
  }

  g_plugin->pipe = std::make_unique<input::PipeServer>(proto::kPipeName, *g_plugin);
  if (!g_plugin->pipe->start()) {
    p->common.log(SCS_LOG_TYPE_error, "[roadpilot-semantic-proto] unable to start pipe server");
    g_plugin.reset();
    return SCS_RESULT_generic_error;
  }
  g_plugin->message("[roadpilot-semantic-proto] ready, locked until a client disarms");
  return SCS_RESULT_ok;
}

SCSAPI_VOID scs_input_shutdown(void) {
  if (g_plugin) {
    g_plugin->pipe.reset();  // joins the pipe thread before the gate goes away
    g_plugin->gate.lock();
    g_plugin.reset();
  }
}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }
