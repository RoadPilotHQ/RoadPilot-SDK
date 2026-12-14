cmake_minimum_required(VERSION 3.24)
project(roadpilot_semantic_proto LANGUAGES CXX)

# A project of its own, not part of the production build. It compiles the production wire
# protocol, state and pipe sources unchanged.

if(NOT WIN32 OR CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR "The semantic prototype targets Windows x64.")
endif()

if(NOT DEFINED SCS_SDK_ROOT)
  set(SCS_SDK_ROOT "$ENV{SCS_SDK_ROOT}")
endif()
if(NOT EXISTS "${SCS_SDK_ROOT}/include/scssdk_input.h")
  message(FATAL_ERROR "Set SCS_SDK_ROOT to the extracted SCS SDK 1.16.")
endif()
set(_scs_includes "${SCS_SDK_ROOT}/include" "${SCS_SDK_ROOT}/include/eurotrucks2" "${SCS_SDK_ROOT}/include/amtrucks")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_options(/W4 /permissive- /utf-8)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX)

set(_src "${CMAKE_CURRENT_SOURCE_DIR}/../../src")
add_library(proto_core STATIC proto_gate.cpp "${_src}/input_protocol.cpp" "${_src}/input_state.cpp")
target_include_directories(proto_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${_src}")

# The pipe of the test builds: tests never reach a plugin inside a running game.
set(_test_pipe ROADPILOT_PROTO_PIPE="\\\\\\\\.\\\\pipe\\\\roadpilot-semantic-proto-test")

function(add_plugin target directory)
  add_library(${target} SHARED plugin.cpp "${_src}/pipe_server.cpp" roadpilot_semantic_proto.def)
  target_include_directories(${target} PRIVATE ${_scs_includes})
  target_link_libraries(${target} PRIVATE proto_core)
  set_target_properties(${target} PROPERTIES OUTPUT_NAME "roadpilot-semantic-proto"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${directory}"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${directory}")
endfunction()

add_plugin(proto_plugin out)
add_executable(roadpilot-semantic-send send.cpp)
target_link_libraries(roadpilot-semantic-send PRIVATE proto_core)
set_target_properties(roadpilot-semantic-send PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/out")

enable_testing()
add_plugin(proto_plugin_test test)
target_compile_definitions(proto_plugin_test PRIVATE ${_test_pipe})
add_executable(proto_send_test send.cpp)
target_link_libraries(proto_send_test PRIVATE proto_core)
target_compile_definitions(proto_send_test PRIVATE ${_test_pipe})

add_executable(proto_gate_tests tests/gate_tests.cpp)
target_link_libraries(proto_gate_tests PRIVATE proto_core)
add_test(NAME gate_tests COMMAND proto_gate_tests)

add_executable(proto_host_tests tests/host_tests.cpp)
target_include_directories(proto_host_tests PRIVATE ${_scs_includes})
target_link_libraries(proto_host_tests PRIVATE proto_core)
target_compile_definitions(proto_host_tests PRIVATE ${_test_pipe}
  PROTO_PLUGIN_PATH="$<TARGET_FILE:proto_plugin_test>"
  PROTO_SEND_PATH="$<TARGET_FILE:proto_send_test>")
add_dependencies(proto_host_tests proto_plugin_test proto_send_test)
add_test(NAME host_tests COMMAND proto_host_tests)
set_tests_properties(host_tests PROPERTIES TIMEOUT 60)
