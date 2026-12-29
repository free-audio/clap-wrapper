add_subdirectory(clap-first-example)
add_subdirectory(standalone-asio)
add_subdirectory(vst3-timer)

if (APPLE)
    add_subdirectory(clap-macos-embedded)
endif()