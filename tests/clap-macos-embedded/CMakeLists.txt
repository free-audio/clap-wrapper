#
# THis is *actually* a test. You almost definitely dont need to consult this directory
#


project(clap-macos-embedded VERSION 0.9.0)

set(PRODUCT_NAME "Clap Macos Embedded")

add_library(${PROJECT_NAME}_clap MODULE
        distortion_clap.cpp
        distortion_clap_entry.cpp
)

target_link_libraries(${PROJECT_NAME}_clap PRIVATE clap clap-wrapper-extensions)

target_add_clap_configuration(TARGET ${PROJECT_NAME}_clap
        OUTPUT_NAME ${PROJECT_NAME}
        BUNDLE_IDENTIFIER "${PROJECT_NAME}.clap"
        BUNDLE_VERSION "1.0"
)

add_library(${PROJECT_NAME}_auv2 MODULE)
add_dependencies(${PROJECT_NAME}_auv2 ${PROJECT_NAME}_clap)

target_add_auv2_wrapper(
        TARGET ${PROJECT_NAME}_auv2
        OUTPUT_NAME "${PROJECT_NAME}"
        BUNDLE_IDENTIFIER "${PROJECT_NAME}.auv2"
        BUNDLE_VERSION "1.0"

        # This allows CMake to override the auv2 extension configuration
        # PREFER_CMAKE_AUV2_CONFIGURATION TRUE

        MANUFACTURER_NAME "Free Audio"
        MANUFACTURER_CODE "FRaD"
        SUBTYPE_CODE "qqsd"
        INSTRUMENT_TYPE "ffqq" # this is not a valid code, just here to test

        MACOS_EMBEDDED_CLAP_LOCATION "$<TARGET_BUNDLE_DIR:${PROJECT_NAME}_clap>"
)

function(add_classinfo_load_status_fixtures)
    # Both AU variants share a bundle name and are loaded from the build tree.
    set(CLAP_WRAPPER_COPY_AFTER_BUILD OFF)

    add_library(classinfo-load-status-clap MODULE classinfo_load_status.cpp)
    target_compile_definitions(classinfo-load-status-clap PRIVATE CLASSINFO_LOAD_STATUS_CLAP)
    target_link_libraries(classinfo-load-status-clap PRIVATE clap)
    target_add_clap_configuration(TARGET classinfo-load-status-clap
            OUTPUT_NAME classinfo-load-status
            BUNDLE_IDENTIFIER "org.free-audio.classinfo-load-status.clap"
            BUNDLE_VERSION "1.0"
    )

    foreach(format IN ITEMS WRAPPER JUCE)
        set(component classinfo-load-status-${format})
        add_library(${component} MODULE)
        set_target_properties(${component} PROPERTIES
                LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${format}")
        target_add_auv2_wrapper(TARGET ${component}
                OUTPUT_NAME classinfo-load-status
                BUNDLE_IDENTIFIER "org.free-audio.classinfo-load-status.${format}"
                BUNDLE_VERSION "1.0"
                MANUFACTURER_NAME "Free Audio"
                MANUFACTURER_CODE "FrAD"
                SUBTYPE_CODE "ClSt"
                INSTRUMENT_TYPE "aumu"
                DICTIONARY_STREAM_FORMAT ${format}
                MACOS_EMBEDDED_CLAP_LOCATION "$<TARGET_BUNDLE_DIR:classinfo-load-status-clap>"
        )
        add_dependencies(${component}-build-helper classinfo-load-status-clap)
    endforeach()
endfunction()

add_classinfo_load_status_fixtures()

add_executable(classinfo-load-status-test classinfo_load_status.cpp)
target_link_libraries(classinfo-load-status-test PRIVATE "-framework AudioToolbox" "-framework CoreFoundation")
add_dependencies(classinfo-load-status-test classinfo-load-status-WRAPPER classinfo-load-status-JUCE)

add_custom_target(check-classinfo-load-status
        COMMAND classinfo-load-status-test "$<TARGET_BUNDLE_DIR:classinfo-load-status-WRAPPER>" WRAPPER
        COMMAND classinfo-load-status-test "$<TARGET_BUNDLE_DIR:classinfo-load-status-JUCE>" JUCE
        DEPENDS classinfo-load-status-test
        VERBATIM
)
