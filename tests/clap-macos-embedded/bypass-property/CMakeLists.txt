set(CLAP_WRAPPER_COPY_AFTER_BUILD OFF)

# CMake regeneration rewrites the unlinked component plists. Relink once to
# restore the wrapper helper's registration metadata.
set(bundle_config_stamp "${CMAKE_CURRENT_BINARY_DIR}/bundle-config.stamp")
file(TOUCH "${bundle_config_stamp}")

add_executable(bypass-property-probe probe.cpp)
target_link_libraries(bypass-property-probe PRIVATE "-framework AudioToolbox" "-framework CoreFoundation")
enable_testing()

function(add_bypass_fixture mode subtype has_bypass)
    set(name "bypass-${mode}")
    add_library(${name}_clap MODULE fixture.cpp)
    target_compile_definitions(${name}_clap PRIVATE
        FIXTURE_ID="org.example.${name}" FIXTURE_HAS_BYPASS=${has_bypass})
    target_link_libraries(${name}_clap PRIVATE clap)
    target_add_clap_configuration(TARGET ${name}_clap OUTPUT_NAME ${name}
        BUNDLE_IDENTIFIER "org.example.${name}.clap" BUNDLE_VERSION "1.0")

    add_library(${name}_auv2 MODULE)
    target_add_auv2_wrapper(TARGET ${name}_auv2 OUTPUT_NAME ${name}
        BUNDLE_IDENTIFIER "org.example.${name}.auv2" BUNDLE_VERSION "1.0"
        MANUFACTURER_NAME "Example" MANUFACTURER_CODE "XmpL"
        SUBTYPE_CODE "${subtype}" INSTRUMENT_TYPE "aumu"
        DICTIONARY_STREAM_FORMAT WRAPPER
        CLAP_TARGET_FOR_CONFIG ${name}_clap
        MACOS_EMBEDDED_CLAP_LOCATION "$<TARGET_BUNDLE_DIR:${name}_clap>")
    # Relinking refreshes the CLAP embedded by the component build.
    set_property(TARGET ${name}_auv2 APPEND PROPERTY LINK_DEPENDS
        "$<TARGET_FILE:${name}_clap>" "${bundle_config_stamp}")

    add_dependencies(bypass-property-probe ${name}_auv2)
    add_test(NAME ${name} COMMAND bypass-property-probe ${mode} "$<TARGET_BUNDLE_DIR:${name}_auv2>")
    set_tests_properties(${name} PROPERTIES TIMEOUT 10)
endfunction()

add_bypass_fixture(unsupported ByNo 0)
add_bypass_fixture(supported ByOk 1)

add_custom_target(check-bypass-property
    COMMAND ${CMAKE_COMMAND} -E compare_files
        "$<TARGET_FILE:bypass-unsupported_clap>"
        "$<TARGET_BUNDLE_DIR:bypass-unsupported_auv2>/Contents/PlugIns/bypass-unsupported.clap/Contents/MacOS/$<TARGET_FILE_NAME:bypass-unsupported_clap>"
    COMMAND ${CMAKE_COMMAND} -E compare_files
        "$<TARGET_FILE:bypass-supported_clap>"
        "$<TARGET_BUNDLE_DIR:bypass-supported_auv2>/Contents/PlugIns/bypass-supported.clap/Contents/MacOS/$<TARGET_FILE_NAME:bypass-supported_clap>"
    COMMAND ${CMAKE_CTEST_COMMAND} --test-dir "${CMAKE_CURRENT_BINARY_DIR}" -C "$<CONFIG>"
        -R "^bypass-(unsupported|supported)$" --output-on-failure
    DEPENDS bypass-property-probe
    USES_TERMINAL
    VERBATIM
)
