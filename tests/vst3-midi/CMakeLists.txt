# Unit tests of the VST3 wrapper's MIDI transport: the process adapter and the parameter
# conversion, run against the SDK's own event and parameter lists. No host and no plugin
# binary are involved. The executable returns non-zero on a failure.
guarantee_vst3sdk()

set(vst3src ${CMAKE_CURRENT_SOURCE_DIR}/../../src/detail/vst3)
add_executable(vst3-midi-tests
        vst3_midi_tests.cpp
        ${vst3src}/process.cpp
        ${vst3src}/parameter.cpp)
target_include_directories(vst3-midi-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
target_link_libraries(vst3-midi-tests PRIVATE clap base-sdk-vst3 clap-wrapper-extensions
        clap-wrapper-compile-options-public)
add_test(NAME vst3-midi COMMAND vst3-midi-tests)
if (NOT WIN32)
    target_compile_options(vst3-midi-tests PRIVATE -Wno-pragma-pack)
endif()
if (APPLE)
    target_link_libraries(vst3-midi-tests PRIVATE "-framework CoreFoundation")
endif()
