# SCS semantic input prototype

Question: can the SCS SDK's semantical input device replace the generic device of
`roadpilot-input.dll`, so that ATS and ETS2 need no controller selection, binding or pedal
calibration?

**Status: prototype built and tested against a fake host only. Nothing here has been installed
or run in ATS or ETS2.**

## The interface (SCS SDK 1.16)

From `include/scssdk_input_device.h`, `scssdk_input_event.h`, `scssdk_input.h` and
`examples/input_semantical`.

| Item | Definition |
| --- | --- |
| Entry points | `scs_input_init(version, params)`, `scs_input_shutdown()`; API version 1.00 |
| Registration | `register_device(const scs_input_device_t*)`, only during init |
| Device | `name`, `display_name`, `type` = `SCS_INPUT_DEVICE_TYPE_semantical`, `input_count`, `inputs`, `callback_context`, optional `input_active_callback`, required `input_event_callback` |
| Input | `name`, `display_name`, `value_type` (`bool` or `float` only) |
| Polling | each frame, on the game's main thread, the event callback is called until it returns `SCS_RESULT_not_found`; flags mark the first call of a frame and after activation |
| Event | `input_index` and `value_bool` or `value_float` |

A semantical input feeds the game mix **of the same name**. There is no binding UI. Only some
mixes support it: those whose expression in a fresh `controls.sii` contains
`semantical.<name>?0`.

The header does **not** say what range or meaning a value has; it is whatever the mix means.

### The three mixes (an ATS profile on the developer PC)

```
mix steering  `dsteering - <joystick j_steer, with deadzone and curve> - semantical.steering?0`
mix aforward  `<joystick j_throttle, with calibration> + semantical.aforward?0`
mix abackward `<joystick j_brake, with calibration> + semantical.abackward?0`
```

`dsteering` is the keyboard (`dsteerleft - dsteerright`).

Consequences, read from these lines and not tested in the game:

- The pedals bypass the joystick calibration (`c_jzthrottle` and so on), so the pedal fix that
  the generic device needs would not apply.
- The values are **added** to keyboard and wheel; they do not take their place.

## The previous attempt

RoadPilot-SDK commit `35f7fa0` registered the production plugin as a semantical device with
inputs `aforward`, `abackward` and `steering` (negated). The game polled it without any setup.
Commit `904fed5` returned to a generic device: "the semantical steering input turned the wheel
as long as the value was not zero and left it in place at zero, so it could not be centred".

Not recorded: the pedals, the values sent, whether the truck was standing or rolling, the
game's control mode, and whether the turning speed depended on the value.

## What the steering value means

| Hypothesis | Meaning of the value | Could RoadPilot steer with it? |
| --- | --- | --- |
| A. Angle | wheel position, `0` = centre | yes, directly |
| B. Velocity | turning speed of the wheel, proportional to the value | yes: close a loop over the measured wheel angle |
| C. Digital | like a held key: the sign counts, the size hardly or not at all | only by pulsing; likely coarse |

**Evidence so far.** The previous observation contradicts A, at least for the situation it was
made in. It does not separate B from C. Two facts make C plausible without proving it: the value
enters the same mix as the keyboard keys, and the telemetry documentation says
`truck.effective.steering` "accounts for interpolation speeds and simulated counterforces for
digital inputs". ATS also has auto-centring on (`g_steer_autocenter 1`); if that acts only while
rolling, a standing truck would keep the wheel where it is, as observed.

**Can the measured wheel angle close the loop?** Telemetry delivers the wheel angle, so under B a
controller is possible in principle. Its quality depends on things that are not measured: how
speed depends on the value, delay, and what the game's auto-centring adds while rolling. No
controller is implemented, and none should be before the test below.

## The prototype

`prototypes/semantic/`, a CMake project of its own. It compiles the production
`input_protocol`, `input_state` and `pipe_server` sources unchanged; no production file is
changed.

| | Prototype | Production |
| --- | --- | --- |
| DLL | `roadpilot-semantic-proto.dll` | `roadpilot-input.dll` |
| Device | `roadpilot_semantic_proto` (semantical) | `roadpilot_input` (generic) |
| Pipe | `\\.\pipe\roadpilot-semantic-proto` | `\\.\pipe\roadpilot-input-v1` |
| Log prefix | `[roadpilot-semantic-proto]` | `[roadpilot-input]` |

The RoadPilot application writes only to the production pipe and cannot drive the prototype.

### Inputs and protocol

Message format: protocol v2 of [PROTOCOL.md](../PROTOCOL.md), status query included.

| Input | Protocol value | Limit | Handed to the game |
| --- | --- | --- | --- |
| `aforward` | `throttle` | 0 to 0.3 | as is |
| `abackward` | `brake` | 0 to 0.6; brake wins over throttle | as is |
| `steering` | `steering`, positive = left | -0.5 to 0.5, grows at most 2 per second | negated, as the mix subtracts it |

