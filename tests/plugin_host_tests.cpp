// Loads the built plugin DLL into a fake SCS host and talks to it over the real
// named pipe. This checks the SDK-facing contract (device registration, callback
// protocol, value range) and the pipe transport. It is NOT evidence that the
// game accepts or applies the input; that must be verified in ATS/ETS2.
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "amtrucks/scssdk_ats.h"
#include "eurotrucks2/scssdk_eut2.h"
#include "input_protocol.hpp"
#include "scssdk_input.h"

using namespace roadpilot::input;

// The test build's pipe: never the one a running game owns. Built a second time with
// ROADPILOT_SEMANTIC for the semantical variant, which takes protocol version 3 only.
#ifdef ROADPILOT_SEMANTIC
static const char* const kDefaultPipeName = "\\\\.\\pipe\\roadpilot-input-test-v3";
static const bool kSemantical = true;
#else
static const char* const kDefaultPipeName = "\\\\.\\pipe\\roadpilot-input-test";
static const bool kSemantical = false;
#endif
typedef SCSAPI_RESULT_FPTR(init_fn_t)(const scs_u32_t, const scs_input_init_params_t* const);
typedef SCSAPI_VOID_FPTR(shutdown_fn_t)(void);

static int g_failures = 0;
#define CHECK(cond)                                                \
  do {                                                             \
    if (!(cond)) {                                                 \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
      ++g_failures;                                                \
    }                                                              \
  } while (0)

static scs_input_device_t g_device;
static scs_input_device_input_t g_inputs[8];
static int g_register_calls = 0;

static SCSAPI_RESULT fake_register(const scs_input_device_t* const info) {
  ++g_register_calls;
  g_device = *info;
  CHECK(info->input_count <= 8);
  std::memcpy(g_inputs, info->inputs, sizeof(scs_input_device_input_t) * info->input_count);
  g_device.inputs = g_inputs;
  return SCS_RESULT_ok;
}
static std::string g_log;
static SCSAPI_VOID fake_log(const scs_log_type_t, const scs_string_t text) {
  g_log += text;
  g_log += '\n';
}
static std::size_t logged(const char* text) { return g_log.find(text); }

struct Frame {
  float v[3];
  int events;
};

// Runs one game frame: calls the event callback until not_found.
static Frame run_frame(bool first_after_activation = false) {
  Frame f{{-1.0f, -1.0f, -2.0f}, 0};
  scs_u32_t flags = SCS_INPUT_EVENT_CALLBACK_FLAG_first_in_frame |
                    (first_after_activation ? SCS_INPUT_EVENT_CALLBACK_FLAG_first_after_activation : 0);
  for (int guard = 0; guard < 10; ++guard) {
    scs_input_event_t ev;
    std::memset(&ev, 0, sizeof(ev));
    ev.input_index = 99;
    const scs_result_t r = g_device.input_event_callback(&ev, flags, g_device.callback_context);
    flags = 0;
    if (r == SCS_RESULT_not_found) return f;
    CHECK(r == SCS_RESULT_ok);
    CHECK(ev.input_index < 3);
    // The game's steering axis is positive to the right; negated back here so that the
    // checks read in protocol sign (positive = left). check_game_side() tests the raw value.
    if (ev.input_index == 2) f.v[2] = 0.0f - ev.value_float.value;
    else if (ev.input_index < 3) f.v[ev.input_index] = ev.value_float.value;
    ++f.events;
  }
  CHECK(false);  // callback never returned not_found
  return f;
}

static bool in_range(const Frame& f) {
  // Throttle and brake 0..1, steering -1..1.
  for (int i = 0; i < 3; ++i) {
    const float lo = i == 2 ? -1.0f : 0.0f;
    if (!std::isfinite(f.v[i]) || f.v[i] < lo || f.v[i] > 1.0f) return false;
  }
  return true;
}

