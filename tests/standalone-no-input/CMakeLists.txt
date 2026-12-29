# What the standalone's host asks an audio backend to open for a plugin without audio inputs.
# The code is the same on every platform; built on Linux, where the host needs no app bundle.
#   cmake --build <dir> --target check-standalone-no-input
if (APPLE OR NOT UNIX)
    return()
endif()

# only for the library with the host in it
add_executable(standalone-no-input-app EXCLUDE_FROM_ALL)
target_add_standalone_wrapper(TARGET standalone-no-input-app HOSTED_CLAP_NAME "none")

add_executable(standalone-no-input-test EXCLUDE_FROM_ALL standalone_no_input.cpp)
target_link_libraries(standalone-no-input-test PRIVATE standalone-no-input-app-clap-wrapper-standalone-lib)
add_custom_target(check-standalone-no-input COMMAND standalone-no-input-test VERBATIM)
