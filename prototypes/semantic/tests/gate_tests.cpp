// The safety rules of the prototype's gate, with injected time. No game, no SDK.
#include <cstdio>

#include "proto_gate.hpp"

using namespace roadpilot;
using proto::ProtoGate;

static int g_failures = 0;
#define CHECK(cond)                                               \
  do {                                                            \
    if (!(cond)) {                                                \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                               \
    }                                                             \
  } while (0)

static void send(ProtoGate& gate, const input::Command& c, std::uint64_t now) {
  const auto m = input::encode_message_v2(c);
  gate.handle_message(m.data(), m.size(), now);
}

static input::Command drive(float throttle, float brake, float steering) {
  input::Command c;
  c.enabled = true;
  c.throttle = throttle;
  c.brake = brake;
  c.steering = steering;
  c.steering_enabled = true;
  return c;
}

static bool neutral(const proto::Output& o) {
  return !o.enabled && o.throttle == 0.0f && o.brake == 0.0f && o.steering == 0.0f;
}

// Disarms, arms and returns the values of a frame shortly after, past the steering ramp.
static proto::Output armed(ProtoGate& gate, const input::Command& c, std::uint64_t start) {
  send(gate, input::Command{}, start);
  proto::Output out;
  for (std::uint64_t t = start + 10; t <= start + 500; t += 20) {
    send(gate, c, t);
    out = gate.poll(t);
  }
  return out;
}

int main() {
  {  // Starts neutral and locked: an armed command alone does nothing.
    ProtoGate gate;
    CHECK(gate.locked());
    CHECK(neutral(gate.poll(0)));
    send(gate, drive(0.2f, 0.0f, 0.2f), 10);
    CHECK(neutral(gate.poll(20)));
  }
  {  // After the explicit neutral message it applies, within the limits.
    ProtoGate gate;
    const auto out = armed(gate, drive(1.0f, 0.0f, 1.0f), 1000);
    CHECK(out.enabled && out.throttle == proto::kMaxThrottle);
    CHECK(out.steering == proto::kMaxSteering);
    ProtoGate both;
    const auto braked = armed(both, drive(0.3f, 1.0f, -1.0f), 1000);
    CHECK(braked.throttle == 0.0f && braked.brake == proto::kMaxBrake);
    CHECK(braked.steering == -proto::kMaxSteering);
  }
  {  // A late command releases and locks; the next command does not re-arm.
    ProtoGate gate;
    CHECK(!neutral(armed(gate, drive(0.2f, 0.0f, 0.0f), 0)));
    CHECK(neutral(gate.poll(700)));
    CHECK(gate.locked());
    send(gate, drive(0.2f, 0.0f, 0.0f), 710);
    CHECK(neutral(gate.poll(720)));
  }
  {  // Also when no frame saw the command go stale.
    ProtoGate gate;
    armed(gate, drive(0.2f, 0.0f, 0.0f), 0);
    send(gate, drive(0.2f, 0.0f, 0.0f), 900);
    CHECK(gate.locked() && neutral(gate.poll(910)));
  }
  {  // A game that paused releases, although the client kept sending.
    ProtoGate gate;
    armed(gate, drive(0.2f, 0.0f, 0.3f), 0);
    for (std::uint64_t t = 500; t <= 2000; t += 50) send(gate, drive(0.2f, 0.0f, 0.3f), t);
    CHECK(neutral(gate.poll(2001)));
    CHECK(gate.locked());
  }
  {  // An invalid message and an explicit lock release at once.
    ProtoGate gate;
    armed(gate, drive(0.2f, 0.0f, 0.0f), 0);
    const std::uint8_t junk[3] = {1, 2, 3};
    gate.handle_message(junk, sizeof(junk), 505);
    CHECK(gate.locked() && neutral(gate.poll(510)));
    armed(gate, drive(0.2f, 0.0f, 0.0f), 520);
    gate.lock();
    CHECK(neutral(gate.poll(1025)));
  }
  if (g_failures) return 1;
  std::printf("gate tests passed\n");
  return 0;
}