// Polls frames until `pred` holds or one second passes.
template <class P>
static bool wait_for(P pred) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (std::chrono::steady_clock::now() < end) {
    const Frame f = run_frame();
    CHECK(in_range(f));
    if (pred(f)) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

static bool write_raw(HANDLE pipe, const void* data, DWORD size) {
  DWORD written = 0;
  return WriteFile(pipe, data, size, &written, nullptr) && written == size;
}
static bool send_cmd_v2(HANDLE pipe, const Command& c) {
  auto m = encode_message_v2(c);
  if (kSemantical) m[4] = static_cast<std::uint8_t>(kProtocolVersionSemantic);
  return write_raw(pipe, m.data(), static_cast<DWORD>(m.size()));
}
// A client that cannot steer: version 1, or its like for the semantical variant.
static bool send_cmd(HANDLE pipe, const Command& c) {
  if (kSemantical) {
    Command pedals = c;
    pedals.steering_enabled = false;
    pedals.steering = 0.0f;
    return send_cmd_v2(pipe, pedals);
  }
  const auto m = encode_message(c);
  return write_raw(pipe, m.data(), static_cast<DWORD>(m.size()));
}

// Acts like a client heartbeat: resends `c` every 40 ms (well inside the 150 ms steering
// timeout) while polling game frames, until `pred` holds or `max_ms` pass.
template <class P>
static bool hold_until(HANDLE pipe, const Command& c, P pred, int max_ms = 2000) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
  auto next_send = std::chrono::steady_clock::now();
  while (std::chrono::steady_clock::now() < end) {
    if (std::chrono::steady_clock::now() >= next_send) {
      CHECK(send_cmd_v2(pipe, c));
      next_send += std::chrono::milliseconds(40);
    }
    const Frame f = run_frame();
    CHECK(in_range(f));
    if (pred(f)) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

static HANDLE connect_client(DWORD access = GENERIC_WRITE) {
  for (int i = 0; i < 100; ++i) {
    HANDLE h = CreateFileA(kDefaultPipeName, access, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
      DWORD mode = PIPE_READMODE_MESSAGE;
      SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
      return h;
    }
    if (GetLastError() == ERROR_PIPE_BUSY) WaitNamedPipeA(kDefaultPipeName, 100);
    else std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return INVALID_HANDLE_VALUE;
}

static auto is_zero = [](const Frame& f) {
  return f.v[0] == 0.0f && f.v[1] == 0.0f && f.v[2] == 0.0f;
};

struct Reply {
  bool ok = false;
  std::uint8_t flags = 0;
  std::uint8_t last_parse = 0;
  std::uint32_t accepted = 0, rejected = 0, frames = 0;
  float steering = 0.0f;
};

static Reply query(HANDLE pipe) {
  Reply r;
  const auto q = encode_status_query();
  if (!write_raw(pipe, q.data(), static_cast<DWORD>(q.size()))) return r;
  std::uint8_t m[64] = {};
  DWORD got = 0;
  if (!ReadFile(pipe, m, sizeof(m), &got, nullptr) || got != kStatusSize) return r;
  r.ok = std::memcmp(m, "RPIA", 4) == 0;
  r.flags = m[6];
  r.last_parse = m[7];
  std::memcpy(&r.accepted, m + 8, 4);
  std::memcpy(&r.rejected, m + 12, 4);
  std::memcpy(&r.frames, m + 16, 4);
  std::memcpy(&r.steering, m + 20, 4);
  return r;
}

// The status reply acknowledges commands and reports what the game was handed.
static void check_status_reply() {
  HANDLE pipe = connect_client(GENERIC_READ | GENERIC_WRITE);
  CHECK(pipe != INVALID_HANDLE_VALUE);
  if (pipe == INVALID_HANDLE_VALUE) return;

  Reply r = query(pipe);
  CHECK(r.ok && r.accepted == 0 && r.rejected == 0 && r.steering == 0.0f);
  CHECK((r.flags & (kStatusArmed | kStatusSteeringActive)) == 0);

  Command steer;
  steer.enabled = true;
  steer.steering = 0.2f;
  steer.steering_enabled = true;
  CHECK(hold_until(pipe, steer, [](const Frame& x) { return x.v[2] >= 0.19f; }));
  r = query(pipe);
  CHECK(r.ok && r.accepted > 0 && r.rejected == 0 && r.frames > 0 && r.steering >= 0.19f);
  CHECK(r.flags == (kStatusGamePolling | kStatusArmed | kStatusSteeringActive));

  // Queries are not heartbeats: they neither refresh the steering timeout nor arm anything.
  for (int i = 0; i < 8; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    CHECK(query(pipe).ok);
  }
  CHECK(is_zero(run_frame()));

  const std::uint8_t junk[5] = {1, 2, 3, 4, 5};
  CHECK(write_raw(pipe, junk, sizeof(junk)));
  r = query(pipe);
  CHECK(r.ok && r.rejected == 1 && r.last_parse == static_cast<std::uint8_t>(ParseStatus::BadSize));

  // A client that never reads its replies is dropped instead of stalling the plugin.
  const auto q = encode_status_query();
  for (int i = 0; i < 200; ++i) {
    if (!write_raw(pipe, q.data(), static_cast<DWORD>(q.size()))) break;
  }
  CloseHandle(pipe);

  pipe = connect_client(GENERIC_READ | GENERIC_WRITE);
  CHECK(pipe != INVALID_HANDLE_VALUE);
  if (pipe == INVALID_HANDLE_VALUE) return;
  r = query(pipe);
  CHECK(r.ok && r.accepted == 0 && r.rejected == 0);  // counters are per connection
  CloseHandle(pipe);
}

// The value the game actually receives, without the helper's sign correction.
static float raw_steering() {
  float value = -2.0f;
  scs_u32_t flags = SCS_INPUT_EVENT_CALLBACK_FLAG_first_in_frame;
  scs_input_event_t ev;
  std::memset(&ev, 0, sizeof(ev));
  while (g_device.input_event_callback(&ev, flags, g_device.callback_context) == SCS_RESULT_ok) {
    if (ev.input_index == 2) value = ev.value_float.value;
    flags = 0;
  }
  return value;
}

// Activation, polling and the steering sign as the game sees them, with every stage logged
// in order.
static void check_game_side() {
  HANDLE pipe = connect_client();
  CHECK(pipe != INVALID_HANDLE_VALUE);
  if (pipe == INVALID_HANDLE_VALUE) return;
  Command left;
  left.enabled = true;
  left.steering = 0.2f;
  left.steering_enabled = true;
  CHECK(hold_until(pipe, left, [](const Frame& x) { return x.v[2] >= 0.19f; }));
  CHECK(send_cmd_v2(pipe, left));
  CHECK(raw_steering() <= -0.19f);  // left in the protocol is negative for the game
  CloseHandle(pipe);
  CHECK(wait_for(is_zero));

  const char* const stages[] = {"plugin loaded",
                                kSemantical ? "semantical device registered"
                                            : "generic device registered",
                                "ready, waiting",
                                "device activated", "polling callback invoked",
                                "steering value 0."};
  std::size_t previous = 0;
  for (const char* stage : stages) {
    const std::size_t at = logged(stage);
    CHECK(at != std::string::npos && at >= previous);
    if (at != std::string::npos) previous = at;
  }
}

// Every frame must hand the game an explicit, positive zero on the steering input. A frame
// without the event would leave the game with whatever it saw last.
static bool stays_neutral(int frames) {
  for (int i = 0; i < frames; ++i) {
    const float value = raw_steering();  // -2 if no steering event was reported
    if (value != 0.0f || std::signbit(value)) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return true;
}

// Left and right, each followed by an explicit neutral command and by a lost client.
static void check_neutral() {
  HANDLE pipe = connect_client();
  CHECK(pipe != INVALID_HANDLE_VALUE);
  if (pipe == INVALID_HANDLE_VALUE) return;
  for (const float side : {0.2f, -0.2f}) {
    Command steer;
    steer.enabled = true;
    steer.steering_enabled = true;
    steer.steering = side;
    const auto reached = [side](const Frame& x) { return x.v[2] * side > 0.0f && std::fabs(x.v[2]) >= 0.19f; };
    CHECK(hold_until(pipe, steer, reached));
    CHECK(raw_steering() * side < 0.0f);  // the game's sign is the opposite

    // Armed neutral, as the binding helper's -Direction Neutral sends it, held for 400 ms.
    Command neutral = steer;
    neutral.steering = 0.0f;
    CHECK(hold_until(pipe, neutral, [](const Frame& x) { return x.v[2] == 0.0f; }));
    for (int i = 0; i < 10; ++i) {
      CHECK(send_cmd_v2(pipe, neutral));
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      CHECK(stays_neutral(3));
    }

    // Disconnect while steering: neutral without any further message, and it stays so.
    CHECK(hold_until(pipe, steer, reached));
    CloseHandle(pipe);
    CHECK(wait_for([](const Frame& x) { return x.v[2] == 0.0f; }));
    CHECK(stays_neutral(60));  // well past both timeouts
    pipe = connect_client();
    CHECK(pipe != INVALID_HANDLE_VALUE);
    if (pipe == INVALID_HANDLE_VALUE) return;
    CHECK(stays_neutral(3));  // a new client inherits nothing
  }
  CloseHandle(pipe);
  CHECK(wait_for(is_zero));
}

// Neither variant takes the other's steering: it means something else.
static void check_other_version() {
  HANDLE pipe = connect_client();
  CHECK(pipe != INVALID_HANDLE_VALUE);
  if (pipe == INVALID_HANDLE_VALUE) return;
  Command c;
  c.enabled = true;
  c.throttle = 0.3f;
  c.steering = 0.2f;
  c.steering_enabled = true;
  auto m = encode_message_v2(c);
  m[4] = static_cast<std::uint8_t>(kSemantical ? kProtocolVersionV2 : kProtocolVersionSemantic);
  for (int i = 0; i < 10; ++i) {
    CHECK(write_raw(pipe, m.data(), static_cast<DWORD>(m.size())));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(is_zero(run_frame()));
  }
  CloseHandle(pipe);
}

#ifdef ROADPILOT_SEMANTIC
// Runs the measuring tool against the plugin while the fake game polls; returns its exit code
// and the extremes of what the game was handed, in protocol sign.
static DWORD run_tool(const char* arguments, float (&low)[3], float (&high)[3]) {
  std::string line = std::string("\"") + ROADPILOT_MEASURE_PATH + "\" " + arguments;
  STARTUPINFOA startup = {};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process = {};
  if (!CreateProcessA(nullptr, &line[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup,
                      &process)) {
    return 99;
  }
  while (WaitForSingleObject(process.hProcess, 0) == WAIT_TIMEOUT) {
    const Frame f = run_frame();
    CHECK(in_range(f));
    for (int i = 0; i < 3; ++i) {
      low[i] = std::min(low[i], f.v[i]);
      high[i] = std::max(high[i], f.v[i]);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  DWORD exit = 99;
  GetExitCodeProcess(process.hProcess, &exit);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return exit;
}

static void check_measure_tool() {
  float low[3] = {0, 0, 0}, high[3] = {0, 0, 0};
  CHECK(run_tool("pedals 0 0.02", low, high) == 0);
  CHECK(high[0] == 0.3f && high[1] == 0.6f && low[2] == 0.0f && high[2] == 0.0f);
  CHECK(is_zero(run_frame()));
  float s_low[3] = {0, 0, 0}, s_high[3] = {0, 0, 0};
  CHECK(run_tool("steering 0 0.2", s_low, s_high) == 0);
  CHECK(s_high[0] == 0.0f && s_high[1] == 0.0f && s_low[2] < 0.0f && s_high[2] > 0.0f);
  CHECK(s_low[2] >= -0.4f && s_high[2] <= 0.4f);
  CHECK(run_tool("nonsense", s_low, s_high) == 2);
  CHECK(is_zero(run_frame()));
}
#endif

static void run_session(init_fn_t init, shutdown_fn_t shutdown, const char* game_id) {
  scs_input_init_params_v100_t params;
  std::memset(&params, 0, sizeof(params));
  params.common.game_name = "Fake";
  params.common.game_id = game_id;
  params.common.game_version = SCS_MAKE_VERSION(1, 0);
  params.common.log = fake_log;
  params.register_device = fake_register;

  g_register_calls = 0;
  g_log.clear();
  CHECK(init(SCS_INPUT_VERSION_1_00, &params) == SCS_RESULT_ok);
  CHECK(g_register_calls == 1);
  // "ready" is only logged once the pipe exists, and the log names it.
  CHECK(logged("listening on ") != std::string::npos);
  CHECK(logged(kDefaultPipeName) != std::string::npos);
  CHECK(logged("TEST BUILD") != std::string::npos);
  // Generic: a controller with axes that the player binds. Semantical: named like game mixes.
  CHECK(g_device.type == (kSemantical ? SCS_INPUT_DEVICE_TYPE_semantical
                                      : SCS_INPUT_DEVICE_TYPE_generic));
  CHECK(std::strcmp(g_device.name, kSemantical ? "roadpilot_semantic" : "roadpilot_input") == 0);
  CHECK(g_device.input_active_callback != nullptr);
  CHECK(g_device.input_count == 3);
  CHECK(g_device.input_event_callback != nullptr);
  CHECK(g_inputs[0].value_type == SCS_VALUE_TYPE_float);
  CHECK(g_inputs[1].value_type == SCS_VALUE_TYPE_float);
  CHECK(g_inputs[2].value_type == SCS_VALUE_TYPE_float);
  CHECK(std::strcmp(g_inputs[0].name, kSemantical ? "aforward" : "throttle") == 0);
  CHECK(std::strcmp(g_inputs[1].name, kSemantical ? "abackward" : "brake") == 0);
  CHECK(std::strcmp(g_inputs[2].name, "steering") == 0);

  // Startup state, no client yet: activated like the game does it, then safe zeros.
  g_device.input_active_callback(1, g_device.callback_context);
  Frame f = run_frame(true);
  CHECK(f.events == 3 && is_zero(f));

  HANDLE pipe = connect_client();
  CHECK(pipe != INVALID_HANDLE_VALUE);
  if (pipe == INVALID_HANDLE_VALUE) {
    shutdown();
    return;
  }

  CloseHandle(pipe);
  check_other_version();
#ifdef ROADPILOT_SEMANTIC
  check_measure_tool();
#endif
  check_game_side();
  check_neutral();
  check_status_reply();
  pipe = connect_client();  // write-only clients keep working
  CHECK(pipe != INVALID_HANDLE_VALUE);

  // Valid input reaches the callback.
  CHECK(send_cmd(pipe, {true, 0.5f, 0.0f}));
  CHECK(wait_for([](const Frame& x) { return x.v[0] == 0.5f && x.v[1] == 0.0f; }));

  // Out-of-range values are clamped.
  CHECK(send_cmd(pipe, {true, 4.0f, 0.0f}));
  CHECK(wait_for([](const Frame& x) { return x.v[0] == 1.0f; }));

  // Throttle + brake: brake wins.
  CHECK(send_cmd(pipe, {true, 0.9f, 0.4f}));
  CHECK(wait_for([](const Frame& x) { return x.v[0] == 0.0f && x.v[1] == 0.4f; }));

  // Invalid message (wrong size) -> safe.
  CHECK(send_cmd(pipe, {true, 0.5f, 0.0f}));
  CHECK(wait_for([](const Frame& x) { return x.v[0] == 0.5f; }));
  const std::uint8_t junk[5] = {1, 2, 3, 4, 5};
  CHECK(write_raw(pipe, junk, sizeof(junk)));
  CHECK(wait_for(is_zero));

  // Explicit disarm.
  CHECK(send_cmd(pipe, {true, 0.5f, 0.0f}));
  CHECK(wait_for([](const Frame& x) { return x.v[0] == 0.5f; }));
  CHECK(send_cmd(pipe, {false, 0.5f, 0.0f}));
  CHECK(wait_for(is_zero));

  // Stale input: no update for longer than the timeout (250 ms).
  CHECK(send_cmd(pipe, {true, 0.7f, 0.0f}));
  CHECK(wait_for([](const Frame& x) { return x.v[0] == 0.7f; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  f = run_frame();
  CHECK(is_zero(f));

  // Steering (protocol v2): needs both flags, is rate limited, and is released when the
  // client stops refreshing it. Throttle/brake keep working with v2 messages.
  Command steer;
  steer.enabled = true;
  steer.steering = -0.2f;
  steer.steering_enabled = true;
  CHECK(hold_until(pipe, steer, [](const Frame& x) { return x.v[2] <= -0.19f; }));
  steer.steering = 0.2f;  // reversal passes through zero, then ramps to the other side
  CHECK(hold_until(pipe, steer, [](const Frame& x) { return x.v[2] >= 0.19f; }));
  // The value never exceeds the commanded target.
  CHECK(!hold_until(pipe, steer, [](const Frame& x) { return x.v[2] > 0.2001f; }, 300));
  // Stop refreshing: steering is neutral after the 150 ms timeout (steering was the only
  // armed output; throttle/brake are 0 anyway).
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK(is_zero(run_frame()));
  // Only the enabled flag, without steering_enabled: steering stays 0.
  steer.steering_enabled = false;
  CHECK(!hold_until(pipe, steer, [](const Frame& x) { return x.v[2] != 0.0f; }, 300));
  // A v1 client cannot steer.
  CHECK(send_cmd(pipe, {true, 0.4f, 0.0f}));
  CHECK(wait_for([](const Frame& x) { return x.v[0] == 0.4f && x.v[2] == 0.0f; }));
  // Explicit disarm releases steering immediately.
  steer.steering_enabled = true;
  CHECK(hold_until(pipe, steer, [](const Frame& x) { return x.v[2] > 0.0f; }));
  steer.enabled = false;
  CHECK(send_cmd_v2(pipe, steer));
  CHECK(wait_for(is_zero));

  // Connection loss while armed -> safe, and stays safe.
  CHECK(send_cmd(pipe, {true, 0.8f, 0.0f}));
  CHECK(wait_for([](const Frame& x) { return x.v[0] == 0.8f; }));
  CloseHandle(pipe);
  CHECK(wait_for(is_zero));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(is_zero(run_frame()));

  // A new client can reconnect afterwards.
  pipe = connect_client();
  CHECK(pipe != INVALID_HANDLE_VALUE);
  if (pipe != INVALID_HANDLE_VALUE) {
    CHECK(send_cmd(pipe, {true, 0.3f, 0.0f}));
    CHECK(wait_for([](const Frame& x) { return x.v[0] == 0.3f; }));
    // Device deactivation disarms.
    g_device.input_active_callback(0, g_device.callback_context);
    CHECK(is_zero(run_frame()));
    CloseHandle(pipe);
  }

  shutdown();
}

// `--serve <seconds>`: runs the test plugin in a fake game at about 60 frames per second, so
// that pipe clients such as the application's binding script can be tried without a game.
static int serve(init_fn_t init, shutdown_fn_t shutdown, int seconds) {
  scs_input_init_params_v100_t p;
  std::memset(&p, 0, sizeof(p));
  p.common.game_id = SCS_GAME_ID_ATS;
  p.common.log = [](const scs_log_type_t, const scs_string_t text) {
    std::printf("plugin log: %s\n", text);
  };
  p.register_device = fake_register;
  if (init(SCS_INPUT_VERSION_1_00, &p) != SCS_RESULT_ok) return 1;
  float peak[3] = {0.0f, 0.0f, 0.0f};
  float right = 0.0f, left = 0.0f;  // steering extremes in protocol sign
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  while (std::chrono::steady_clock::now() < end) {
    const Frame f = run_frame();
    for (int i = 0; i < 3; ++i) peak[i] = std::max(peak[i], std::fabs(f.v[i]));
    right = std::min(right, f.v[2]);
    left = std::max(left, f.v[2]);
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }
  shutdown();
  std::printf("peak throttle %.3f brake %.3f steering %.3f\n", peak[0], peak[1], peak[2]);
  // What the game itself receives is the negation (see plugin.cpp).
  std::printf("steering handed to the game: min %.3f max %.3f\n", 0.0f - left, 0.0f - right);
  return g_failures ? 1 : 0;
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  HMODULE dll = LoadLibraryA(ROADPILOT_PLUGIN_PATH);
  CHECK(dll != nullptr);
  if (!dll) return 1;
  auto init = reinterpret_cast<init_fn_t>(GetProcAddress(dll, "scs_input_init"));
  auto shutdown = reinterpret_cast<shutdown_fn_t>(GetProcAddress(dll, "scs_input_shutdown"));
  CHECK(init && shutdown);
  if (!init || !shutdown) return 1;

  if (argc == 3 && std::strcmp(argv[1], "--serve") == 0) {
    return serve(init, shutdown, std::atoi(argv[2]));
  }

  // Unsupported API version / game are refused.
  {
    scs_input_init_params_v100_t p;
    std::memset(&p, 0, sizeof(p));
    p.common.game_id = SCS_GAME_ID_ATS;
    p.common.log = fake_log;
    p.register_device = fake_register;
    CHECK(init(SCS_MAKE_VERSION(2, 0), &p) == SCS_RESULT_unsupported);
    p.common.game_id = "other";
    CHECK(init(SCS_INPUT_VERSION_1_00, &p) == SCS_RESULT_unsupported);
  }

  // init/shutdown may cycle several times per load; both games must work.
  run_session(init, shutdown, SCS_GAME_ID_ATS);
  run_session(init, shutdown, SCS_GAME_ID_EUT2);

  if (g_failures) {
    std::printf("%d check(s) failed\n", g_failures);
    return 1;
  }
  std::printf("plugin host tests passed\n");
  return 0;
}
