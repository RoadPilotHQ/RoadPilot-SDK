// RoadPilot input pipe protocol v1 and v2 - platform independent, no SCS SDK dependency.
// See docs/PROTOCOL.md.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace roadpilot::input {

constexpr std::uint32_t kMagic = 0x4E495052u;  // bytes 'R' 'P' 'I' 'N' on the wire
constexpr std::uint16_t kProtocolVersion = 1;    // throttle + brake (16 bytes)
constexpr std::uint16_t kProtocolVersionV2 = 2;  // adds steering (20 bytes)
// Version 3 has the layout of version 2 for a semantical device, where the steering value is
// the speed of turning the wheel and not its position.
constexpr std::uint16_t kProtocolVersionSemantic = 3;
constexpr std::size_t kMessageSize = 16;         // v1 size
constexpr std::size_t kMessageSizeV2 = 20;
constexpr std::uint8_t kFlagSteeringEnabled = 0x01;  // v2 flags byte (offset 7), bit 0

struct Command {
  bool enabled = false;
  float throttle = 0.0f;  // as received, may be outside 0..1 (clamped by InputState)
  float brake = 0.0f;
  // v2 only. v1 messages decode to steering_enabled = false, steering = 0, so a v1 client
  // can never activate steering.
  float steering = 0.0f;  // as received, may be outside -1..1 (clamped by InputState)
  bool steering_enabled = false;
};

enum class ParseStatus {
  Ok,
  BadSize,
  BadMagic,
  BadVersion,
  BadReserved,  // v1: byte 7 not zero; v2: unknown flag bits set
  BadEnabled,
  NonFinite,
};

const char* to_string(ParseStatus status);

// Status query and reply (docs/PROTOCOL.md, "Status query"). A query only reads: it never
// arms, disarms or refreshes a timeout.
constexpr std::size_t kQuerySize = 8;
constexpr std::size_t kStatusSize = 32;
constexpr std::uint16_t kStatusVersion = 1;
constexpr std::uint8_t kStatusGamePolling = 0x01;
constexpr std::uint8_t kStatusArmed = 0x02;
constexpr std::uint8_t kStatusSteeringActive = 0x04;

struct Status {
  bool game_polling = false;  // the game asked the device for input recently
  bool armed = false;         // the last frame was armed
  bool steering_active = false;
  ParseStatus last_parse = ParseStatus::Ok;  // result of the last command message
  std::uint32_t accepted = 0;                // valid commands since this client connected
  std::uint32_t rejected = 0;                // invalid messages since this client connected
  std::uint32_t frames = 0;                  // game frames since the plugin started
  float steering = 0.0f;                     // values handed to the game in the last frame
  float throttle = 0.0f;
  float brake = 0.0f;
};

// True only for an exact, well formed status query.
bool is_status_query(const std::uint8_t* data, std::size_t size);
std::array<std::uint8_t, kQuerySize> encode_status_query();
std::array<std::uint8_t, kStatusSize> encode_status(const Status& status);

// Validates and decodes one complete message (v1: 16 bytes, v2: 20 bytes). The version
// field must match the size. On anything but Ok, `out` is left in the safe default
// (disabled, all values 0, steering disabled).
ParseStatus parse_message(const std::uint8_t* data, std::size_t size, Command& out);

// The message a plugin variant may parse: version 2 bytes for the generic device, and for the
// semantical one a version 3 message rewritten to them. False if this variant must not accept
// the message: the two read the steering value differently, so neither takes the other's.
bool accept_version(const std::uint8_t* data, std::size_t size, bool semantical,
                    std::array<std::uint8_t, kMessageSizeV2>& out);

// v1 encoding; steering fields of `command` are ignored.
std::array<std::uint8_t, kMessageSize> encode_message(const Command& command);

// v2 encoding including steering and the steering_enabled flag.
std::array<std::uint8_t, kMessageSizeV2> encode_message_v2(const Command& command);

}  // namespace roadpilot::input
