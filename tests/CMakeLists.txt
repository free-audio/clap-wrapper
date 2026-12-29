add_subdirectory(standalone-linux-wm-class)
add_subdirectory(clap-first-example)
add_subdirectory(standalone-asio)

if (APPLE)
    add_subdirectory(clap-macos-embedded)
endif()