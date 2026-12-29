find_package(ZLIB REQUIRED)

set(version_file "${CMAKE_CURRENT_SOURCE_DIR}/config/version.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${version_file}")
file(READ "${version_file}" agent_version)
string(STRIP "${agent_version}" agent_version)
# Both platforms must be able to use this version as an MSI ProductVersion.
if(NOT agent_version MATCHES "^(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)$"
   OR CMAKE_MATCH_1 GREATER 255 OR CMAKE_MATCH_2 GREATER 255 OR CMAKE_MATCH_3 GREATER 65535)
    message(FATAL_ERROR "Invalid Agent version in ${version_file}: expected major.minor.patch up to 255.255.65535")
endif()
configure_file(config/version.config.cpp.in version.config.cpp @ONLY)

add_library(ultraterimal-agent-core STATIC
    "${CMAKE_CURRENT_BINARY_DIR}/version.config.cpp"
    config/command_line.config.cpp
    features/connection/connection.config.cpp
    features/connection/control.runtime.cpp
    features/connection/control_actions.runtime.cpp
    features/connection/control_sessions.runtime.cpp
    features/connection/tls.transport.cpp
    features/connection/quic.transport.cpp
    features/connection/native.transport.cpp
    features/connection/wire_policy.transport.cpp
    features/connection/connection.transport.cpp
    features/enrollment/enrollment.runtime.cpp
    features/enrollment/enrollment.transport.cpp
    features/file/file.runtime.cpp
    platform/zip.protocol.cpp
    features/terminal/terminal.runtime.cpp
    features/update/delivery.runtime.cpp
    platform/update_journal.transport.cpp
    platform/update_package.transport.cpp
    features/update/update.runtime.cpp
)
target_compile_features(ultraterimal-agent-core PUBLIC cxx_std_20)
target_include_directories(ultraterimal-agent-core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(ultraterimal-agent-core
    PUBLIC ultraterimal::protocol ruvia::core
    PRIVATE ZLIB::ZLIB OpenSSL::SSL OpenSSL::Crypto)

add_executable(ultraterimal-agent main.cpp)
target_link_libraries(ultraterimal-agent PRIVATE ultraterimal-agent-core)
set_target_properties(ultraterimal-agent ultraterimal-agent-core PROPERTIES CXX_EXTENSIONS OFF)
set_target_properties(ultraterimal-agent PROPERTIES OUTPUT_NAME agent)

if(WIN32)
    function(agent_version_resource target file_type file_subtype description)
        string(REPLACE "." "," version_numbers "${agent_version}")
        set(resource "${CMAKE_CURRENT_BINARY_DIR}/${target}.rc")
        configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/platform/windows/version.rc.in" "${resource}" @ONLY)
        target_sources(${target} PRIVATE "${resource}")
    endfunction()

    find_package(Opus CONFIG REQUIRED)
    find_path(WINPTY_INCLUDE_DIR winpty.h PATHS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/include" NO_DEFAULT_PATH REQUIRED)
    find_library(WINPTY_LIBRARY_RELEASE NAMES winpty PATHS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/lib" NO_DEFAULT_PATH REQUIRED)
    find_library(WINPTY_LIBRARY_DEBUG NAMES winpty PATHS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/debug/lib" NO_DEFAULT_PATH REQUIRED)
    find_program(WINPTY_AGENT_EXE NAMES winpty-agent
        PATHS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/tools/winpty"
        NO_DEFAULT_PATH REQUIRED)
    add_library(ultraterimal-login-serialization STATIC
        platform/windows/login_serialization.transport.cpp
        platform/windows/login_provider.transport.cpp
        platform/windows/login_peer.transport.cpp
        platform/windows/login_inbox.transport.cpp
        platform/windows/login_credential.transport.cpp)
    target_compile_features(ultraterimal-login-serialization PUBLIC cxx_std_20)
    target_include_directories(ultraterimal-login-serialization PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(ultraterimal-login-serialization PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    target_compile_options(ultraterimal-login-serialization PRIVATE /W4 /WX /permissive- /utf-8 /EHsc "$<$<CONFIG:Release>:/Gy;/Gw;/GF;/GL>")
    set_target_properties(ultraterimal-login-serialization PROPERTIES CXX_EXTENSIONS OFF STATIC_LIBRARY_OPTIONS "$<$<CONFIG:Release>:/LTCG>")
    target_link_options(ultraterimal-login-serialization INTERFACE "$<$<CONFIG:Release>:/LTCG>")
    target_link_libraries(ultraterimal-login-serialization PUBLIC ultraterimal::protocol PRIVATE advapi32 secur32 ole32 user32)
    add_library(ultraterimal-login-provider SHARED platform/windows/login_module.runtime.cpp platform/windows/login_module.def)
    agent_version_resource(ultraterimal-login-provider VFT_DLL VFT2_UNKNOWN "Ultraterimal Windows Login")
    target_compile_features(ultraterimal-login-provider PRIVATE cxx_std_20)
    target_compile_options(ultraterimal-login-provider PRIVATE /W4 /WX /permissive- /utf-8 /EHsc "$<$<CONFIG:Release>:/Gy;/Gw;/GF;/GL>")
    target_link_options(ultraterimal-login-provider PRIVATE "$<$<CONFIG:Release>:/LTCG;/OPT:REF;/OPT:ICF>")
    target_link_libraries(ultraterimal-login-provider PRIVATE ultraterimal-login-serialization)
    set_target_properties(ultraterimal-login-provider PROPERTIES OUTPUT_NAME ultraterimal_login)
    # OpenH264 provides software encoding and independent baseline validation.
    # Resolve only the manifest's static CRT configurations.
    set(openh264_root "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
    find_path(OPENH264_INCLUDE_DIR wels/codec_api.h PATHS "${openh264_root}/include" NO_DEFAULT_PATH REQUIRED)
    find_library(OPENH264_RELEASE openh264 PATHS "${openh264_root}/lib" NO_DEFAULT_PATH REQUIRED)
    find_library(OPENH264_DEBUG openh264 PATHS "${openh264_root}/debug/lib" NO_DEFAULT_PATH)
    add_library(OpenH264::OpenH264 STATIC IMPORTED GLOBAL)
    set_target_properties(OpenH264::OpenH264 PROPERTIES
        IMPORTED_CONFIGURATIONS RELEASE
        IMPORTED_LOCATION_RELEASE "${OPENH264_RELEASE}"
        MAP_IMPORTED_CONFIG_RELWITHDEBINFO Release
        MAP_IMPORTED_CONFIG_MINSIZEREL Release
        INTERFACE_INCLUDE_DIRECTORIES "${OPENH264_INCLUDE_DIR}")
    if(OPENH264_DEBUG)
        set_property(TARGET OpenH264::OpenH264 APPEND PROPERTY IMPORTED_CONFIGURATIONS DEBUG)
        set_property(TARGET OpenH264::OpenH264 PROPERTY IMPORTED_LOCATION_DEBUG "${OPENH264_DEBUG}")
    endif()

    target_sources(ultraterimal-agent-core PRIVATE
        features/desktop/audio.protocol.cpp
        features/desktop/audio_codec.transport.cpp
        features/desktop/audio.runtime.cpp
        features/desktop/software_video.transport.cpp
        features/desktop/video.transport.cpp
        features/desktop/avc.protocol.cpp
        features/desktop/video_color.protocol.cpp
        features/desktop/video_color_avx2.protocol.cpp
        features/desktop/desktop.transport.cpp
        features/desktop/png.protocol.cpp
        features/desktop/tool.runtime.cpp
        features/desktop/worker.runtime.cpp
        features/desktop/bridge.runtime.cpp
        features/desktop/relay.runtime.cpp
        features/desktop/session.runtime.cpp
        features/desktop/video.runtime.cpp
        features/desktop/video_worker.runtime.cpp
        platform/windows/credential.transport.cpp
        platform/windows/windows_login.transport.cpp
        platform/windows/system_restart.transport.cpp
        platform/windows/update.transport.cpp
        platform/windows/file.transport.cpp
        platform/windows/login_broker.transport.cpp
        platform/windows/login_install.transport.cpp
        platform/windows/capability.transport.cpp
        platform/windows/audio_capture.transport.cpp
        platform/windows/capture.transport.cpp
        platform/windows/capture_pixels.protocol.cpp
        platform/windows/idd_capture.transport.cpp
        platform/windows/idd_install.transport.cpp
        platform/windows/idd_topology.transport.cpp
        platform/windows/cursor.transport.cpp
        platform/windows/deadline_timer.transport.cpp
        platform/windows/pipe.transport.cpp
        platform/windows/desktop_process.transport.cpp
        platform/windows/desktop_launch.transport.cpp
        platform/windows/desktop.transport.cpp
        platform/windows/desktop_tool.transport.cpp
        platform/windows/exec.transport.cpp
        platform/windows/input.transport.cpp
        platform/windows/media_events.transport.cpp
        platform/windows/media_encoder.transport.cpp
        platform/windows/service.runtime.cpp
        platform/windows/console_session.transport.cpp
        platform/windows/terminal.transport.cpp
        platform/windows/terminal_session.transport.cpp
    )
    # Only this out-of-line kernel may contain AVX2 instructions. Keep startup,
    # feature detection and the SSE2 fallback at the baseline x64 instruction set.
    # Disable /GL on this TU so LTCG cannot inline AVX2 instructions into baseline callers.
    set_source_files_properties(features/desktop/video_color_avx2.protocol.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2;/GL-")
    set_target_properties(ultraterimal-agent-core PROPERTIES STATIC_LIBRARY_OPTIONS "$<$<CONFIG:Release>:/LTCG>")
    target_link_options(ultraterimal-agent-core INTERFACE "$<$<CONFIG:Release>:/LTCG>")
    target_include_directories(ultraterimal-agent-core PRIVATE "${WINPTY_INCLUDE_DIR}")
    target_compile_definitions(ultraterimal-agent-core PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 PRIVATE BUILD_STATIC)
    target_compile_options(ultraterimal-agent-core PRIVATE /bigobj /W4 /WX /permissive- /utf-8 /EHsc "$<$<CONFIG:Release>:/Gy;/Gw;/GF;/GL>")
    target_link_libraries(ultraterimal-agent-core PRIVATE ultraterimal-login-serialization advapi32 wtsapi32 userenv dxgi d3d11 gdi32 crypt32 bcrypt ole32 mfuuid strmiids msi setupapi cfgmgr32 OpenH264::OpenH264 Opus::opus optimized "${WINPTY_LIBRARY_RELEASE}" debug "${WINPTY_LIBRARY_DEBUG}")
    add_subdirectory(platform/windows/idd)
    add_library(ultraterimal-installer MODULE platform/windows/installer.runtime.cpp)
    agent_version_resource(ultraterimal-installer VFT_DLL VFT2_UNKNOWN "Ultraterimal Agent Setup")
    target_compile_features(ultraterimal-installer PRIVATE cxx_std_20)
    target_compile_options(ultraterimal-installer PRIVATE /W4 /WX /permissive- /utf-8 /EHsc "$<$<CONFIG:Release>:/Gy;/Gw;/GF;/GL>")
    target_link_options(ultraterimal-installer PRIVATE "$<$<CONFIG:Release>:/LTCG;/OPT:REF;/OPT:ICF>")
    target_link_libraries(ultraterimal-installer PRIVATE ultraterimal-agent-core msi shell32 advapi32)
    set_target_properties(ultraterimal-installer PROPERTIES CXX_EXTENSIONS OFF OUTPUT_NAME ultraterimal_installer)
    target_sources(ultraterimal-agent PRIVATE platform/windows/agent.manifest)
    agent_version_resource(ultraterimal-agent VFT_APP VFT2_UNKNOWN "Ultraterimal Windows Agent")
    target_compile_options(ultraterimal-agent PRIVATE /W4 /WX /permissive- /utf-8 /EHsc "$<$<CONFIG:Release>:/Gy;/Gw;/GF;/GL>")
    target_link_options(ultraterimal-agent PRIVATE "$<$<CONFIG:Release>:/LTCG;/OPT:REF;/OPT:ICF>")
    add_custom_command(TARGET ultraterimal-agent POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${WINPTY_AGENT_EXE}" "$<TARGET_FILE_DIR:ultraterimal-agent>/winpty-agent.exe")
else()
    target_sources(ultraterimal-agent-core PRIVATE
        platform/linux/posix.transport.cpp
        platform/linux/credential.transport.cpp
        platform/linux/capability.transport.cpp
        platform/linux/exec.transport.cpp
        platform/linux/file.transport.cpp
        platform/linux/system_restart.transport.cpp
        platform/linux/update.transport.cpp
        platform/linux/terminal.transport.cpp
        platform/linux/service.runtime.cpp
    )
    target_link_libraries(ultraterimal-agent-core PRIVATE Threads::Threads)
    foreach(target IN ITEMS ultraterimal-agent-core ultraterimal-agent)
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror
            "$<$<CONFIG:Release>:-ffunction-sections;-fdata-sections>")
    endforeach()
    include(CheckLinkerFlag)
    check_linker_flag(CXX "-Wl,--icf=safe" ULTRATERIMAL_AGENT_LINKER_SUPPORTS_ICF)
    target_link_options(ultraterimal-agent PRIVATE
        "$<$<CONFIG:Release>:-Wl,--gc-sections,-s>"
        "$<$<AND:$<CONFIG:Release>,$<BOOL:${ULTRATERIMAL_AGENT_LINKER_SUPPORTS_ICF}>>:-Wl,--icf=safe>")
endif()
