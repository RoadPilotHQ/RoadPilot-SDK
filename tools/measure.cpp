// Measures what the game makes of the semantical inputs: sends a fixed sequence of values to
// the semantical plugin and prints when each step ran. What the game does with them is read
// from a RoadPilot diagnostic recording taken at the same time.
//
// It sends real inputs to the game. Run it only for a planned test.
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "input_protocol.hpp"
#include "pipe_server.hpp"

using namespace roadpilot::input;

namespace {

struct Step {
  float throttle, brake, steering;
  double seconds;
};

// Truck standing, parking brake on, gearbox in neutral.
constexpr Step kPedals[] = {
    {0.1f, 0, 0, 3},  {0, 0, 0, 2}, {0.3f, 0, 0, 3}, {0, 0, 0, 2},
    {0, 0.2f, 0, 3},  {0, 0, 0, 2}, {0, 0.6f, 0, 3}, {0, 0, 0, 2},
};
// Pairs of equal and opposite steps, so that the wheel ends about where it began, whatever a
// value means. Positive is left.
constexpr Step kSteering[] = {
    {0, 0, 0.05f, 2},  {0, 0, 0, 3}, {0, 0, -0.05f, 2}, {0, 0, 0, 3},
    {0, 0, 0.1f, 2},   {0, 0, 0, 3}, {0, 0, -0.1f, 2},  {0, 0, 0, 3},
    {0, 0, 0.2f, 1.5}, {0, 0, 0, 3}, {0, 0, -0.2f, 1.5}, {0, 0, 0, 3},
    {0, 0, 0.4f, 1},   {0, 0, 0, 3}, {0, 0, -0.4f, 1},  {0, 0, 0, 3},
};
// The player keeps the truck rolling slowly: does the wheel return by itself at neutral?
constexpr Step kRolling[] = {
    {0, 0, 0.1f, 1}, {0, 0, 0, 6}, {0, 0, -0.1f, 1}, {0, 0, 0, 6},
};

// The same, stronger and longer, for a truck rolling at a steady speed with NO input of the
// player (neither keyboard nor wheel): steps of 0.2 and 0.4 show how fast the wheel turns while
// rolling, and the neutral stretches whether it returns by itself.
constexpr Step kRollingHandsOff[] = {
    {0, 0, 0.2f, 1.5}, {0, 0, 0, 6}, {0, 0, -0.2f, 1.5}, {0, 0, 0, 6},
    {0, 0, 0.4f, 1},   {0, 0, 0, 6}, {0, 0, -0.4f, 1},   {0, 0, 0, 6},
};

int usage() {
  std::printf(
      "usage: roadpilot-input-measure <pedals|steering|rolling|rolling-hands-off> [delay] [time-scale]\n"
      "  delay: seconds before the first input (default 10)\n"
      "  time-scale: 0.02..1, shortens every step (for tests)\n");
  return 2;
}

bool write(HANDLE pipe, const void* data, DWORD size) {
  DWORD written = 0;
  return WriteFile(pipe, data, size, &written, nullptr) && written == size;
}

bool send(HANDLE pipe, const Command& command) {
  auto message = encode_message_v2(command);
  message[4] = static_cast<std::uint8_t>(kProtocolVersionSemantic);
  return write(pipe, message.data(), static_cast<DWORD>(message.size()));
}

// Whether the game polled the plugin just now.
bool polling(HANDLE pipe) {
  const auto query = encode_status_query();
  if (!write(pipe, query.data(), static_cast<DWORD>(query.size()))) return false;
  std::uint8_t reply[64] = {};
  DWORD got = 0;
  return ReadFile(pipe, reply, sizeof(reply), &got, nullptr) && got == kStatusSize &&
         (reply[6] & kStatusGamePolling) != 0;
}

long long unix_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

template <std::size_t N>
int run(HANDLE pipe, const Step (&steps)[N], double delay, double scale) {
  Command disarm;  // enabled = false
  std::printf("first input in %.0f s; put the game in front. Ctrl+C aborts.\n", delay);
  std::this_thread::sleep_for(std::chrono::duration<double>(delay));
  if (!send(pipe, disarm) || !polling(pipe)) {
    std::printf("nothing sent: the game does not poll the plugin (paused or in a menu)\n");
    return 1;
  }
  int failed = 0;
  for (std::size_t i = 0; i < N && !failed; ++i) {
    const Step& s = steps[i];
    Command c;
    c.enabled = true;
    c.throttle = s.throttle;
    c.brake = s.brake;
    c.steering = s.steering;
    c.steering_enabled = true;
    std::printf("%lld step %zu: throttle %.2f brake %.2f steering %+.2f\n", unix_ms(), i + 1,
                s.throttle, s.brake, s.steering);
    const auto end = std::chrono::steady_clock::now() +
                     std::chrono::duration<double>(s.seconds * scale);
    auto check = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (std::chrono::steady_clock::now() < end && !failed) {
      if (!send(pipe, c)) failed = 1;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      if (std::chrono::steady_clock::now() < check) continue;
      check += std::chrono::milliseconds(500);
      if (!polling(pipe)) failed = 1;
    }
  }
  send(pipe, disarm);
  std::printf(failed ? "stopped early (game paused or pipe lost), disarmed\n"
                     : "done, disarmed\n");
  return failed;
}

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 2 || argc > 4) return usage();
  const double delay = argc > 2 ? std::atof(argv[2]) : 10.0;
  const double scale = argc > 3 ? std::atof(argv[3]) : 1.0;
  const bool pedals = std::strcmp(argv[1], "pedals") == 0;
  const bool steering = std::strcmp(argv[1], "steering") == 0;
  const bool rolling = std::strcmp(argv[1], "rolling") == 0;
  const bool hands_off = std::strcmp(argv[1], "rolling-hands-off") == 0;
  if (!(pedals || steering || rolling || hands_off) || !(delay >= 0.0 && delay <= 60.0) ||
      !(scale >= 0.02 && scale <= 1.0)) {
    return usage();
  }
  const HANDLE pipe = CreateFileA(kDefaultPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
  if (pipe == INVALID_HANDLE_VALUE) {
    std::printf(
        "cannot open %s (windows error %lu): is the game running with roadpilot-input-semantic.dll?\n"
        "  The game log must contain \"listening on %s\". If it names another pipe or says\n"
        "  \"TEST BUILD\", a test DLL (build\\test-plugin) was installed: use build\\Release.\n",
        kDefaultPipeName, static_cast<unsigned long>(GetLastError()), kDefaultPipeName);
    return 1;
  }
  DWORD mode = PIPE_READMODE_MESSAGE;
  SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
  const int result = pedals     ? run(pipe, kPedals, delay, scale)
                     : steering ? run(pipe, kSteering, delay, scale)
                     : hands_off ? run(pipe, kRollingHandsOff, delay, scale)
                                 : run(pipe, kRolling, delay, scale);
  CloseHandle(pipe);
  return result;
}
