add_subdirectory(clap-first-example)
add_subdirectory(standalone-no-input)
add_subdirectory(standalone-asio)

if (APPLE)
    add_subdirectory(clap-macos-embedded)
endif()