// The prototype's own pipe: never the production plugin's, so RoadPilot cannot reach it.
#pragma once

namespace roadpilot::proto {

#ifndef ROADPILOT_PROTO_PIPE
#define ROADPILOT_PROTO_PIPE "\\\\.\\pipe\\roadpilot-semantic-proto"
#endif
constexpr const char* kPipeName = ROADPILOT_PROTO_PIPE;

}  // namespace roadpilot::proto
