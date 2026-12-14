// Loads the test build of the prototype into a fake SCS host and drives it with the test build
// of the sender. It checks the SDK-facing contract only; it says nothing about the game.
#include <windows.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "amtrucks/scssdk_ats.h"
#include "eurotrucks2/scssdk_eut2.h"
#include "input_protocol.hpp"
#include "proto_names.hpp"
#include "scssdk_input.h"

typedef SCSAPI_RESULT_FPTR(init_fn_t)(const scs_u32_t, const scs_input_init_params_t* const);
typedef SCSAPI_VOID_FPTR(shutdown_fn_t)(void);

static int g_failures = 0;
#define CHECK(cond)                                               \
  do {                                                            \
    if (!(cond)) {                                                \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                               \
    }                                                             \
  } while (0)

static scs_input_device_t g_device;
static scs_input_device_input_t g_inputs[3];

static SCSAPI_RESULT fake_register(const scs_input_device_t* const info) {
  g_device = *info;
  if (info->input_count == 3) std::memcpy(g_inputs, info->inputs, sizeof(g_inputs));
  return SCS_RESULT_ok;
}
static SCSAPI_VOID fake_log(const scs_log_type_t, const scs_string_t) {}

struct Frame {
  float v[3];  // as the game receives them: aforward, abackward, steering
  int events;
};

static Frame run_frame() {
  Frame f{{-9.0f, -9.0f, -9.0f}, 0};
  scs_u32_t flags = SCS_INPUT_EVENT_CALLBACK_FLAG_first_in_frame;
  scs_input_event_t ev;
  std::memset(&ev, 0, sizeof(ev));
  while (f.events < 5 && g_device.input_event_callback(&ev, flags, g_device.callback_context) ==
                             SCS_RESULT_ok) {
    if (ev.input_index < 3) f.v[ev.input_index] = ev.value_float.value;
    ++f.events;
    flags = 0;
  }
  return f;
}

static bool neutral(const Frame& f) {
  return f.events == 3 && f.v[0] == 0.0f && f.v[1] == 0.0f && f.v[2] == 0.0f;
}

struct Peak {
  float low[3] = {0, 0, 0}, high[3] = {0, 0, 0};
  DWORD exit = 99;
};

// Runs the sender against the plugin while the fake game polls at about 60 frames a second.
static Peak run_sender(const char* arguments) {
  Peak peak;
  std::string line = std::string("\"") + PROTO_SEND_PATH + "\" " + arguments;
  STARTUPINFOA startup = {};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process = {};
  if (!CreateProcessA(nullptr, &line[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup,
                      &process)) {
    return peak;
  }
  while (WaitForSingleObject(process.hProcess, 0) == WAIT_TIMEOUT) {
    const Frame f = run_frame();
    CHECK(f.events == 3);
    for (int i = 0; i < 3; ++i) {
      peak.low[i] = std::fmin(peak.low[i], f.v[i]);
      peak.high[i] = std::fmax(peak.high[i], f.v[i]);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }
  GetExitCodeProcess(process.hProcess, &peak.exit);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return peak;
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  HMODULE dll = LoadLibraryA(PROTO_PLUGIN_PATH);
  CHECK(dll != nullptr);
  if (!dll) return 1;
  auto init = reinterpret_cast<init_fn_t>(GetProcAddress(dll, "scs_input_init"));
  auto shutdown = reinterpret_cast<shutdown_fn_t>(GetProcAddress(dll, "scs_input_shutdown"));
  CHECK(init && shutdown);
  if (!init || !shutdown) return 1;

  for (const char* game : {SCS_GAME_ID_ATS, SCS_GAME_ID_EUT2}) {
    scs_input_init_params_v100_t params;
    std::memset(&params, 0, sizeof(params));
    params.common.game_id = game;
    params.common.log = fake_log;
    params.register_device = fake_register;
    CHECK(init(SCS_INPUT_VERSION_1_00, &params) == SCS_RESULT_ok);

    CHECK(g_device.type == SCS_INPUT_DEVICE_TYPE_semantical);
    CHECK(std::strcmp(g_device.name, "roadpilot_semantic_proto") == 0);
    CHECK(g_device.input_count == 3);
    CHECK(std::strcmp(g_inputs[0].name, "aforward") == 0);
    CHECK(std::strcmp(g_inputs[1].name, "abackward") == 0);
    CHECK(std::strcmp(g_inputs[2].name, "steering") == 0);
    g_device.input_active_callback(1, g_device.callback_context);
    CHECK(neutral(run_frame()));

    const Peak throttle = run_sender("throttle 0.2 1 0");
    CHECK(throttle.exit == 0 && throttle.high[0] == 0.2f && throttle.high[1] == 0.0f);
    CHECK(throttle.high[2] == 0.0f && throttle.low[2] == 0.0f);
    CHECK(neutral(run_frame()));

    const Peak brake = run_sender("brake 0.6 1 0");
    CHECK(brake.exit == 0 && brake.high[1] == 0.6f && brake.high[0] == 0.0f);

    const Peak left = run_sender("steering 0.2 1 0");
    CHECK(left.exit == 0 && left.low[2] == -0.2f && left.high[2] == 0.0f);  // game's sign
    const Peak right = run_sender("steering -0.2 1 0");
    CHECK(right.exit == 0 && right.high[2] == 0.2f && right.low[2] == 0.0f);
    CHECK(neutral(run_frame()));

    // Values beyond the limits are refused, not clamped, and nothing is sent.
    for (const char* bad : {"throttle 0.5 1 0", "steering 0.9 1 0", "brake nan 1 0",
                            "throttle 0.1 60 0", "clutch 0.1 1 0"}) {
      const Peak refused = run_sender(bad);
      CHECK(refused.exit == 2 && refused.high[0] == 0.0f && refused.high[2] == 0.0f);
    }

    g_device.input_active_callback(0, g_device.callback_context);
    CHECK(neutral(run_frame()));
    shutdown();
  }

  if (g_failures) {
    std::printf("%d check(s) failed\n", g_failures);
    return 1;
  }
  std::printf("host tests passed\n");
  return 0;
}