### Safety behaviour

- A semantical device is polled as soon as the plugin is loaded. It therefore starts **locked**
  and reports zeros until a client sends an explicit disarm (neutral) message and then armed
  commands.
- It locks again, and reports zeros, on: a command older than 150 ms, a game pause of more than
  500 ms, an invalid message, a client connecting or leaving, and device deactivation. Only a new
  disarm message unlocks.
- All three inputs are reported in every frame, zeros included.
- At plugin shutdown the game stops asking for events, so no further zero can be sent. What the
  game keeps of a last non-zero value after a plugin is unloaded is **unknown**.
- A game that hangs or a plugin that crashes is not covered.

### Test sender

```
roadpilot-semantic-send <steering|throttle|brake> <value> <seconds> [delay]
```

One axis per run. It waits (default 5 s), checks that the game polls the device, holds the value
(at most 10 s), then holds neutral for 2 s and disarms. Values beyond the limits are refused.
It stops if the plugin releases on its own. Ctrl+C ends it; the plugin then releases.

## Build and test

Needs CMake 3.24+, Visual Studio with MSVC x64, SCS SDK 1.16.

```
cd prototypes/semantic
cmake -S . -B build -A x64 -DSCS_SDK_ROOT=C:\path\to\scs_sdk_1_16
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

| Output (below `prototypes/semantic/build/`) | Use |
| --- | --- |
| `out/Release/roadpilot-semantic-proto.dll` | the plugin for the manual test |
| `out/Release/roadpilot-semantic-send.exe` | the test sender |
| `test/Release/roadpilot-semantic-proto.dll` | test build, own pipe; **do not install** |

`gate_tests` checks the safety rules with injected time. `host_tests` loads the test DLL into a
fake SCS host, for both game ids, and runs the test build of the sender against it. Neither says
anything about the game.

## Later manual test in ATS (standing truck)

Do it only when you choose to. It sends real inputs to the game.

**Preparation**

1. Close ATS and RoadPilot's driving: live output off.
2. Copy `out/Release/roadpilot-semantic-proto.dll` to `<ATS>\bin\win_x64\plugins\`. Leave the
   other files there as they are.
3. Prefer a new game profile with default controls (keyboard and mouse): that is the case that
   matters. If `roadpilot-input.dll` is bound in the profile you use, note it in the results.
4. Start ATS and accept the SDK plugin warning. `game.log.txt` must contain
   `[roadpilot-semantic-proto] ready, locked until a client disarms`.
5. Truck standing on a flat place, engine on, parking brake **on**, gearbox in **neutral**.
   Start RoadPilot's diagnostic recorder (it only reads).

**Pedals** (in a terminal; `10` is the delay to switch to the game)

```
roadpilot-semantic-send throttle 0.1 3 10
roadpilot-semantic-send throttle 0.3 3 10
roadpilot-semantic-send brake 0.2 3 10
roadpilot-semantic-send brake 0.6 3 10
```

Expected if they are positions: the game's pedal values follow the sent values and return to 0.

**Steering**

```
roadpilot-semantic-send steering 0.1 1 10
roadpilot-semantic-send steering 0.1 3 10
roadpilot-semantic-send steering 0.3 1 10
roadpilot-semantic-send steering -0.1 3 10
```

| Observed | Means |
| --- | --- |
| wheel goes to an angle that follows the value and returns at 0 | A, angle |
| wheel keeps turning, about three times faster at 0.3 than at 0.1 | B, velocity |
| wheel keeps turning equally fast at 0.1 and 0.3 | C, digital |

Also note: the direction for a positive value (should be left), what the wheel does in the two
neutral seconds, and whether A and D still steer during a run.

**Release checks**

- Press Ctrl+C during a run: the pedal or wheel input must stop.
- Open the game menu during a run: the sender must report that the plugin released, and nothing
  may resume when the menu closes.

**Afterwards:** close ATS and delete `roadpilot-semantic-proto.dll` from the plugins folder.

## Known limitations and open questions

- Not run in ATS or ETS2. That the game still accepts semantical input for these mixes is taken
  from the old attempt and a profile file.
- Value range and meaning of all three inputs in the game are unconfirmed.
- The steering question (A, B or C) is open; a standing test cannot show the behaviour while
  rolling, where auto-centring acts.
- Control mode and steering settings (sensitivity, auto-centring) may change the behaviour.
- The values add to the player's. A takeover by braking still works through the game, but how
  the sum behaves at the limits is unknown.
- RoadPilot has no support for this device: no pipe, no steering controller, no setup change.
  Its takeover detection would be unaffected, as the device does not exist in Windows.
- A semantical device depends on the game's mix names; a game update can break it.
