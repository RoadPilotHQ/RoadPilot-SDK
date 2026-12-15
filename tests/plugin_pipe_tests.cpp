// The pipe of the plugins, as the game and a client see it: that it exists once the log says
// "ready", that a taken name is reported instead of hidden, that the generic and the semantical
// plugin live side by side in one process (as in the game) without sharing a pipe, and that a
// lost client or a shutdown leaves both in a safe state. Fake host, test pipes, no game.
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "amtrucks/scssdk_ats.h"
#include "input_protocol.hpp"
#include "scssdk_input.h"

using namespace roadpilot::input;

static int g_failures = 0;
#define CHECK(cond)                                                \
  do {                                                             \
    if (!(cond)) {                                                 \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
      ++g_failures;                                                \
    }                                                              \
  } while (0)

static const char* const kGenericPipe = "\\\\.\\pipe\\roadpilot-input-test";
static const char* const kSemanticPipe = "\\\\.\\pipe\\roadpilot-input-test-v3";

typedef SCSAPI_RESULT_FPTR(init_fn_t)(const scs_u32_t, const scs_input_init_params_t* const);
typedef SCSAPI_VOID_FPTR(shutdown_fn_t)(void);

// One loaded plugin with its own fake host. The SCS callbacks carry no context, so each slot
// has its own functions.
struct Plugin {
  HMODULE dll = nullptr;
  init_fn_t init = nullptr;
  shutdown_fn_t shutdown = nullptr;
  std::string log;
  int registered = 0;
  scs_input_device_t device{};
};
static Plugin g_slot[2];

template <int N>
static SCSAPI_RESULT register_device(const scs_input_device_t* const info) {
  ++g_slot[N].registered;
  g_slot[N].device = *info;
  return SCS_RESULT_ok;
}
template <int N>
static SCSAPI_VOID log_line(const scs_log_type_t, const scs_string_t text) {
  g_slot[N].log += text;
  g_slot[N].log += '\n';
}

static bool load(int n, const char* path) {
  Plugin& p = g_slot[n];
  p.dll = LoadLibraryA(path);
  if (!p.dll) return false;
  p.init = reinterpret_cast<init_fn_t>(GetProcAddress(p.dll, "scs_input_init"));
  p.shutdown = reinterpret_cast<shutdown_fn_t>(GetProcAddress(p.dll, "scs_input_shutdown"));
  return p.init && p.shutdown;
}

template <int N>
static scs_result_t start(const char* game = SCS_GAME_ID_ATS) {
  scs_input_init_params_v100_t params;
  std::memset(&params, 0, sizeof(params));
  params.common.game_name = "Fake";
  params.common.game_id = game;
  params.common.game_version = SCS_MAKE_VERSION(1, 0);
  params.common.log = log_line<N>;
  params.register_device = register_device<N>;
  g_slot[N].log.clear();
  g_slot[N].registered = 0;
  return g_slot[N].init(SCS_INPUT_VERSION_1_00, &params);
}

static bool has(int n, const std::string& text) {
  return g_slot[n].log.find(text) != std::string::npos;
}

static HANDLE open_pipe(const char* name, int tries = 100) {
  for (int i = 0; i < tries; ++i) {
    HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
      DWORD mode = PIPE_READMODE_MESSAGE;
      SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
      return h;
    }
    if (GetLastError() == ERROR_PIPE_BUSY) WaitNamedPipeA(name, 100);
    else std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return INVALID_HANDLE_VALUE;
}

static bool write_all(HANDLE pipe, const void* data, DWORD size) {
  DWORD written = 0;
  return WriteFile(pipe, data, size, &written, nullptr) && written == size;
}

// Asks the plugin for its status; true if it answered.
static bool answers(HANDLE pipe) {
  const auto query = encode_status_query();
  if (!write_all(pipe, query.data(), static_cast<DWORD>(query.size()))) return false;
  std::uint8_t reply[64] = {};
  DWORD got = 0;
  return ReadFile(pipe, reply, sizeof(reply), &got, nullptr) && got == kStatusSize;
}

// Sends a disarmed v2-layout message with the given version byte (no values: nothing to apply).
static bool send_disarm(HANDLE pipe, std::uint8_t version) {
  Command off;  // enabled = false
  auto m = encode_message_v2(off);
  m[4] = version;
  return write_all(pipe, m.data(), static_cast<DWORD>(m.size()));
}

// Whether a client can open the pipe right now; closes it again at once.
static bool exists(const char* name) {
  HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
  if (h != INVALID_HANDLE_VALUE) {
    CloseHandle(h);
    return true;
  }
  return GetLastError() == ERROR_PIPE_BUSY;
}

static void wait_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// One game frame: the plugin writes its pending log lines on the game thread, in the frame.
static void frame(int n) {
  scs_u32_t flags = SCS_INPUT_EVENT_CALLBACK_FLAG_first_in_frame;
  for (int guard = 0; guard < 10; ++guard) {
    scs_input_event_t ev;
    std::memset(&ev, 0, sizeof(ev));
    ev.input_index = 99;
    const scs_result_t r =
        g_slot[n].device.input_event_callback(&ev, flags, g_slot[n].device.callback_context);
    flags = 0;
    if (r == SCS_RESULT_not_found) return;
  }
}

static bool wait_log(int n, const char* text, int max_ms = 3000) {
  for (int waited = 0; waited < max_ms; waited += 10) {
    frame(n);
    if (has(n, text)) return true;
    wait_ms(10);
  }
  return has(n, text);
}

