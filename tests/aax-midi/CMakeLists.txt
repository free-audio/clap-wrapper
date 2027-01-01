# Tests of the AAX wrapper's MIDI transport. The wrapper is compiled into the test, with a CLAP that
# records what it receives and sends what the test tells it to, and is driven the way Pro Tools does
# it: described, instantiated from that description, and rendered with MIDI nodes of the test.
guarantee_aaxsdk()

set(wrapper ${CLAP_WRAPPER_CMAKE_CURRENT_SOURCE_DIR}/src)
# fsutil.cpp for the plugin: it finds a clap_entry inside an executable only if compiled for it
add_executable(aax-midi-tests aax_midi_tests.cpp ${wrapper}/detail/clap/fsutil.cpp)
private_add_aax_wrapper_sources(TARGET aax-midi-tests)
target_include_directories(aax-midi-tests PRIVATE ${wrapper})
target_compile_definitions(aax-midi-tests PRIVATE STATICALLY_LINKED_CLAP_ENTRY=1)
target_link_libraries(aax-midi-tests PRIVATE clap base-sdk-aax clap-wrapper-extensions
        clap-wrapper-shared-detail clap-wrapper-compile-options)
if (APPLE)
    target_link_libraries(aax-midi-tests PRIVATE "-framework Foundation" "-framework CoreFoundation"
            "-framework AppKit")
endif()
add_test(NAME aax-midi COMMAND aax-midi-tests)
set_tests_properties(aax-midi PROPERTIES TIMEOUT 120)
