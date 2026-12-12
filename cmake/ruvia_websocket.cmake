# Ruvia 2.0.0: Clang C++23 instantiates unique_ptr's deleter for the inline
# array initializer before zlib_deflate_stream is complete. The out-of-line
# default constructor already default-constructs every slot to nullptr.
set(header "${CMAKE_CURRENT_SOURCE_DIR}/ruvia-http/include/ruvia/websocket_connection.h")
file(READ "${header}" source)
string(REPLACE " deflaters_{};" " deflaters_;" patched "${source}")
if(NOT source STREQUAL patched)
    file(WRITE "${header}" "${patched}")
endif()
