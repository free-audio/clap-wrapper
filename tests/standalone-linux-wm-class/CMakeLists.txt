# Starts a standalone on an X server of its own (xvfb-run) and reads its window's WM_CLASS.
#   cmake --build <dir> --target check-standalone-linux-wm-class
if (APPLE OR NOT UNIX)
    return()
endif()

add_executable(standalone-wm-class-app EXCLUDE_FROM_ALL plugin.cpp)
target_link_libraries(standalone-wm-class-app PRIVATE clap)
target_add_standalone_wrapper(TARGET standalone-wm-class-app
        PLUGIN_ID "org.free-audio.wm-class-test"
        STATICALLY_LINKED_CLAP_ENTRY TRUE)

add_executable(standalone-wm-class-test EXCLUDE_FROM_ALL wm_class.cpp)
target_link_libraries(standalone-wm-class-test PRIVATE X11)
add_custom_target(check-standalone-linux-wm-class
        COMMAND ${CMAKE_COMMAND} -E env "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/config"
        xvfb-run -a $<TARGET_FILE:standalone-wm-class-test> $<TARGET_FILE:standalone-wm-class-app>
        DEPENDS standalone-wm-class-test standalone-wm-class-app
        VERBATIM
)