// The pipe exists as soon as the plugin says it is ready, and the log names it.
static void check_pipe_exists_when_ready() {
  CHECK(start<1>() == SCS_RESULT_ok);
  CHECK(has(1, "TEST BUILD"));  // a test DLL says so: it must never be installed in a game
  CHECK(has(1, "listening on \\\\.\\pipe\\roadpilot-input-test-v3"));
  CHECK(has(1, "ready, waiting for pipe client"));
  CHECK(exists(kSemanticPipe));  // no waiting: the log line came after the pipe was made
  g_slot[1].shutdown();
  CHECK(!exists(kSemanticPipe));
}

// A pipe name that is taken: the plugin must not claim to be ready, must say why, and must
// serve as soon as the name is free.
static void check_name_taken() {
  HANDLE squatter = CreateNamedPipeA(kSemanticPipe, PIPE_ACCESS_DUPLEX,
                                     PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 1, 256,
                                     256, 0, nullptr);
  CHECK(squatter != INVALID_HANDLE_VALUE);
  CHECK(start<1>() == SCS_RESULT_ok);  // stays loaded: the game must not lose the plugin
  CHECK(has(1, "cannot create pipe \\\\.\\pipe\\roadpilot-input-test-v3"));
  CHECK(has(1, "windows error"));
  CHECK(!has(1, "ready, waiting for pipe client"));
  CloseHandle(squatter);
  // The thread retries; once the name is free a client can connect.
  HANDLE client = open_pipe(kSemanticPipe, 200);
  CHECK(client != INVALID_HANDLE_VALUE);
  if (client != INVALID_HANDLE_VALUE) {
    CHECK(answers(client));
    CloseHandle(client);
  }
  g_slot[1].shutdown();
}

// Both plugins in one process, as in the game: own pipe, own protocol, own state.
static void check_both_plugins() {
  CHECK(start<0>() == SCS_RESULT_ok);
  CHECK(start<1>() == SCS_RESULT_ok);
  CHECK(has(0, "generic device registered") && !has(0, "semantical device registered"));
  CHECK(has(1, "semantical device registered") && !has(1, "generic device registered"));
  CHECK(has(0, "listening on \\\\.\\pipe\\roadpilot-input-test\n"));
  CHECK(has(1, "listening on \\\\.\\pipe\\roadpilot-input-test-v3\n"));
  CHECK(g_slot[0].device.type == SCS_INPUT_DEVICE_TYPE_generic);
  CHECK(g_slot[1].device.type == SCS_INPUT_DEVICE_TYPE_semantical);
  CHECK(std::strcmp(g_slot[0].device.name, g_slot[1].device.name) != 0);
  CHECK(g_slot[0].device.callback_context != g_slot[1].device.callback_context);

  HANDLE generic = open_pipe(kGenericPipe);
  HANDLE semantic = open_pipe(kSemanticPipe);
  CHECK(generic != INVALID_HANDLE_VALUE && semantic != INVALID_HANDLE_VALUE);
  if (generic == INVALID_HANDLE_VALUE || semantic == INVALID_HANDLE_VALUE) {
    if (generic != INVALID_HANDLE_VALUE) CloseHandle(generic);
    if (semantic != INVALID_HANDLE_VALUE) CloseHandle(semantic);
    g_slot[0].shutdown();
    g_slot[1].shutdown();
    return;
  }
  CHECK(wait_log(0, "pipe client connected") && wait_log(1, "pipe client connected"));
  CHECK(answers(generic) && answers(semantic));

  // Protocol version 3 is accepted on the semantical pipe ...
  CHECK(send_disarm(semantic, static_cast<std::uint8_t>(kProtocolVersionSemantic)));
  CHECK(answers(semantic));
  frame(1);
  CHECK(!has(1, "invalid message"));
  // ... and is invalid on the generic one, which then drops the client: no plugin takes the
  // other's steering.
  CHECK(send_disarm(generic, static_cast<std::uint8_t>(kProtocolVersionSemantic)));
  CHECK(wait_log(0, "invalid message, input disarmed"));
  CHECK(!has(1, "invalid message"));
  CloseHandle(generic);

  // A client that goes away disarms its plugin and leaves the other alone.
  CloseHandle(semantic);
  CHECK(wait_log(1, "pipe client disconnected, input disarmed"));
  CHECK(!has(1, "invalid message"));

  // The pipe serves again after the loss.
  HANDLE again = open_pipe(kSemanticPipe);
  CHECK(again != INVALID_HANDLE_VALUE);
  if (again != INVALID_HANDLE_VALUE) {
    CHECK(answers(again));
    CloseHandle(again);
  }

  // Shutting one down takes only its pipe with it; the thread is joined, so a new start can
  // use the name at once.
  g_slot[1].shutdown();
  CHECK(!exists(kSemanticPipe));
  CHECK(exists(kGenericPipe));
  CHECK(start<1>() == SCS_RESULT_ok);
  CHECK(has(1, "listening on"));
  CHECK(exists(kSemanticPipe));
  g_slot[1].shutdown();
  g_slot[0].shutdown();
  CHECK(!exists(kGenericPipe));
  g_slot[0].shutdown();  // a second shutdown is harmless
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (!load(0, ROADPILOT_GENERIC_PLUGIN_PATH) || !load(1, ROADPILOT_SEMANTIC_PLUGIN_PATH)) {
    std::printf("FAIL: cannot load the test plugins\n");
    return 1;
  }
  check_pipe_exists_when_ready();
  check_name_taken();
  check_both_plugins();
  if (g_failures) {
    std::printf("%d check(s) failed\n", g_failures);
    return 1;
  }
  std::printf("plugin pipe tests passed\n");
  return 0;
}
