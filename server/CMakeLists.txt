set(ULTRATERIMAL_INSTALL_SCRIPT_FILE "${CMAKE_CURRENT_SOURCE_DIR}/modules/devices/install.ps1")
set(ULTRATERIMAL_LINUX_INSTALL_SCRIPT_FILE "${CMAKE_CURRENT_SOURCE_DIR}/modules/devices/install.sh")
file(READ "${ULTRATERIMAL_INSTALL_SCRIPT_FILE}" ULTRATERIMAL_INSTALL_SCRIPT)
file(READ "${ULTRATERIMAL_LINUX_INSTALL_SCRIPT_FILE}" ULTRATERIMAL_LINUX_INSTALL_SCRIPT)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ULTRATERIMAL_INSTALL_SCRIPT_FILE}" "${ULTRATERIMAL_LINUX_INSTALL_SCRIPT_FILE}")
configure_file(config/installer.script.h.in "${CMAKE_CURRENT_BINARY_DIR}/generated/installer.script.h" @ONLY)

function(ultraterimal_configure_server_target target)
    target_compile_features(${target} PUBLIC cxx_std_20)
    set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)
    target_compile_options(${target} PRIVATE
        "$<$<CXX_COMPILER_ID:MSVC>:/W4;/WX;/permissive-;/utf-8;/EHsc>"
        "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic;-Werror>"
        "$<$<AND:$<NOT:$<CXX_COMPILER_ID:MSVC>>,$<CONFIG:Release>>:-ffunction-sections;-fdata-sections>")
endfunction()

add_library(ultraterimal-server-core STATIC
    config/server.config.cpp
    config/storage.cpp
    modules/identity/identity.service.cpp
    modules/identity/security.protocol.cpp
    modules/telegram/telegram.service.cpp
    modules/tokens/token.service.cpp
    modules/devices/device.service.cpp
    modules/devices/update_operation.service.cpp
    modules/sessions/session.service.cpp
    features/mcp/mcp.protocol.cpp)
target_include_directories(ultraterimal-server-core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
ultraterimal_configure_server_target(ultraterimal-server-core)
target_compile_options(ultraterimal-server-core PRIVATE "$<$<CXX_COMPILER_ID:MSVC>:/bigobj>")
target_link_libraries(ultraterimal-server-core PUBLIC ruvia::db ultraterimal::protocol PRIVATE OpenSSL::Crypto)

add_library(ultraterimal-control-runtime STATIC features/control/control.runtime.cpp)
target_include_directories(ultraterimal-control-runtime PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
ultraterimal_configure_server_target(ultraterimal-control-runtime)
target_link_libraries(ultraterimal-control-runtime PUBLIC ruvia::core ultraterimal::protocol)

add_library(ultraterimal-desktop-runtime STATIC features/desktop/desktop.runtime.cpp)
target_include_directories(ultraterimal-desktop-runtime PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
ultraterimal_configure_server_target(ultraterimal-desktop-runtime)
target_link_libraries(ultraterimal-desktop-runtime PUBLIC ruvia::core ultraterimal::protocol)

add_library(ultraterimal-terminal-runtime STATIC features/terminal/terminal.runtime.cpp)
target_include_directories(ultraterimal-terminal-runtime PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
ultraterimal_configure_server_target(ultraterimal-terminal-runtime)
target_link_libraries(ultraterimal-terminal-runtime PUBLIC ruvia::core ultraterimal::protocol)

add_library(ultraterimal-server-runtime STATIC
    config/server.runtime.cpp
    config/gateway.runtime.cpp
    features/control/device_dispatch.runtime.cpp
    features/file/file.runtime.cpp
    features/mcp/snapshot.runtime.cpp
    features/mcp/mcp.runtime.cpp
    features/native/native.runtime.cpp
    features/native/stream.transport.cpp
    features/native/quic.transport.cpp
    features/sessions/session_dispatch.runtime.cpp
    features/status/status.runtime.cpp
    features/status/status_dispatch.runtime.cpp)
ultraterimal_configure_server_target(ultraterimal-server-runtime)
target_compile_options(ultraterimal-server-runtime PRIVATE "$<$<CXX_COMPILER_ID:MSVC>:/bigobj>")
target_link_libraries(ultraterimal-server-runtime
    PUBLIC ultraterimal-server-core ultraterimal-control-runtime ultraterimal-desktop-runtime ultraterimal-terminal-runtime
    PRIVATE OpenSSL::SSL OpenSSL::Crypto)

# Keep route registration objects in the executable even when no symbol refers to them.
add_executable(ultraterimal-server main.cpp
    modules/identity/console.transport.cpp
    features/status/status.controller.cpp
    modules/telegram/telegram.controller.cpp
    modules/tokens/token.controller.cpp
    modules/identity/identity.controller.cpp
    modules/devices/device.controller.cpp
    modules/sessions/session.controller.cpp
    features/desktop/desktop.controller.cpp
    features/terminal/terminal.controller.cpp
    features/file/file.controller.cpp
    features/mcp/mcp.controller.cpp)
target_include_directories(ultraterimal-server PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
ultraterimal_configure_server_target(ultraterimal-server)
target_compile_options(ultraterimal-server PRIVATE "$<$<CXX_COMPILER_ID:MSVC>:/bigobj>")
set_target_properties(ultraterimal-server PROPERTIES OUTPUT_NAME gateway)
if(NOT MSVC)
    include(CheckLinkerFlag)
    check_linker_flag(CXX "-Wl,--icf=safe" ULTRATERIMAL_LINKER_SUPPORTS_ICF)
endif()
target_link_options(ultraterimal-server PRIVATE
    "$<$<AND:$<NOT:$<CXX_COMPILER_ID:MSVC>>,$<CONFIG:Release>>:-Wl,--gc-sections,-s>"
    "$<$<AND:$<NOT:$<CXX_COMPILER_ID:MSVC>>,$<CONFIG:Release>,$<BOOL:${ULTRATERIMAL_LINKER_SUPPORTS_ICF}>>:-Wl,--icf=safe>")
target_link_libraries(ultraterimal-server PRIVATE ultraterimal-server-runtime)

install(TARGETS ultraterimal-server RUNTIME DESTINATION bin)
