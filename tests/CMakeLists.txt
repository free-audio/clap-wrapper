add_subdirectory(clap-first-example)
add_subdirectory(standalone-asio)

if (APPLE)
    add_subdirectory(clap-macos-embedded)
    add_subdirectory(auv2-midi)
    add_subdirectory(auv3-midi)
endif()

# only where AAX was asked for: looking for the SDK is an error if there is none
if (CLAP_WRAPPER_CAN_BUILD_AAX AND (CLAP_WRAPPER_BUILD_AAX OR NOT "${AAX_SDK_ROOT}" STREQUAL ""))
    add_subdirectory(aax-midi)
endif()
