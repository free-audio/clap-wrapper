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
# Relink the component when its embedded CLAP changes.
set_property(TARGET musicdevice-test_auv2 APPEND PROPERTY LINK_DEPENDS
        "$<TARGET_FILE:musicdevice-test_clap>")

add_executable(musicdevice-key-zero musicdevice_endpoints.cpp)
target_link_libraries(musicdevice-key-zero PRIVATE clap "-framework AudioToolbox" "-framework CoreFoundation")
add_custom_target(check-musicdevice-key-zero
        COMMAND musicdevice-key-zero "$<TARGET_BUNDLE_DIR:musicdevice-test_auv2>" "$<TARGET_FILE_NAME:musicdevice-test_clap>"
        DEPENDS musicdevice-key-zero musicdevice-test_auv2
        VERBATIM
)

# The parameter list read on another thread while the plugin rescans.
add_library(parameterlist-test_clap MODULE parameter_list.cpp)
target_compile_definitions(parameterlist-test_clap PRIVATE PARAMETERLIST_FIXTURE)
target_link_libraries(parameterlist-test_clap PRIVATE clap clap-wrapper-extensions)
target_add_clap_configuration(TARGET parameterlist-test_clap
        OUTPUT_NAME "parameterlist-test"
        BUNDLE_IDENTIFIER "org.free-audio.parameterlist-test.clap"
        BUNDLE_VERSION "1.0"
)

add_library(parameterlist-test_auv2 MODULE)
target_add_auv2_wrapper(TARGET parameterlist-test_auv2
        CLAP_TARGET_FOR_CONFIG parameterlist-test_clap
        BUNDLE_IDENTIFIER "org.free-audio.parameterlist-test.auv2"
        BUNDLE_VERSION "1.0"
        MANUFACTURER_NAME "Free Audio"
        MANUFACTURER_CODE "FrAD"
        SUBTYPE_CODE "PaLs"
        INSTRUMENT_TYPE "aumu"
        MACOS_EMBEDDED_CLAP_LOCATION "$<TARGET_BUNDLE_DIR:parameterlist-test_clap>"
)
set_property(TARGET parameterlist-test_auv2 APPEND PROPERTY LINK_DEPENDS
        "$<TARGET_FILE:parameterlist-test_clap>")

add_executable(parameterlist parameter_list.cpp)
target_link_libraries(parameterlist PRIVATE clap "-framework AudioToolbox" "-framework CoreFoundation")
add_custom_target(check-parameterlist
        COMMAND parameterlist "$<TARGET_BUNDLE_DIR:parameterlist-test_auv2>" "$<TARGET_FILE_NAME:parameterlist-test_clap>"
        DEPENDS parameterlist parameterlist-test_auv2
        VERBATIM
)

# A state restore supersedes the parameter sets queued before it (#661).
add_library(staterestore-test_clap MODULE state_restore.cpp)
target_compile_definitions(staterestore-test_clap PRIVATE STATERESTORE_FIXTURE)
target_link_libraries(staterestore-test_clap PRIVATE clap)
target_add_clap_configuration(TARGET staterestore-test_clap
        OUTPUT_NAME "staterestore-test"
        BUNDLE_IDENTIFIER "org.free-audio.staterestore-test.clap"
        BUNDLE_VERSION "1.0"
)

add_library(staterestore-test_auv2 MODULE)
target_add_auv2_wrapper(TARGET staterestore-test_auv2
        CLAP_TARGET_FOR_CONFIG staterestore-test_clap
        BUNDLE_IDENTIFIER "org.free-audio.staterestore-test.auv2"
        BUNDLE_VERSION "1.0"
        MANUFACTURER_NAME "Free Audio"
        MANUFACTURER_CODE "FrAD"
        SUBTYPE_CODE "StRs"
        INSTRUMENT_TYPE "aumu"
        MACOS_EMBEDDED_CLAP_LOCATION "$<TARGET_BUNDLE_DIR:staterestore-test_clap>"
)
set_property(TARGET staterestore-test_auv2 APPEND PROPERTY LINK_DEPENDS
        "$<TARGET_FILE:staterestore-test_clap>")

add_executable(staterestore state_restore.cpp)
target_link_libraries(staterestore PRIVATE clap "-framework AudioToolbox" "-framework CoreFoundation")
add_custom_target(check-staterestore
        COMMAND staterestore "$<TARGET_BUNDLE_DIR:staterestore-test_auv2>" "$<TARGET_FILE_NAME:staterestore-test_clap>"
        DEPENDS staterestore staterestore-test_auv2
        VERBATIM
)
