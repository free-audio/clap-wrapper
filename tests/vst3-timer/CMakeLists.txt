# The schedule of the timers the VST3 wrapper fires from onIdle().
#   cmake --build <dir> --target check-vst3-timer
add_executable(vst3-timer-tests vst3_timer_tests.cpp)
target_include_directories(vst3-timer-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
target_compile_features(vst3-timer-tests PRIVATE cxx_std_17)
add_custom_target(check-vst3-timer COMMAND vst3-timer-tests VERBATIM)
