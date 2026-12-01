# The initial version of 'clap first' cmake support in a simple wrapper. This is subject
# to some syntactic change as we move the wrapper ahead, but the semantics and actions are
# stable.
#
# For examples see `tests/clap-first-example` or `https://github.com/baconpaul/six-sines`
#



# make_clapfirst_plugins assembles plugins in all formats - CLAP, VST3, AUv2, Standalone etc
# from two assets you provide. The first is a static library which contains symbols for the
# functions clap_init, clap_deinit, and clap_getfactory, named whatever you want. This is
# where 99.99% of your development will be. The second is a single c++ file which generates
# a clap_entry structure with the three functions provided in your static library.
#
# make_clap_first then assembles a clap, vst3, auv2 etc by recompiling the clap entry
# tiny file for each plugin format and introducing it to the plugin protocl, either by
# direct export with the clap or by other methods with the other formats. This assembled
# wrapper then links to your static library for your functions.
#
# This means in practice you just write a clap, but write it as a static lib not a dynamic
# lib, introduce a small fragment of c++ to make an export, and voila, you have all the formats
# in self contained standalone assembled items.

function(make_clapfirst_plugins)
    set(oneValueArgs
            TARGET_NAME   # name of the output target. It will be postpended _clap, _vst3, _all
            IMPL_TARGET   # name of the target you set up with your static library

            OUTPUT_NAME   # output name of your CLAP, VST3, etc...

            ENTRY_SOURCE  # source file of the small cpp with the export directives and link to init

            BUNDLE_IDENTIFIER  # macos bundle identifier and builds
            BUNDLE_VERSION

            COPY_AFTER_BUILD # If true, on mac and lin the clap/vst3/etc... will install locally

            STANDALONE_MACOS_ICON # Icons for standalone
            STANDALONE_WINDOWS_ICON

            # the macOS app category of the standalone and of the AUv3's host app
            # (MACOS_APP_CATEGORY); public.app-category.music if not given
            STANDALONE_MACOS_APP_CATEGORY

            # what a standalone's window shows before the plugin's gui exists (WINDOW_SIZE,
            # BACKGROUND_COLOR, SPLASH_IMAGE, SPLASH_IMAGE_SCALE of target_add_standalone_wrapper)
            STANDALONE_WINDOW_SIZE
            STANDALONE_BACKGROUND_COLOR
            STANDALONE_SPLASH_IMAGE
            STANDALONE_SPLASH_IMAGE_SCALE

            WINDOWS_FOLDER_VST3 # True for a filder, false for single file (default)

            ASSET_OUTPUT_DIRECTORY
            RESOURCE_DIRECTORY # Entire directory to be copied into a bundle/folder's resources

            AUV2_MANUFACTURER_NAME # The AUV2 info. If absent we will probe the CLAP for the
            AUV2_MANUFACTURER_CODE # auv2 extension
            AUV2_SUBTYPE_CODE
            AUV2_INSTRUMENT_TYPE

            AUV3_ENTITLEMENTS          # optional, passed on to target_add_auv3_wrapper as ENTITLEMENTS
            AUV3_INFO_PLIST_ADDITIONS  # optional, passed on as INFO_PLIST_ADDITIONS
    )
    set(multiValueArgs
            PLUGIN_FORMATS   # A list of plugin formats, "CLAP" "VST3" "AUV2" "AAX"
            STANDALONE_CONFIGURATIONS # standalone configuration. This is a list of target names and clap ids
            STANDALONE_URL_SCHEMES # url schemes a link opens every standalone with (URL_SCHEMES)
    )
    set(options
            STANDALONE_NO_MICROPHONE # macOS: no microphone usage text in the standalones (NO_MICROPHONE)
    )
    cmake_parse_arguments(C1ST "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN} )

    if (DEFINED C1ST_COPY_AFTER_BUILD)
        set(CLAP_WRAPPER_COPY_AFTER_BUILD ${C1ST_COPY_AFTER_BUILD})
    endif()

    if (NOT DEFINED C1ST_TARGET_NAME)
        message(FATAL_ERROR "clap-wrapper: make_clapfirst_plugins requires TARGET_NAME")
    endif()

    if (NOT DEFINED C1ST_WINDOWS_FOLDER_VST3)
        set(C1ST_WINDOWS_FOLDER_VST3 FALSE)
    endif()

    if (NOT DEFINED C1ST_RESOURCE_DIRECTORY)
        set(C1ST_RESOURCE_DIRECTORY "")
    endif()

    if (NOT DEFINED C1ST_PLUGIN_FORMATS)
        message(STATUS "clap-wrapper: no formats given to clapfirst. Turning them all on")
        if (ANY_WASM_TOOLCHAIN)
            set(C1ST_PLUGIN_FORMATS WCLAP)
        else()
            # AUV3 is not in the default list: the AUv3 appex can only be
            # produced by the Xcode generator, so it is explicit opt-in.
            set(C1ST_PLUGIN_FORMATS CLAP VST3 AUV2 AAX)
        endif()
    endif()

    if(ANY_WASM_TOOLCHAIN)
        set(BUILD_CLAP -1)
        set(BUILD_VST3 -1)
        set(BUILD_AUV2 -1)
        set(BUILD_AUV3 -1)
        set(BUILD_AAX -1)
        list(FIND C1ST_PLUGIN_FORMATS "WCLAP" BUILD_WCLAP)
    else()
        list(FIND C1ST_PLUGIN_FORMATS "CLAP" BUILD_CLAP)
        list(FIND C1ST_PLUGIN_FORMATS "VST3" BUILD_VST3)
        list(FIND C1ST_PLUGIN_FORMATS "AUV2" BUILD_AUV2)
        list(FIND C1ST_PLUGIN_FORMATS "AUV3" BUILD_AUV3)
        list(FIND C1ST_PLUGIN_FORMATS "AAX" BUILD_AAX)
        set(BUILD_WCLAP -1)

        if (${BUILD_CLAP} EQUAL -1)
            message(FATAL_ERROR "You must build a clap when making clap-first")
        endif()
    endif()

    if (NOT DEFINED C1ST_IMPL_TARGET)
        message(FATAL_ERROR "clap-wrapper: make_clapfirst_plugins requires IMPL_TARGET")
    endif()

    if (NOT DEFINED C1ST_ENTRY_SOURCE)
        message(FATAL_ERROR "clap-wrapper: make_clapfirst_plugins requires ENTRY_SOURCE")
    endif()

    if (NOT DEFINED C1ST_OUTPUT_NAME)
        message(STATUS "clap-wrapper: Defaulting clap first output name to ${C1ST_TARGET_NAME}")
        set(C1ST_OUTPUT_NAME ${C1ST_TARGET_NAME})
    endif()

    if (NOT DEFINED C1ST_BUNDLE_IDENTIFIER)
        message(STATUS "clap-wrapper: Defaulting clap first bundle identifier to clapfirst.${C1ST_TARGET_NAME}")
        set(C1ST_BUNDLE_IDENTIFIER "clapfirst.${C1ST_TARGET_NAME}")
    endif()

    if (NOT DEFINED C1ST_BUNDLE_VERSION)
        message(STATUS "clap-wrapper: Defaulting clap first version to ${PROJECT_VERSION}")
        set(C1ST_BUNDLE_VERSION "${PROJECT_VERSION}")
    endif()

    set(ALL_TARGET ${C1ST_TARGET_NAME}_all)
    add_custom_target(${ALL_TARGET})

    if (${BUILD_CLAP} GREATER -1)
        message(STATUS "clap-wrapper: ClapFirst is making a CLAP")
        set(CLAP_TARGET ${C1ST_TARGET_NAME}_clap)
        add_library(${CLAP_TARGET} MODULE ${C1ST_ENTRY_SOURCE})
        target_link_libraries(${CLAP_TARGET} PRIVATE ${C1ST_IMPL_TARGET})
        target_add_clap_configuration(TARGET ${CLAP_TARGET}
                OUTPUT_NAME ${C1ST_OUTPUT_NAME}
                BUNDLE_IDENTIFIER "${C1ST_BUNDLE_IDENTIFIER}.clap"
                BUNDLE_VERSION "${C1ST_BUNDLE_VERSION}"
                RESOURCE_DIRECTORY "${C1ST_RESOURCE_DIRECTORY}"
        )
        if (DEFINED C1ST_ASSET_OUTPUT_DIRECTORY)
            if (NOT WIN32)
                set_target_properties(${CLAP_TARGET} PROPERTIES
                        LIBRARY_OUTPUT_DIRECTORY ${C1ST_ASSET_OUTPUT_DIRECTORY})
            else ()
                set_target_properties(${CLAP_TARGET} PROPERTIES
                        LIBRARY_OUTPUT_DIRECTORY "${C1ST_ASSET_OUTPUT_DIRECTORY}/CLAP")
            endif()
        endif()
        set_target_properties(${CLAP_TARGET} PROPERTIES BUNDLE TRUE MACOSX_BUNDLE TRUE)

        add_dependencies(${ALL_TARGET} ${CLAP_TARGET})
    endif()

    if (${BUILD_VST3} GREATER -1)
        message(STATUS "clap-wrapper: ClapFirst is making a VST3")

        set(VST3_TARGET ${C1ST_TARGET_NAME}_vst3)
        add_library(${VST3_TARGET} MODULE)
        target_sources(${VST3_TARGET} PRIVATE ${C1ST_ENTRY_SOURCE})
        target_link_libraries(${VST3_TARGET} PRIVATE ${C1ST_IMPL_TARGET})
        set(vod "")
        if (DEFINED C1ST_ASSET_OUTPUT_DIRECTORY)
            if (NOT WIN32)
                set(vod "${C1ST_ASSET_OUTPUT_DIRECTORY}")
            else ()
                set(vod "${C1ST_ASSET_OUTPUT_DIRECTORY}/VST3")
            endif()
        endif()
        target_add_vst3_wrapper(TARGET ${VST3_TARGET}
                OUTPUT_NAME "${C1ST_OUTPUT_NAME}"
                BUNDLE_IDENTIFIER "${C1ST_BUNDLE_IDENTIFIER}.vst3"
                BUNDLE_VERSION "${C1ST_BUNDLE_VERSION}"
                ASSET_OUTPUT_DIRECTORY "${vod}"
                WINDOWS_FOLDER_VST3 ${C1ST_WINDOWS_FOLDER_VST3}
                RESOURCE_DIRECTORY "${C1ST_RESOURCE_DIRECTORY}"
        )

        add_dependencies(${ALL_TARGET} ${VST3_TARGET})
    endif()

    if (APPLE AND ${BUILD_AUV2} GREATER -1)
        message(STATUS "clap-wrapper: ClapFirst is making a AUv2")
        set(AUV2_TARGET ${C1ST_TARGET_NAME}_auv2)
        add_library(${AUV2_TARGET} MODULE)
        target_sources(${AUV2_TARGET} PRIVATE ${C1ST_ENTRY_SOURCE})
        target_link_libraries(${AUV2_TARGET} PRIVATE ${C1ST_IMPL_TARGET})
        if (DEFINED C1ST_AUV2_MANUFACTURER_CODE)
            target_add_auv2_wrapper(
                    TARGET ${AUV2_TARGET}
                    OUTPUT_NAME "${C1ST_OUTPUT_NAME}"
                    BUNDLE_IDENTIFIER "${C1ST_BUNDLE_IDENTIFIER}.auv2"
                    BUNDLE_VERSION "${C1ST_BUNDLE_VERSION}"
                    RESOURCE_DIRECTORY "${C1ST_RESOURCE_DIRECTORY}"

                    MANUFACTURER_NAME "${C1ST_AUV2_MANUFACTURER_NAME}"
                    MANUFACTURER_CODE "${C1ST_AUV2_MANUFACTURER_CODE}"
                    SUBTYPE_CODE "${C1ST_AUV2_SUBTYPE_CODE}"
                    INSTRUMENT_TYPE "${C1ST_AUV2_INSTRUMENT_TYPE}"
            )
        else()
            target_add_auv2_wrapper(
                    TARGET ${AUV2_TARGET}
                    OUTPUT_NAME "${C1ST_OUTPUT_NAME}"
                    BUNDLE_IDENTIFIER "${C1ST_BUNDLE_IDENTIFIER}.auv2"
                    BUNDLE_VERSION "${C1ST_BUNDLE_VERSION}"
                    RESOURCE_DIRECTORY "${C1ST_RESOURCE_DIRECTORY}"

                    CLAP_TARGET_FOR_CONFIG "${CLAP_TARGET}"
            )
        endif()

        if (DEFINED C1ST_ASSET_OUTPUT_DIRECTORY)
            set_target_properties(${AUV2_TARGET} PROPERTIES
                    LIBRARY_OUTPUT_DIRECTORY ${C1ST_ASSET_OUTPUT_DIRECTORY})
        endif()

        add_dependencies(${ALL_TARGET} ${AUV2_TARGET})
    endif()

    if (APPLE AND ${BUILD_AUV3} GREATER -1)
        message(STATUS "clap-wrapper: ClapFirst is making an AUv3")
        set(AUV3_TARGET ${C1ST_TARGET_NAME}_auv3)
        add_executable(${AUV3_TARGET})
        target_sources(${AUV3_TARGET} PRIVATE ${C1ST_ENTRY_SOURCE})
        target_link_libraries(${AUV3_TARGET} PRIVATE ${C1ST_IMPL_TARGET})
        # The clap entry is statically linked into the appex via ENTRY_SOURCE,
        # so wire the wrapper directly to that symbol instead of relying on
        # CFBundle-based self-resolution of an MH_EXECUTE binary at runtime.
        target_compile_definitions(${AUV3_TARGET} PRIVATE STATICALLY_LINKED_CLAP_ENTRY=1)
        set(_c1st_auv3_extra_args "")
        if (DEFINED C1ST_AUV3_ENTITLEMENTS)
            list(APPEND _c1st_auv3_extra_args ENTITLEMENTS "${C1ST_AUV3_ENTITLEMENTS}")
        endif()
        if (DEFINED C1ST_AUV3_INFO_PLIST_ADDITIONS)
            list(APPEND _c1st_auv3_extra_args INFO_PLIST_ADDITIONS "${C1ST_AUV3_INFO_PLIST_ADDITIONS}")
        endif()
        if (DEFINED C1ST_AUV2_MANUFACTURER_CODE)
            target_add_auv3_wrapper(
                    TARGET ${AUV3_TARGET}
                    OUTPUT_NAME "${C1ST_OUTPUT_NAME}"
                    BUNDLE_IDENTIFIER "${C1ST_BUNDLE_IDENTIFIER}.auv3"
                    BUNDLE_VERSION "${C1ST_BUNDLE_VERSION}"
                    RESOURCE_DIRECTORY "${C1ST_RESOURCE_DIRECTORY}"

                    ${_c1st_auv3_extra_args}

                    MANUFACTURER_NAME "${C1ST_AUV2_MANUFACTURER_NAME}"
                    MANUFACTURER_CODE "${C1ST_AUV2_MANUFACTURER_CODE}"
                    SUBTYPE_CODE "${C1ST_AUV2_SUBTYPE_CODE}"
                    INSTRUMENT_TYPE "${C1ST_AUV2_INSTRUMENT_TYPE}"
            )
        else()
            target_add_auv3_wrapper(
                    TARGET ${AUV3_TARGET}
                    OUTPUT_NAME "${C1ST_OUTPUT_NAME}"
                    BUNDLE_IDENTIFIER "${C1ST_BUNDLE_IDENTIFIER}.auv3"
                    BUNDLE_VERSION "${C1ST_BUNDLE_VERSION}"
                    RESOURCE_DIRECTORY "${C1ST_RESOURCE_DIRECTORY}"

                    ${_c1st_auv3_extra_args}

                    CLAP_TARGET_FOR_CONFIG "${CLAP_TARGET}"
            )
        endif()

        if (DEFINED C1ST_ASSET_OUTPUT_DIRECTORY)
            # The appex is an add_executable bundle — executables honor
            # RUNTIME_OUTPUT_DIRECTORY (LIBRARY_OUTPUT_DIRECTORY is ignored
            # and the .appex would miss the assets directory).
            set_target_properties(${AUV3_TARGET} PROPERTIES
                    RUNTIME_OUTPUT_DIRECTORY ${C1ST_ASSET_OUTPUT_DIRECTORY})
        endif()

        add_dependencies(${ALL_TARGET} ${AUV3_TARGET})

        # AUv3 Standalone host app (embeds the .appex). macOS only:
        # target_add_auv3_standalone_wrapper is the AppKit host — on iOS the
        # separate target_add_auv3_standalone_ios_wrapper applies, which a
        # consuming project wires up itself (it involves signing decisions).
        if (DEFINED C1ST_AUV2_MANUFACTURER_CODE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
            set(AUV3SA_TARGET ${C1ST_TARGET_NAME}_auv3_standalone)
            message(STATUS "clap-wrapper: ClapFirst is making an AUv3 Standalone")
            add_executable(${AUV3SA_TARGET})
            target_add_auv3_standalone_wrapper(
                    TARGET ${AUV3SA_TARGET}
                    OUTPUT_NAME "${C1ST_OUTPUT_NAME} AUv3"
                    BUNDLE_IDENTIFIER "${C1ST_BUNDLE_IDENTIFIER}.auv3standalone"
                    BUNDLE_VERSION "${C1ST_BUNDLE_VERSION}"
                    AUV3_TARGET ${AUV3_TARGET}
                    AU_TYPE "${C1ST_AUV2_INSTRUMENT_TYPE}"
                    AU_SUBTYPE "${C1ST_AUV2_SUBTYPE_CODE}"
                    AU_MANUFACTURER "${C1ST_AUV2_MANUFACTURER_CODE}"
                    MACOS_ICON "${C1ST_STANDALONE_MACOS_ICON}"
                    MACOS_APP_CATEGORY "${C1ST_STANDALONE_MACOS_APP_CATEGORY}"
            )

            if (DEFINED C1ST_ASSET_OUTPUT_DIRECTORY)
                set_target_properties(${AUV3SA_TARGET} PROPERTIES
                        RUNTIME_OUTPUT_DIRECTORY ${C1ST_ASSET_OUTPUT_DIRECTORY})
            endif()

            add_dependencies(${ALL_TARGET} ${AUV3SA_TARGET})
        endif()
    endif()

    ## ----------------------
     if (CLAP_WRAPPER_CAN_BUILD_AAX AND ${BUILD_AAX} GREATER -1)
        message(STATUS "clap-wrapper: ClapFirst is making an AAX")

        set(AAX_TARGET ${C1ST_TARGET_NAME}_aax)
        add_library(${AAX_TARGET} MODULE)
        target_sources(${AAX_TARGET} PRIVATE ${C1ST_ENTRY_SOURCE})
        target_link_libraries(${AAX_TARGET} PRIVATE ${C1ST_IMPL_TARGET})
        set(vod "")
        if (DEFINED C1ST_ASSET_OUTPUT_DIRECTORY)
            if (NOT WIN32)
                set(vod "${C1ST_ASSET_OUTPUT_DIRECTORY}")
            else ()
                set(vod "${C1ST_ASSET_OUTPUT_DIRECTORY}/AAX")
            endif()
        endif()
        target_add_aax_wrapper(TARGET ${AAX_TARGET}
                OUTPUT_NAME "${C1ST_OUTPUT_NAME}"
                BUNDLE_IDENTIFIER "${C1ST_BUNDLE_IDENTIFIER}.aaxplugin"
                BUNDLE_VERSION "${C1ST_BUNDLE_VERSION}"
                ASSET_OUTPUT_DIRECTORY "${vod}"
                
                RESOURCE_DIRECTORY "${C1ST_RESOURCE_DIRECTORY}"
        )

        add_dependencies(${ALL_TARGET} ${AAX_TARGET})
    endif()

    if (${BUILD_WCLAP} GREATER -1)
        message(STATUS "clap-wrapper: ClapFirst is making a WCLAP")
        set(WCLAP_TARGET ${C1ST_TARGET_NAME}_wclap)
        add_executable(${WCLAP_TARGET} ${C1ST_ENTRY_SOURCE})
        target_link_libraries(${WCLAP_TARGET} PRIVATE ${C1ST_IMPL_TARGET})
        target_add_wclap_configuration(TARGET ${WCLAP_TARGET}
                OUTPUT_NAME ${C1ST_OUTPUT_NAME}
                RESOURCE_DIRECTORY "${C1ST_RESOURCE_DIRECTORY}"
        )
        if (DEFINED C1ST_ASSET_OUTPUT_DIRECTORY)
            # set the RUNTIME path because module.wasm are built as binaries (dynamic libraries for WASM aren't well-defined)
            if (NOT WIN32)
                set_target_properties(${WCLAP_TARGET} PROPERTIES
                        RUNTIME_OUTPUT_DIRECTORY ${C1ST_ASSET_OUTPUT_DIRECTORY}/${C1ST_OUTPUT_NAME}.wclap)
            else ()
                set_target_properties(${WCLAP_TARGET} PROPERTIES
                        RUNTIME_OUTPUT_DIRECTORY "${C1ST_ASSET_OUTPUT_DIRECTORY}/WCLAP/${C1ST_OUTPUT_NAME}.wclap")
            endif()
        endif()

        if (EMSCRIPTEN)
            target_compile_options(${C1ST_IMPL_TARGET} PUBLIC -msimd128 --no-entry)
            target_compile_options(${WCLAP_TARGET} PUBLIC -msimd128 --no-entry)
            target_link_options(${WCLAP_TARGET} PUBLIC -msimd128 -sSTANDALONE_WASM --no-entry -sEXPORTED_FUNCTIONS=_clap_entry,_malloc -sINITIAL_MEMORY=512kb -sALLOW_MEMORY_GROWTH=1 -sALLOW_TABLE_GROWTH=1 -sPURE_WASI --export-table)
        else()
            target_compile_options(${C1ST_IMPL_TARGET} PUBLIC -msimd128 -fno-exceptions)
            target_compile_options(${WCLAP_TARGET} PUBLIC -msimd128 -fno-exceptions)
            target_link_options(${WCLAP_TARGET} PUBLIC -mexec-model=reactor -Wl,--max-memory=2147483648,--export-table,--growable-table,--export=malloc,--export=clap_entry)
        endif()

        add_dependencies(${ALL_TARGET} ${WCLAP_TARGET})
    endif()

    if (NOT ANY_WASM_TOOLCHAIN AND DEFINED C1ST_STANDALONE_CONFIGURATIONS)
        list(LENGTH C1ST_STANDALONE_CONFIGURATIONS salen)
        math(EXPR NUMSA "${salen}/3 - 1")

        if (${NUMSA} GREATER -1)
            foreach(SA_INDEX RANGE 0 ${NUMSA})
                math(EXPR start "${SA_INDEX}*3")
                math(EXPR end "${SA_INDEX}*3 + 3")
                message(STATUS "${start} ${end} ${NUMSA} ${SA_INDEX}")
                list(SUBLIST C1ST_STANDALONE_CONFIGURATIONS ${start} ${end} thissa)

                message(STATUS "${thissa}")
                list(GET thissa 0 postfix)
                list(GET thissa 1 saname)
                list(GET thissa 2 clapid)

                set(SATARG "${C1ST_TARGET_NAME}_${postfix}")
                message(STATUS "clap-wrapper: clapfirst standalone generating ${SATARG} -> ${saname}")
                add_executable(${SATARG})
                target_sources(${SATARG} PRIVATE ${C1ST_ENTRY_SOURCE})
                target_link_libraries(${SATARG} PRIVATE ${C1ST_IMPL_TARGET})
                set(sa_no_microphone "")
                if (C1ST_STANDALONE_NO_MICROPHONE)
                    set(sa_no_microphone NO_MICROPHONE)
                endif()
                target_add_standalone_wrapper(TARGET ${SATARG}
                        OUTPUT_NAME "${saname}"
                        STATICALLY_LINKED_CLAP_ENTRY TRUE
                        PLUGIN_ID "${clapid}"
                        BUNDLE_IDENTIFIER "${C1ST_BUNDLE_IDENTIFIER}.standalone"
                        MACOS_ICON "${C1ST_STANDALONE_MACOS_ICON}"
                        MACOS_APP_CATEGORY "${C1ST_STANDALONE_MACOS_APP_CATEGORY}"
                        WINDOWS_ICON "${C1ST_STANDALONE_WINDOWS_ICON}"
                        RESOURCE_DIRECTORY "${C1ST_RESOURCE_DIRECTORY}"
                        BUNDLE_VERSION "${C1ST_BUNDLE_VERSION}"
                        URL_SCHEMES ${C1ST_STANDALONE_URL_SCHEMES}
                        WINDOW_SIZE "${C1ST_STANDALONE_WINDOW_SIZE}"
                        BACKGROUND_COLOR "${C1ST_STANDALONE_BACKGROUND_COLOR}"
                        SPLASH_IMAGE "${C1ST_STANDALONE_SPLASH_IMAGE}"
                        SPLASH_IMAGE_SCALE "${C1ST_STANDALONE_SPLASH_IMAGE_SCALE}"
                        ${sa_no_microphone}
                )
                if (DEFINED C1ST_ASSET_OUTPUT_DIRECTORY)
                    if (NOT WIN32)
                        set_target_properties(${SATARG} PROPERTIES
                                RUNTIME_OUTPUT_DIRECTORY ${C1ST_ASSET_OUTPUT_DIRECTORY})
                    else()
                        set_target_properties(${SATARG} PROPERTIES
                                RUNTIME_OUTPUT_DIRECTORY "${C1ST_ASSET_OUTPUT_DIRECTORY}/Standalone-${SATARG}")
                    endif()
                endif()

                add_dependencies(${ALL_TARGET} ${SATARG})

            endforeach ()
        endif()
    endif()

endfunction(make_clapfirst_plugins)
