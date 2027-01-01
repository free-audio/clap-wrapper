# Tests of the AUv3 wrapper's MIDI transport. The audio unit is compiled into the test, with a CLAP
# that records what it receives and sends what the test tells it to, and is driven through the public
# AUAudioUnit API. So they need neither the Xcode generator nor a registered extension.
set(wrapper ${CLAP_WRAPPER_CMAKE_CURRENT_SOURCE_DIR}/src)
add_executable(auv3-midi-tests auv3_midi_tests.mm
        ${wrapper}/detail/os/macos.mm
        ${wrapper}/detail/auv3/auv3_audiounit.mm
        ${wrapper}/detail/auv3/auv3_parameters.mm
        ${wrapper}/detail/auv3/auv3_channellayout.mm
        ${wrapper}/detail/auv3/process.mm)
target_include_directories(auv3-midi-tests PRIVATE ${wrapper})
target_compile_definitions(auv3-midi-tests PRIVATE STATICALLY_LINKED_CLAP_ENTRY=1)
target_compile_options(auv3-midi-tests PRIVATE -fno-char8_t -fobjc-arc)
# the tests need macOS 12, whatever the deployment target of the project is
set_source_files_properties(auv3_midi_tests.mm PROPERTIES COMPILE_OPTIONS -Wno-unguarded-availability-new)
target_link_libraries(auv3-midi-tests PRIVATE clap clap-wrapper-extensions clap-wrapper-shared-detail
        clap-wrapper-compile-options
        "-framework Foundation" "-framework CoreFoundation" "-framework AppKit"
        "-framework AudioToolbox" "-framework AVFoundation" "-framework CoreAudio"
        "-framework CoreAudioKit" "-framework CoreMIDI")
add_test(NAME auv3-midi COMMAND auv3-midi-tests)
set_tests_properties(auv3-midi PROPERTIES TIMEOUT 120)
