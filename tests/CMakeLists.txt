add_subdirectory(clap-first-example)
add_subdirectory(standalone-asio)

if (APPLE)
    add_subdirectory(clap-macos-embedded)
    add_subdirectory(auv2-midi)
    add_subdirectory(auv3-midi)
endif()