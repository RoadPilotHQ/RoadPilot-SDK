# Semantical input device

`roadpilot-input-semantic.dll` is the input plugin registered as a **semantical** device: its
inputs feed the game mixes of the same name, so the game needs no controller selection, no
binding and no pedal calibration. It is built from the same source as the generic
`roadpilot-input.dll`, with the same state machine, timeouts and fail-safe rules.

## The interface (SCS SDK 1.16)

A semantical device registers like a generic one with `type =
SCS_INPUT_DEVICE_TYPE_semantical`. It is polled as soon as the plugin is loaded. Only mixes
whose expression in `controls.sii` contains `semantical.<name>?0` take such an input:

```
mix steering  `dsteering - <joystick j_steer, with deadzone and curve> - semantical.steering?0`
mix aforward  `<joystick j_throttle, with calibration> + semantical.aforward?0`
mix abackward `<joystick j_brake, with calibration> + semantical.abackward?0`
```

Read from these lines: the pedals bypass the joystick calibration, and the values are **added**
to keyboard and wheel.

## Verification status

| What | ATS | ETS2 |
| --- | --- | --- |
| Throttle reaches the game | tested in game | not verified |
| Brake reaches the game | tested in game | not verified |
| Steering value turns the wheel left and right | tested in game | not verified |
| Neutral, and release at the end of a run | tested in game | not verified |
| What a steering value means (rate or digital, how fast) | measured standing: proportional, 20 deg/s per unit | not verified |
| Wheel behaviour while rolling | not verified | not verified |
| Works on a new profile with default controls | **not confirmed** | not verified |

"Tested in game" means the developer's own test on a standing truck with the predecessor of
this plugin, a prototype with the same three inputs. This build itself has only run against the
fake host of the tests.

## What the steering value means

It is **not a wheel position**. Measured in ATS on 2026-12-15 (truck standing, steps of +/-0.05,
0.1, 0.2 and 0.4, each followed by 0; evaluated with RoadPilot's `tools/drive-analysis`):

- The value is a **turning speed, proportional to the value**: 20 degrees per second per unit
  (17.8 to 21.0 over the steps), about 8 degrees per second at 0.4. It is not a held key.
- Positive turns the wheel in the direction of a rising `wheelSteeringRot`; negative the other
  way, equally fast.
- The wheel starts after 0.04 to 0.14 s, stops within 0.5 degrees of a 0, and then **stays**: no
  drift, no centring while standing.
- The telemetry's `steeringInput` shows only the sign (+/-1), not the magnitude. A client must
  regulate on the wheel angle (`wheelSteeringRot` x 360).
- Not measured: values above 0.4, a rolling truck, ETS2.

A client must therefore regulate the measured wheel angle and must not expect the wheel to
return to centre at zero.

This is why the two plugins have different pipes and protocol versions
([PROTOCOL.md](../PROTOCOL.md)): a steering value meant as a position must never reach a game
that reads it as a speed.

## What differs from the generic device

- At release, disarm, disconnect or timeout the values go to 0. For steering that stops the
  turning; **the wheel keeps its angle**.
- The player's wheel and keyboard are not replaced, the values add up.
- At plugin shutdown the game stops polling, so no further zero can be sent. What it keeps of a
  last value after unloading a plugin is unknown.

## Measuring

`roadpilot-input-measure.exe` sends a fixed sequence to the semantical plugin. It **sends real
inputs to the game**; run it only for a planned test, and record it with RoadPilot's diagnostic
recorder (read only), which holds steering input, effective steering, wheel angle and speed.

| Run | Truck | Sends |
| --- | --- | --- |
| `roadpilot-input-measure pedals` | standing, parking brake on, neutral gear | throttle 0.1, 0.3; brake 0.2, 0.6 |
| `roadpilot-input-measure steering` | standing as above | pairs of +/-0.05, 0.1, 0.2, 0.4 with pauses |
| `roadpilot-input-measure rolling` | you keep it rolling slowly on free ground | +/-0.1 for 1 s, 6 s neutral |
| `roadpilot-input-measure rolling-hands-off` | rolling at a steady speed, **no keyboard or wheel input at all** | +/-0.2 for 1.5 s, +/-0.4 for 1 s, 6 s neutral between |

The first input follows after 10 s (second argument changes it). The run stops and disarms when
the game stops polling. Ctrl+C aborts; the plugin then releases.
