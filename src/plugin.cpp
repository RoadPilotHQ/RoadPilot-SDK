// Built twice (CMakeLists.txt): as the generic device, and with ROADPILOT_SEMANTIC as a
// semantical one. State, safety rules, timeouts and pipe handling are the same code.
//
// SCS Input API glue (SDK 1.16, input API 1.00). Only translates between the SDK
// callbacks and InputState; all decisions live in InputState.
//
// The device is "generic": the player selects it as a controller and binds its axes, and the
// game then reads each value as an axis position, like a wheel. A "semantical" device needs no
// setup, but ATS treated its steering as a turn command: the wheel kept turning while the value
// was not zero and stayed where it was at zero, so it could not be centred.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

#include "amtrucks/scssdk_ats.h"
#include "amtrucks/scssdk_input_ats.h"
#include "eurotrucks2/scssdk_eut2.h"
#include "eurotrucks2/scssdk_input_eut2.h"
#include "input_state.hpp"
#include "pipe_server.hpp"
#include "scssdk_input.h"

namespace {

using namespace roadpilot::input;

#ifdef ROADPILOT_SEMANTIC
constexpr bool kSemantical = true;
// A semantical input feeds the game mix of the same name (controls.sii: semantical.<name>).
constexpr const char* kThrottleName = "aforward";
constexpr const char* kBrakeName = "abackward";
constexpr const char* kDeviceName = "roadpilot_semantic";
constexpr const char* kRegistered = "[roadpilot-input] semantical device registered";
#else
constexpr bool kSemantical = false;
constexpr const char* kThrottleName = "throttle";
constexpr const char* kBrakeName = "brake";
constexpr const char* kDeviceName = "roadpilot_input";
constexpr const char* kRegistered = "[roadpilot-input] generic device registered";
#endif

// How long the load waits for the pipe thread to try creating the pipe.
constexpr unsigned kPipeWaitMs = 2000;

constexpr scs_u32_t kThrottleIndex = 0;
constexpr scs_u32_t kBrakeIndex = 1;
constexpr scs_u32_t kSteeringIndex = 2;
constexpr scs_u32_t kInputCount = 3;

std::uint64_t now_ms() {
  using namespace std::chrono;
  return static_cast<std::uint64_t>(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

// A game frame counts as recent for this long.
constexpr std::uint64_t kPollingWindowMs = 500;

// What happened on the pipe thread and still has to be written to the game log. The SCS log
// function may only be called on the game thread.
constexpr unsigned kLogConnected = 0x01;
constexpr unsigned kLogDisconnected = 0x02;
constexpr unsigned kLogFirstCommand = 0x04;
constexpr unsigned kLogInvalid = 0x08;

struct Plugin final : MessageSink {
  InputState state;
  scs_log_t log = nullptr;
  std::unique_ptr<PipeServer> pipe;
  Output frame{};  // snapshot taken once per game frame
  scs_u32_t next_input = kInputCount;

  std::mutex status_mutex;  // guards status and last_frame_ms
  Status status;
  std::uint64_t last_frame_ms = 0;
  std::atomic<unsigned> pending_log{0};
  bool logged_polling = false;   // game thread only
  bool logged_steering = false;  // game thread only

  void on_connect() override {
    {
      std::lock_guard<std::mutex> lock(status_mutex);
      status.accepted = 0;
      status.rejected = 0;
      status.last_parse = ParseStatus::Ok;
    }
    pending_log |= kLogConnected;
  }

  std::size_t on_message(const std::uint8_t* data, std::size_t size, std::uint8_t* reply,
                         std::size_t reply_capacity) override {
    if (is_status_query(data, size)) {
      if (reply_capacity < kStatusSize) return 0;
      std::lock_guard<std::mutex> lock(status_mutex);
      Status current = status;
      current.game_polling = last_frame_ms != 0 && now_ms() - last_frame_ms <= kPollingWindowMs;
      const auto encoded = encode_status(current);
      std::memcpy(reply, encoded.data(), encoded.size());
      return encoded.size();
    }
    ParseStatus parsed;
    if (kSemantical) {
      std::array<std::uint8_t, kMessageSizeV2> message{};
      if (accept_version(data, size, true, message)) {
        parsed = state.handle_message(message.data(), message.size(), now_ms());
      } else {
        state.disarm();
        // Report what is wrong with it; a well-formed generic message is the wrong version.
        Command ignored;
        parsed = parse_message(data, size, ignored);
        if (parsed == ParseStatus::Ok) parsed = ParseStatus::BadVersion;
      }
    } else {
      parsed = state.handle_message(data, size, now_ms());
    }
    std::lock_guard<std::mutex> lock(status_mutex);
    status.last_parse = parsed;
    if (parsed == ParseStatus::Ok) {
      if (status.accepted++ == 0) pending_log |= kLogFirstCommand;
    } else if (status.rejected++ == 0) {
      pending_log |= kLogInvalid;  // once per connection, so a bad client cannot flood the log
    }
    return 0;
  }

  void on_disconnect() override {
    state.on_disconnect();
    pending_log |= kLogDisconnected;
  }

  void message(const char* text) const {
    if (log) log(SCS_LOG_TYPE_message, text);
  }

  // Game thread, once per frame: take the snapshot, record it and write the pending log lines.
  void next_frame() {
    const std::uint64_t now = now_ms();
    frame = state.poll(now);
    {
      std::lock_guard<std::mutex> lock(status_mutex);
      last_frame_ms = now;
      ++status.frames;
      status.armed = frame.enabled;
      status.steering_active = frame.steering_active;
      status.steering = frame.steering;
      status.throttle = frame.throttle;
      status.brake = frame.brake;
    }
    if (!logged_polling) {
      logged_polling = true;
      message("[roadpilot-input] input polling callback invoked by the game");
    }
    const unsigned events = pending_log.exchange(0);
    if (events & kLogConnected) {
      logged_steering = false;
      message("[roadpilot-input] pipe client connected");
    }
    if (events & kLogFirstCommand) message("[roadpilot-input] first valid command received");
    if ((events & kLogInvalid) && log) {
      log(SCS_LOG_TYPE_warning, "[roadpilot-input] invalid message, input disarmed");
    }
    if (events & kLogDisconnected) {
      message("[roadpilot-input] pipe client disconnected, input disarmed");
    }
    if (!logged_steering && frame.steering != 0.0f) {
      logged_steering = true;
      char line[96];
      std::snprintf(line, sizeof(line),
                    "[roadpilot-input] steering value %.3f supplied to the game (positive = left)",
                    static_cast<double>(frame.steering));
      message(line);
    }
  }
};

std::unique_ptr<Plugin> g_plugin;

SCSAPI_VOID input_active_callback(const scs_u8_t active, const scs_context_t context) {
  Plugin& p = *static_cast<Plugin*>(context);
  if (!active) p.state.disarm();
  p.message(active ? "[roadpilot-input] device activated by the game"
                   : "[roadpilot-input] device deactivated by the game, input disarmed");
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

  // All axes are reported every frame, including neutral zeros, so releasing works.
  event_info->input_index = p.next_input;
  float value = 0.0f;
  switch (p.next_input) {
    case kThrottleIndex: value = p.frame.throttle; break;
    case kBrakeIndex: value = p.frame.brake; break;
    // The protocol's steering is positive to the left, like the game's steering telemetry.
    // A joystick axis is positive to the right (the game's "steering" mix subtracts it), so it
    // is negated here.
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
    p->common.log(SCS_LOG_TYPE_error, "[roadpilot-input] unsupported game");
    return SCS_RESULT_unsupported;
  }

  g_plugin = std::make_unique<Plugin>();
  g_plugin->log = p->common.log;
  g_plugin->message("[roadpilot-input] plugin loaded");
#ifdef ROADPILOT_TEST_BUILD
  g_plugin->message("[roadpilot-input] TEST BUILD on a test pipe, not for the game");
#endif

  static const scs_input_device_input_t inputs[kInputCount] = {
      {kThrottleName, "Throttle", SCS_VALUE_TYPE_float},
      {kBrakeName, "Brake", SCS_VALUE_TYPE_float},
      {"steering", "Steering", SCS_VALUE_TYPE_float},
  };
  scs_input_device_t device;
  std::memset(&device, 0, sizeof(device));
  device.name = kDeviceName;
  device.display_name = "RoadPilot Input";
  device.type =
      kSemantical ? SCS_INPUT_DEVICE_TYPE_semantical : SCS_INPUT_DEVICE_TYPE_generic;
  device.input_count = kInputCount;
  device.inputs = inputs;
  device.callback_context = g_plugin.get();
  device.input_active_callback = input_active_callback;
  device.input_event_callback = input_event_callback;

  if (p->register_device(&device) != SCS_RESULT_ok) {
    p->common.log(SCS_LOG_TYPE_error, "[roadpilot-input] unable to register device");
    g_plugin.reset();
    return SCS_RESULT_generic_error;
  }
  g_plugin->message(kRegistered);

  g_plugin->pipe = std::make_unique<PipeServer>(kDefaultPipeName, *g_plugin);
  if (!g_plugin->pipe->start()) {
    p->common.log(SCS_LOG_TYPE_error, "[roadpilot-input] unable to start pipe server");
    g_plugin.reset();
    return SCS_RESULT_generic_error;
  }
  // "Ready" is only claimed once the pipe exists. If it cannot be created (the name is taken,
  // or access is denied) the thread keeps trying, so the plugin stays loaded, but the log
  // says that no client can connect, with the name and the Windows error.
  unsigned long pipe_error = 0;
  if (g_plugin->pipe->wait_created(kPipeWaitMs, &pipe_error)) {
    g_plugin->message(("[roadpilot-input] listening on " + g_plugin->pipe->name()).c_str());
    p->common.log(SCS_LOG_TYPE_message, "[roadpilot-input] ready, waiting for pipe client");
  } else {
    g_plugin->message(("[roadpilot-input] cannot create pipe " + g_plugin->pipe->name() +
                       " (windows error " + std::to_string(pipe_error) +
                       "), retrying: no client can connect")
                          .c_str());
  }
  return SCS_RESULT_ok;
}

SCSAPI_VOID scs_input_shutdown(void) {
  if (g_plugin) {
    g_plugin->pipe.reset();  // joins the pipe thread before state goes away
    g_plugin->state.disarm();
    g_plugin.reset();
  }
}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }
