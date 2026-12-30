# Windows x64 (MSVC) build of the host tools, services and native tests.
# macOS and Linux build with the Makefile; the source and target lists here
# follow mk/native.mk.
#
#   cmake -S . -B build/windows -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build/windows
#   ctest --test-dir build/windows --output-on-failure
cmake_minimum_required(VERSION 3.24)
project(reb_native LANGUAGES C CXX)

if(NOT WIN32)
  message(FATAL_ERROR "CMake builds the Windows tools only; use make on this system")
endif()
if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "An x64 MSVC toolchain is required (run from vcvars64.bat)")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# zlib: the one third-party dependency (the decoder). Built from source.
include(FetchContent)
set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
FetchContent_Declare(zlib
  URL https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz
  URL_HASH SHA256=9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(zlib)

set(OVERLAY ${PROJECT_SOURCE_DIR}/browser/integration/brave/overlay)
set(COMPONENT ${OVERLAY}/components/reverse_engineering_browser)
set(BIN ${PROJECT_BINARY_DIR}/bin)

add_library(reb_win_compat STATIC compat/windows/posix.cpp compat/windows/sockets.cpp)
target_include_directories(reb_win_compat PUBLIC compat/windows/include)
target_link_libraries(reb_win_compat PUBLIC ws2_32 advapi32 bcrypt)

add_library(reb_flags INTERFACE)
target_include_directories(reb_flags INTERFACE ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(reb_flags INTERFACE
  REB_WIN_COMPAT _CRT_DECLARE_NONSTDC_NAMES=0 _CRT_SECURE_NO_WARNINGS NOMINMAX)
target_compile_options(reb_flags INTERFACE /W3 /utf-8 /permissive- /Zc:__cplusplus /bigobj)
target_link_libraries(reb_flags INTERFACE reb_win_compat)
target_link_libraries(reb_win_compat PRIVATE $<BUILD_INTERFACE:reb_warnings>)
add_library(reb_warnings INTERFACE)
target_compile_definitions(reb_warnings INTERFACE
  _CRT_DECLARE_NONSTDC_NAMES=0 _CRT_SECURE_NO_WARNINGS)
target_compile_options(reb_warnings INTERFACE /W3 /utf-8 /permissive- /Zc:__cplusplus)

function(reb_overlay target)
  target_include_directories(${target} PRIVATE ${OVERLAY})
endfunction()

# -- Libraries shared by several programs --------------------------------------

add_library(reb_capture STATIC src/capture/event.cpp src/capture/vm_dispatch.cpp
  src/capture/vm_finding.cpp)
add_library(reb_transport STATIC src/transport/local_ipc.cpp)
add_library(reb_artifact STATIC src/evidence/artifact.cpp src/evidence/artifact_manifest.cpp
  src/evidence/artifact_store.cpp src/evidence/artifact_stream.cpp)
add_library(reb_evidence STATIC src/evidence/event_broker.cpp src/evidence/origin_trace.cpp
  src/evidence/request_signal_profile.cpp)
add_library(reb_recording STATIC src/recording/recording_format.cpp src/recording/recorder.cpp
  src/recording/recorder_drain.cpp src/recording/recorder_files.cpp
  src/recording/recorder_ipc.cpp src/recording/recording_verify.cpp
  src/recording/recording_inputs.cpp)
add_library(reb_decoder_lib STATIC src/analysis/decoder.cpp src/analysis/decoder_codecs.cpp
  src/analysis/decoder_inspect.cpp src/analysis/decoder_json.cpp src/analysis/decoder_jwt.cpp
  src/analysis/decoder_sha2.cpp)
add_library(reb_vm STATIC src/analysis/native_vm_recorder.cpp src/analysis/owned_vm_fixture.cpp
  src/analysis/owned_vm_guest_sampler.cpp)
foreach(library reb_capture reb_transport reb_artifact reb_evidence reb_recording
    reb_decoder_lib reb_vm)
  target_link_libraries(${library} PUBLIC reb_flags)
endforeach()
reb_overlay(reb_recording)
target_include_directories(reb_decoder_lib PRIVATE ${zlib_SOURCE_DIR} ${zlib_BINARY_DIR})
target_link_libraries(reb_decoder_lib PUBLIC zlibstatic)
target_link_libraries(reb_evidence PUBLIC reb_capture)

# Overlay sources the host tools compile (mk/native.mk).
add_library(reb_overlay_host STATIC
  ${COMPONENT}/common/native_console_messages.cc
  ${COMPONENT}/common/native_probe_queue.cc
  ${COMPONENT}/common/native_worker_source.cc
  ${COMPONENT}/common/native_worker_observation.cc
  ${COMPONENT}/common/native_worker_transfer.cc
  ${COMPONENT}/browser/native_worker_authority.cc
  ${COMPONENT}/browser/native_worker_transfer_gate.cc
  ${COMPONENT}/common/native_console_io.cc
  ${COMPONENT}/browser/native_proxy_policy.cc)
reb_overlay(reb_overlay_host)
target_link_libraries(reb_overlay_host PUBLIC reb_flags)

function(reb_executable name directory)
  add_executable(${name} ${ARGN} compat/windows/init.cpp compat/windows/utf8.manifest)
  target_link_libraries(${name} PRIVATE reb_flags)
  target_link_options(${name} PRIVATE /STACK:8388608)
  set_target_properties(${name} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${directory}
    RUNTIME_OUTPUT_DIRECTORY_RELEASE ${directory}
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${directory}
    RUNTIME_OUTPUT_DIRECTORY_DEBUG ${directory})
endfunction()

# -- Programs (APP_BINARIES) ---------------------------------------------------

reb_executable(reb-native-vm-fixture ${BIN} apps/reb-native-vm-fixture/main.cpp
  apps/reb-native-vm-fixture/dispatch_events.cpp)
target_link_libraries(reb-native-vm-fixture PRIVATE reb_vm reb_capture)

reb_executable(reb-event-demo ${BIN} apps/reb-event-demo/main.cpp
  apps/reb-event-demo/native_queue_checks.cpp apps/reb-event-demo/worker_observation_checks.cpp
  apps/reb-event-demo/worker_source_checks.cpp apps/reb-event-demo/worker_transfer_checks.cpp)
reb_overlay(reb-event-demo)
target_link_libraries(reb-event-demo PRIVATE reb_capture reb_overlay_host)

reb_executable(reb-event-producer ${BIN} apps/reb-event-producer/main.cpp)
target_link_libraries(reb-event-producer PRIVATE reb_capture reb_transport)

reb_executable(reb-event-broker ${BIN} services/event-broker/main.cpp)
target_link_libraries(reb-event-broker PRIVATE reb_evidence reb_capture reb_transport)

reb_executable(reb-artifact-producer ${BIN} apps/reb-artifact-producer/main.cpp)
target_link_libraries(reb-artifact-producer PRIVATE reb_artifact reb_transport)

reb_executable(reb-artifact-receiver ${BIN} services/artifact-receiver/main.cpp)
target_link_libraries(reb-artifact-receiver PRIVATE reb_artifact reb_transport)

reb_executable(reb-recorder ${BIN} services/recorder/main.cpp)
reb_overlay(reb-recorder)
target_link_libraries(reb-recorder PRIVATE reb_recording reb_transport)

reb_executable(reb-recording-verify ${BIN} apps/reb-recording-verify/main.cpp
  src/recording/recording_verify.cpp src/recording/recording_inputs.cpp
  src/recording/recording_format.cpp)
reb_overlay(reb-recording-verify)

reb_executable(reb-decoder ${BIN} apps/reb-decoder/main.cpp)
target_link_libraries(reb-decoder PRIVATE reb_decoder_lib)

reb_executable(reb-console ${BIN} apps/native-console/main.cpp)
reb_overlay(reb-console)
target_link_libraries(reb-console PRIVATE reb_overlay_host)

# -- Tests (NATIVE_TEST_BINARIES and the host checks) --------------------------

enable_testing()

function(reb_test name)
  reb_executable(${name} ${BIN}/tests ${ARGN})
  # Tests read protocol vectors by paths relative to the repository root.
  add_test(NAME ${name} COMMAND ${name} WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  set_tests_properties(${name} PROPERTIES TIMEOUT 900)
endfunction()

reb_test(recording-ring-test tests/recording_ring_test.cpp)
reb_overlay(recording-ring-test)

foreach(name transport verify hardening)
  reb_test(recording-${name}-test tests/recording_${name}_test.cpp)
  reb_overlay(recording-${name}-test)
  target_link_libraries(recording-${name}-test PRIVATE reb_recording reb_transport)
endforeach()
add_dependencies(recording-transport-test reb-recorder reb-recording-verify)
add_dependencies(recording-verify-test reb-recording-verify)
add_dependencies(recording-hardening-test reb-recorder)
# These start the recorder and time its answers, so they run alone.
set_tests_properties(recording-transport-test recording-hardening-test recording-verify-test
  PROPERTIES RUN_SERIAL TRUE)

reb_test(artifact-test tests/artifact_test.cpp)
target_link_libraries(artifact-test PRIVATE reb_artifact)
reb_test(event-test tests/event_test.cpp)
target_link_libraries(event-test PRIVATE reb_capture)
reb_test(event-broker-test tests/event_broker_test.cpp)
target_link_libraries(event-broker-test PRIVATE reb_evidence reb_capture)
reb_test(vm-dispatch-test tests/vm_dispatch_test.cpp)
target_link_libraries(vm-dispatch-test PRIVATE reb_capture)
reb_test(owned-register-sampler-test tests/owned_vm_guest_sampler_test.cpp)
target_link_libraries(owned-register-sampler-test PRIVATE reb_vm)
reb_test(page-guest-sampler-test tests/page_guest_sampler_test.cpp)
reb_overlay(page-guest-sampler-test)
reb_test(native-wasm-guest-test tests/native_wasm_guest_test.cpp)
reb_overlay(native-wasm-guest-test)
target_include_directories(native-wasm-guest-test PRIVATE tools/native-test-support)

reb_test(js-dispatch-test tests/js_dispatch_test.cpp)
reb_test(js-invocation-test tests/js_invocation_test.cpp)
reb_test(network-scope-test tests/network_scope_test.cpp)
foreach(name js-dispatch-test js-invocation-test network-scope-test)
  reb_overlay(${name})
  target_link_libraries(${name} PRIVATE reb_capture)
endforeach()

reb_test(network-request-test tests/network_request_test.cpp
  tests/network_request_test_bodies.cpp tests/network_request_test_headers.cpp
  tests/network_request_test_responses.cpp)
reb_overlay(network-request-test)
target_link_libraries(network-request-test PRIVATE reb_capture reb_artifact)

reb_test(tab-link-test tests/tab_link_test.cpp)
reb_test(websocket-test tests/websocket_test.cpp)
reb_test(request-stack-test tests/request_stack_test.cpp)
reb_test(debugger-observation-test tests/debugger_observation_test.cpp)
foreach(name tab-link-test websocket-test request-stack-test debugger-observation-test)
  reb_overlay(${name})
  target_link_libraries(${name} PRIVATE reb_evidence reb_capture)
endforeach()
target_link_libraries(request-stack-test PRIVATE reb_artifact)

reb_test(debugger-pause-wire-test tests/debugger_pause_wire_test.cpp)
reb_overlay(debugger-pause-wire-test)

reb_test(check-native-console-document-start tools/check-native-console-document-start.cpp)
reb_test(check-native-console-turn tools/check-native-console-turn.cpp)
reb_test(check-native-proxy-policy tools/check-native-proxy-policy.cpp)
target_link_libraries(check-native-proxy-policy PRIVATE reb_overlay_host)
reb_test(check-owned-vm-fixture tools/check-owned-vm-fixture.cpp)
target_link_libraries(check-owned-vm-fixture PRIVATE reb_vm)
foreach(name check-native-console-document-start check-native-console-turn
    check-native-proxy-policy)
  reb_overlay(${name})
endforeach()

# Test-only programs the cross-language checks run.
foreach(golden wasm-dispatch wasm-guest js-dispatch)
  if(EXISTS ${PROJECT_SOURCE_DIR}/tools/native-${golden}-golden.cc)
    reb_executable(reb-native-${golden}-golden ${BIN}/tools tools/native-${golden}-golden.cc)
    reb_overlay(reb-native-${golden}-golden)
    target_link_libraries(reb-native-${golden}-golden PRIVATE reb_capture)
  endif()
endforeach()
