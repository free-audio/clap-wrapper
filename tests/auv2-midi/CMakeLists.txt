# Tests of the AUv2 wrapper's MIDI transport. Each one loads a wrapped component in process, through
# the public AudioUnit API and without registering it on the system, and is its own little host.

# MIDI output: the plugin in the component pushes what the test tells it to.
add_library(auv2-midi-out_clap MODULE auv2_midi_out_tests.cpp)
target_compile_definitions(auv2-midi-out_clap PRIVATE MIDI_OUT_FIXTURE)
target_link_libraries(auv2-midi-out_clap PRIVATE clap)
target_add_clap_configuration(TARGET auv2-midi-out_clap
        OUTPUT_NAME "auv2-midi-out"
        BUNDLE_IDENTIFIER "org.free-audio.auv2-midi-out.clap"
        BUNDLE_VERSION "1.0"
)

add_library(auv2-midi-out_auv2 MODULE)
target_add_auv2_wrapper(TARGET auv2-midi-out_auv2
        CLAP_TARGET_FOR_CONFIG auv2-midi-out_clap
        BUNDLE_IDENTIFIER "org.free-audio.auv2-midi-out.auv2"
        BUNDLE_VERSION "1.0"
        MANUFACTURER_NAME "Free Audio"
        MANUFACTURER_CODE "FrAD"
        SUBTYPE_CODE "MdOt"
        INSTRUMENT_TYPE "aumu"
        MACOS_EMBEDDED_CLAP_LOCATION "$<TARGET_BUNDLE_DIR:auv2-midi-out_clap>"
)
set_property(TARGET auv2-midi-out_auv2 APPEND PROPERTY LINK_DEPENDS "$<TARGET_FILE:auv2-midi-out_clap>")

add_executable(auv2-midi-out-tests auv2_midi_out_tests.cpp)
target_compile_features(auv2-midi-out-tests PRIVATE cxx_std_17)
target_link_libraries(auv2-midi-out-tests PRIVATE clap
        "-framework AudioToolbox" "-framework CoreFoundation" "-framework CoreMIDI")
add_dependencies(auv2-midi-out-tests auv2-midi-out_auv2)
add_test(NAME auv2-midi-out COMMAND auv2-midi-out-tests
        "$<TARGET_BUNDLE_DIR:auv2-midi-out_auv2>" "$<TARGET_FILE_NAME:auv2-midi-out_clap>")
set_tests_properties(auv2-midi-out PROPERTIES TIMEOUT 120)

# MIDI input: a CLAP that records what it receives, wrapped as an 'aumf' and driven through
# the public AudioUnit API. The component is registered in the test process only.
add_library(auv2-midi-in-fixture_clap MODULE auv2_midi_in_tests.cpp)
target_compile_definitions(auv2-midi-in-fixture_clap PRIVATE AUV2_MIDI_IN_FIXTURE)
target_link_libraries(auv2-midi-in-fixture_clap PRIVATE clap)
target_add_clap_configuration(TARGET auv2-midi-in-fixture_clap
        OUTPUT_NAME "auv2-midi-in-fixture"
        BUNDLE_IDENTIFIER "org.free-audio.auv2-midi-in-fixture.clap"
        BUNDLE_VERSION "1.0"
)

add_library(auv2-midi-in-fixture_auv2 MODULE)
target_add_auv2_wrapper(TARGET auv2-midi-in-fixture_auv2
        CLAP_TARGET_FOR_CONFIG auv2-midi-in-fixture_clap
        BUNDLE_IDENTIFIER "org.free-audio.auv2-midi-in-fixture.auv2"
        BUNDLE_VERSION "1.0"
        MANUFACTURER_NAME "Free Audio"
        MANUFACTURER_CODE "FrAD"
        SUBTYPE_CODE "MiIn"
        INSTRUMENT_TYPE "aumf"
        MACOS_EMBEDDED_CLAP_LOCATION "$<TARGET_BUNDLE_DIR:auv2-midi-in-fixture_clap>"
)
# Relink the component when its embedded CLAP changes.
set_property(TARGET auv2-midi-in-fixture_auv2 APPEND PROPERTY LINK_DEPENDS
        "$<TARGET_FILE:auv2-midi-in-fixture_clap>")

add_executable(auv2-midi-in-tests auv2_midi_in_tests.cpp)
target_compile_features(auv2-midi-in-tests PRIVATE cxx_std_17)
target_link_libraries(auv2-midi-in-tests PRIVATE clap "-framework AudioToolbox"
        "-framework CoreFoundation" "-framework CoreMIDI")
add_dependencies(auv2-midi-in-tests auv2-midi-in-fixture_auv2)
add_test(NAME auv2-midi-in COMMAND auv2-midi-in-tests
        "$<TARGET_BUNDLE_DIR:auv2-midi-in-fixture_auv2>" "$<TARGET_FILE_NAME:auv2-midi-in-fixture_clap>")
set_tests_properties(auv2-midi-in PROPERTIES TIMEOUT 120)
