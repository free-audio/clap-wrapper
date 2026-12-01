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

# Build a silent instrument and exercise the embedded wrapper through the public AudioUnit API.
add_library(musicdevice-test_clap MODULE musicdevice_endpoints.cpp)
target_compile_definitions(musicdevice-test_clap PRIVATE MUSICDEVICE_FIXTURE)
target_link_libraries(musicdevice-test_clap PRIVATE clap)
target_add_clap_configuration(TARGET musicdevice-test_clap
        OUTPUT_NAME "musicdevice-test"
        BUNDLE_IDENTIFIER "org.free-audio.musicdevice-test.clap"
        BUNDLE_VERSION "1.0"
)

add_library(musicdevice-test_auv2 MODULE)
target_add_auv2_wrapper(TARGET musicdevice-test_auv2
        CLAP_TARGET_FOR_CONFIG musicdevice-test_clap
        BUNDLE_IDENTIFIER "org.free-audio.musicdevice-test.auv2"
        BUNDLE_VERSION "1.0"
        MANUFACTURER_NAME "Free Audio"
        MANUFACTURER_CODE "FrAD"
        SUBTYPE_CODE "MdNt"
        INSTRUMENT_TYPE "aumu"
        MACOS_EMBEDDED_CLAP_LOCATION "$<TARGET_BUNDLE_DIR:musicdevice-test_clap>"
)
# CMake regeneration rewrites the component plist. Relink to restore its registration metadata.
set(musicdevice_bundle_config_stamp "${CMAKE_CURRENT_BINARY_DIR}/musicdevice-bundle-config.stamp")
file(TOUCH "${musicdevice_bundle_config_stamp}")
# Relinking also refreshes the embedded CLAP when its executable changes.
set_property(TARGET musicdevice-test_auv2 APPEND PROPERTY LINK_DEPENDS
        "$<TARGET_FILE:musicdevice-test_clap>" "${musicdevice_bundle_config_stamp}")

add_executable(musicdevice-upper-pitch musicdevice_endpoints.cpp)
target_link_libraries(musicdevice-upper-pitch PRIVATE clap "-framework AudioToolbox" "-framework CoreFoundation")
add_custom_target(check-musicdevice-upper-pitch
        COMMAND ${CMAKE_COMMAND} -E compare_files
                "$<TARGET_FILE:musicdevice-test_clap>"
                "$<TARGET_BUNDLE_DIR:musicdevice-test_auv2>/Contents/PlugIns/musicdevice-test.clap/Contents/MacOS/$<TARGET_FILE_NAME:musicdevice-test_clap>"
        COMMAND musicdevice-upper-pitch "$<TARGET_BUNDLE_DIR:musicdevice-test_auv2>" "$<TARGET_FILE_NAME:musicdevice-test_clap>"
        DEPENDS musicdevice-upper-pitch musicdevice-test_auv2
        VERBATIM
)
