function(ultraterimal_add_protocol_test target source test_name)
    add_executable(${target} ${source})
    set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)
    target_compile_options(${target} PRIVATE
        "$<$<CXX_COMPILER_ID:MSVC>:/W4;/WX;/permissive-;/utf-8;/EHsc>"
        "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic;-Werror>")
    target_link_libraries(${target} PRIVATE ultraterimal::protocol)
    add_test(NAME ${test_name} COMMAND ${target})
    set_tests_properties(${test_name} PROPERTIES LABELS unit TIMEOUT 15)
endfunction()

ultraterimal_add_protocol_test(protocol-message-tests message.cpp protocol.message)
ultraterimal_add_protocol_test(protocol-update-tests update.cpp protocol.update)
ultraterimal_add_protocol_test(protocol-stream-tests stream.cpp protocol.stream)
ultraterimal_add_protocol_test(protocol-native-tests native.cpp protocol.native)
ultraterimal_add_protocol_test(protocol-desktop-tests desktop.cpp protocol.desktop)
ultraterimal_add_protocol_test(protocol-desktop-optimization-tests desktop_optimization.cpp protocol.desktop_optimization)
ultraterimal_add_protocol_test(protocol-desktop-ipc-tests desktop_ipc.cpp protocol.desktop_ipc)
ultraterimal_add_protocol_test(protocol-contracts-tests contracts.cpp protocol.contracts)
