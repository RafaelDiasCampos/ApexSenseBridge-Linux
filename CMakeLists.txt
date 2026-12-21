cmake_minimum_required(VERSION 3.20)
project(ApexSenseBridge VERSION 1.1.0 LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "This repository builds the Linux bridge only.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
add_compile_definitions(ASB_RELEASE_LABEL="${PROJECT_VERSION}")
find_package(Threads REQUIRED)
include(GNUInstallDirs)

add_library(asb_core STATIC
    src/core/ApexProfileRestoreGuard.cpp
    src/dualsense/DualSenseFeedback.cpp
    src/dualsense/DualSenseInput.cpp
    src/dualsense/TouchpadGestureProfile.cpp
    src/dualsense/AdaptiveTriggerTranslation.cpp
    src/dualsense/AdaptiveTriggerBridge.cpp
    src/dualsense/Apex6TriggerEffect.cpp
    src/dualsense/Apex6HapticBridge.cpp
    src/dualsense/RumbleBridge.cpp
    src/dualsense/LightbarBridge.cpp
    src/haptics/HapticProcessor.cpp
    src/platform/XInputMapping.cpp
    src/flydigi/Apex4WritePacing.cpp
    src/flydigi/Apex6BatteryRefresher.cpp
    src/flydigi/Apex6Imu.cpp
    src/flydigi/Apex6Lighting.cpp
    src/flydigi/Apex4Input.cpp
    src/flydigi/Apex4Protocol.cpp
    src/flydigi/Apex5Identity.cpp
    src/flydigi/Apex5Input.cpp
    src/flydigi/Apex5Protocol.cpp
    src/flydigi/Apex6Protocol.cpp
    src/flydigi/Apex5Device.cpp
    src/platform/linux/LinuxHidTransport.cpp
    src/platform/linux/InputStream.cpp
    src/platform/linux/InputPump.cpp
    src/platform/linux/EvdevInput.cpp
    src/platform/linux/EvdevRumble.cpp
    src/platform/linux/BridgeLifecycle.cpp
    src/platform/linux/FeedbackBridge.cpp
    src/platform/linux/AsyncDiagnostics.cpp
    src/platform/linux/Options.cpp
    src/platform/linux/RuntimeSupport.cpp
    src/cli/JsonSupport.cpp
    src/platform/linux/HidReportDescriptor.cpp
    src/platform/linux/DualSenseDescriptor.cpp
    src/platform/linux/DualSenseReports.cpp
    src/platform/linux/BackendPad.cpp
    src/platform/linux/ViiperDevice.cpp
    src/platform/linux/AudioVolumeLock.cpp
    src/platform/linux/UhidDevice.cpp
    src/platform/linux/EvdevGrab.cpp
)
target_include_directories(asb_core PUBLIC src)
target_compile_options(asb_core PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(asb_core PUBLIC Threads::Threads ${CMAKE_DL_LIBS})

add_executable(ApexSenseBridge src/platform/linux/LinuxMain.cpp)
target_compile_options(ApexSenseBridge PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(ApexSenseBridge PRIVATE asb_core)
# The bridge uses dlopen so a regular offline C++ build remains usable via
# UHID. For full USB audio builds, compile the pinned ASB-patched library.
option(ASB_BUILD_VIIPER "Build the optional USB/IP audio-haptics library" OFF)
set(ASB_VIIPER_SOURCE_DIR "" CACHE PATH "Existing VIIPER Git checkout (optional)")
set_target_properties(ApexSenseBridge PROPERTIES
    BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN;$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
if(ASB_BUILD_VIIPER)
    find_program(ASB_GO go REQUIRED)
    find_package(Git REQUIRED)
    set(viiper_library "${CMAKE_CURRENT_BINARY_DIR}/libVIIPER.so")
    set(viiper_source_args "")
    if(ASB_VIIPER_SOURCE_DIR)
        set(viiper_source_args "${ASB_VIIPER_SOURCE_DIR}")
    endif()
    add_custom_command(OUTPUT "${viiper_library}" BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/viiper-base.tar.gz"
        COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/scripts/build-libviiper-linux.sh"
            "${viiper_library}" ${viiper_source_args}
        DEPENDS scripts/build-libviiper-linux.sh
            third_party/viiper-patches/viiper-v0.7.0-asb.patch
            third_party/viiper-patches/viiper-linux-autoattach.patch
            third_party/viiper-patches/viiper-linux-cleanup.patch
            third_party/viiper-patches/viiper-linux-framing.patch
            third_party/viiper-patches/viiper-linux-envelope-pacing.patch
            third_party/viiper-patches/viiper-linux-frequency-bands.patch
        VERBATIM)
    add_custom_target(asb_viiper ALL DEPENDS "${viiper_library}")
    add_dependencies(ApexSenseBridge asb_viiper)
    install(FILES "${viiper_library}" DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
endif()


install(TARGETS ApexSenseBridge RUNTIME DESTINATION bin)
install(PROGRAMS scripts/apexsensebridge-steam DESTINATION bin)
install(FILES packaging/linux/70-apexsensebridge.rules packaging/linux/apexsensebridge.conf
        DESTINATION share/ApexSenseBridge)
install(FILES LICENSE THIRD_PARTY_NOTICES.md packaging/linux/VIIPER-LICENSE.txt
        DESTINATION share/ApexSenseBridge/licenses)

include(CTest)
if(BUILD_TESTING)
    function(asb_test target name source)
        add_executable(${target} ${source})
        target_link_libraries(${target} PRIVATE asb_core)
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        add_test(NAME ${name} COMMAND ${target})
    endfunction()

    asb_test(ApexSenseBridgeLinuxTests linux_hid_uhid_bridge tests/test_linux_bridge.cpp)
    asb_test(ApexSenseBridgeLinuxFeatureTests linux_features tests/test_linux_features.cpp)
    asb_test(ApexSenseBridgeLinuxReconnectTests linux_reconnect tests/test_linux_reconnect.cpp)
    asb_test(ApexSenseBridgeLinuxLatencyTests linux_input_latency tests/test_linux_latency.cpp)
    asb_test(ApexSenseBridgeLinuxModelTests linux_controller_models tests/test_linux_models.cpp)
    asb_test(ApexSenseBridgeTests protocol tests/test_protocol.cpp)
    asb_test(ApexSenseBridgeApex6ProtocolTests apex6_protocol tests/test_apex6_protocol.cpp)
    asb_test(ApexSenseBridgeIdentityTests identity_guard tests/test_identity.cpp)
    asb_test(ApexSenseBridgeTriggerTranslationTests adaptive_trigger_translation tests/test_adaptive_trigger_translation.cpp)
    asb_test(ApexSenseBridgeTriggerBridgeTests adaptive_trigger_bridge tests/test_adaptive_trigger_bridge.cpp)
    asb_test(ApexSenseBridgeFeedbackWriterTests apex_feedback_writer tests/test_apex_feedback_writer.cpp)
    asb_test(ApexSenseBridgeRumbleTests rumble_bridge tests/test_rumble_bridge.cpp)
    asb_test(ApexSenseBridgeApex6HapticTests apex6_haptic_bridge tests/test_apex6_haptic_bridge.cpp)
    asb_test(ApexSenseBridgeHapticProcessorTests haptic_processor tests/test_haptic_processor.cpp)
    asb_test(ApexSenseBridgeXInputMappingTests xinput_mapping tests/test_xinput_mapping.cpp)
    asb_test(ApexSenseBridgeTouchpadGestureProfileTests touchpad_gesture_profiles tests/test_touchpad_gesture_profile.cpp)

    asb_test(asb_apex4_write_pacing_tests apex4_write_pacing tests/test_apex4_write_pacing.cpp)
    asb_test(asb_apex6_dual_trigger_tests apex6_dual_trigger tests/test_apex6_dual_trigger.cpp)
    asb_test(asb_apex6_motion_guard_tests apex6_motion_guard tests/test_apex6_motion_guard.cpp)
    asb_test(asb_apex6_imu_tests apex6_imu tests/test_apex6_imu.cpp)
    asb_test(asb_apex6_lighting_tests apex6_lighting tests/test_apex6_lighting.cpp)
    asb_test(asb_apex6_profile_tests apex6_profile tests/test_apex6_profile.cpp)
    asb_test(asb_feedback_router_tests feedback_router tests/test_feedback_router.cpp)
    asb_test(asb_motion_tilt_tests motion_tilt tests/test_motion_tilt.cpp)

    add_library(asb_mock_viiper SHARED tests/mock_viiper.cpp)
    add_executable(asb_linux_viiper_tests tests/test_linux_viiper.cpp)
    target_link_libraries(asb_linux_viiper_tests PRIVATE asb_core)
    target_compile_options(asb_linux_viiper_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME linux_viiper_audio COMMAND asb_linux_viiper_tests $<TARGET_FILE:asb_mock_viiper>)
    set_tests_properties(linux_viiper_audio PROPERTIES TIMEOUT 15)

    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME linux_steam_launcher COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_steam_launcher.py ${CMAKE_CURRENT_SOURCE_DIR}/scripts/apexsensebridge-steam)
    add_test(NAME linux_cli_contract COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_linux_cli.py $<TARGET_FILE:ApexSenseBridge>)
    set_tests_properties(linux_reconnect linux_steam_launcher linux_cli_contract PROPERTIES TIMEOUT 30)
    add_test(NAME linux_cli_help COMMAND ApexSenseBridge --help)
    add_test(NAME linux_cli_invalid_strength COMMAND ApexSenseBridge bridge --strength 101)
    set_tests_properties(linux_cli_invalid_strength PROPERTIES WILL_FAIL TRUE)
    add_test(NAME linux_cli_invalid_duration COMMAND ApexSenseBridge test-triggers --seconds -1)
    set_tests_properties(linux_cli_invalid_duration PROPERTIES WILL_FAIL TRUE)
endif()
