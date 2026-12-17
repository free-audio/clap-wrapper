set(CLAP_WRAPPER_COPY_AFTER_BUILD OFF)

# CMake regeneration rewrites the unlinked component plist. Relink once to
# restore the wrapper helper's registration metadata.
set(bundle_config_stamp "${CMAKE_CURRENT_BINARY_DIR}/bundle-config.stamp")
file(TOUCH "${bundle_config_stamp}")

set(fixture bypass-unsupported)
add_library(${fixture}_clap MODULE fixture.cpp)
target_link_libraries(${fixture}_clap PRIVATE clap)
target_add_clap_configuration(TARGET ${fixture}_clap OUTPUT_NAME ${fixture}
    BUNDLE_IDENTIFIER "org.example.${fixture}.clap" BUNDLE_VERSION "1.0")

add_library(${fixture}_auv2 MODULE)
target_add_auv2_wrapper(TARGET ${fixture}_auv2 OUTPUT_NAME ${fixture}
    BUNDLE_IDENTIFIER "org.example.${fixture}.auv2" BUNDLE_VERSION "1.0"
    MANUFACTURER_NAME "Example" MANUFACTURER_CODE "XmpL"
    SUBTYPE_CODE "ByNo" INSTRUMENT_TYPE "aumu"
    CLAP_TARGET_FOR_CONFIG ${fixture}_clap
    MACOS_EMBEDDED_CLAP_LOCATION "$<TARGET_BUNDLE_DIR:${fixture}_clap>")
# Relinking refreshes the CLAP embedded by the component build.
set_property(TARGET ${fixture}_auv2 APPEND PROPERTY LINK_DEPENDS
    "$<TARGET_FILE:${fixture}_clap>" "${bundle_config_stamp}")

add_executable(bypass-property-probe probe.cpp)
target_link_libraries(bypass-property-probe PRIVATE "-framework AudioToolbox" "-framework CoreFoundation")
add_dependencies(bypass-property-probe ${fixture}_auv2)

enable_testing()
add_test(NAME ${fixture} COMMAND bypass-property-probe "$<TARGET_BUNDLE_DIR:${fixture}_auv2>"
    "$<TARGET_FILE_NAME:${fixture}_clap>")
set_tests_properties(${fixture} PROPERTIES TIMEOUT 10)

add_custom_target(check-bypass-property
    COMMAND ${CMAKE_COMMAND} -E compare_files
        "$<TARGET_FILE:${fixture}_clap>"
        "$<TARGET_BUNDLE_DIR:${fixture}_auv2>/Contents/PlugIns/${fixture}.clap/Contents/MacOS/$<TARGET_FILE_NAME:${fixture}_clap>"
    COMMAND ${CMAKE_CTEST_COMMAND} --test-dir "${CMAKE_CURRENT_BINARY_DIR}" -C "$<CONFIG>"
        -R "^${fixture}$" --output-on-failure
    DEPENDS bypass-property-probe
    USES_TERMINAL
    VERBATIM
)
