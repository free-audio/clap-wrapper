add_subdirectory(clap-first-example)
add_subdirectory(standalone-asio)

if (APPLE)
    add_subdirectory(clap-macos-embedded)
elseif (UNIX)
    add_subdirectory(vst3-linux)
endif()
