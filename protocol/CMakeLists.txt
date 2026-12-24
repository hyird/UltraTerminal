find_package(Protobuf CONFIG REQUIRED)
find_package(tl-expected CONFIG REQUIRED)
set(protocol_handwritten_sources
    src/message.protocol.cpp
    src/desktop.protocol.cpp
    src/desktop_ipc.protocol.cpp
    src/stream.protocol.cpp
    src/native.protocol.cpp)
add_library(ultraterimal-protocol STATIC ${protocol_handwritten_sources})
add_library(ultraterimal::protocol ALIAS ultraterimal-protocol)
target_compile_features(ultraterimal-protocol PUBLIC cxx_std_20)
set(protocol_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${protocol_generated_dir}")
target_include_directories(ultraterimal-protocol PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_include_directories(ultraterimal-protocol SYSTEM PUBLIC "${protocol_generated_dir}")
target_compile_options(ultraterimal-protocol PRIVATE
    "$<$<CXX_COMPILER_ID:MSVC>:/permissive-;/utf-8;/EHsc>"
    "$<$<AND:$<CXX_COMPILER_ID:MSVC>,$<CONFIG:Release>>:/Gy;/Gw;/GF;/GL>"
    "$<$<AND:$<NOT:$<CXX_COMPILER_ID:MSVC>>,$<CONFIG:Release>>:-ffunction-sections;-fdata-sections>")
set_source_files_properties(${protocol_handwritten_sources} PROPERTIES COMPILE_OPTIONS
    "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4;/WX,-Wall;-Wextra;-Wpedantic;-Werror>")
set_target_properties(ultraterimal-protocol PROPERTIES
    CXX_EXTENSIONS OFF
    STATIC_LIBRARY_OPTIONS "$<$<AND:$<CXX_COMPILER_ID:MSVC>,$<CONFIG:Release>>:/LTCG>")
target_link_options(ultraterimal-protocol INTERFACE "$<$<AND:$<CXX_COMPILER_ID:MSVC>,$<CONFIG:Release>>:/LTCG>")
target_link_libraries(ultraterimal-protocol PUBLIC protobuf::libprotobuf-lite tl::expected)
set(protocol_domains
    schemas/automation.proto
    schemas/control.proto
    schemas/desktop.proto
    schemas/file.proto
    schemas/logs.proto
    schemas/terminal.proto
    schemas/update.proto
    schemas/windows.proto)
protobuf_generate(TARGET ultraterimal-protocol LANGUAGE cpp
    PROTOC_OUT_DIR "${protocol_generated_dir}"
    PROTOS ${protocol_domains})
# protoc does not track changes to imports when generating the Envelope.
protobuf_generate(TARGET ultraterimal-protocol LANGUAGE cpp
    PROTOC_OUT_DIR "${protocol_generated_dir}"
    PROTOS schemas/session.proto
    DEPENDENCIES ${protocol_domains})
