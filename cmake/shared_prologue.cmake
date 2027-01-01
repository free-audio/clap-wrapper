
function (guarantee_cpm)
    if (NOT DEFINED CPMAddPackage)
        message(STATUS "clap-wrapper: including CPM")
        include(${CLAP_WRAPPER_CMAKE_CURRENT_SOURCE_DIR}/cmake/external/CPM.cmake)
    endif()
endfunction(guarantee_cpm)

# this is a check if a platform can properly build AAX at all.
# So this is either MacOS or Windows, but only with MSVC
function(can_build_aax result)

    set(${result} FALSE PARENT_SCOPE)

    if (APPLE)
        set(${result} TRUE PARENT_SCOPE)
        return()
    endif()

    if (WIN32 AND NOT MINGW)
        string(TOUPPER "${CMAKE_SYSTEM_PROCESSOR}" _processor)
        string(TOUPPER "${CMAKE_GENERATOR_PLATFORM}" _platform)

        # Exclude Windows ARM, ARM64EC included
        if (_processor MATCHES "^(ARM|ARM64|ARM64EC|AARCH64)$")
            return()
        endif()
        if (_platform MATCHES "^(ARM|ARM64|ARM64EC|AARCH64)$")
            return()
        endif()
        # AAX on Windows is x64 only. CMAKE_SYSTEM_PROCESSOR is the host's
        # when not cross-compiling, and the generator platform is empty with
        # Ninja, so also check what MSVC targets (x64, X86, ARM64, ARM64EC).
        if (MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID
            AND NOT CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
            return()
        endif()
        # Exclude ClangCL
        if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
            message("STATUS: clap-wrapper: ignoring Windows Clang")
            return()
        endif()
        # Exclude plain Clang on Windows
        if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
            message("STATUS: clap-wrapper: ignoring Windows Clang")
            return()
        endif()
        # Exclude GCC on Windows (non-MinGW GCC edge case)
        if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            message("STATUS: clap-wrapper: ignoring Windows GCC")
            return()
        endif()

        set(${result} TRUE PARENT_SCOPE)
    endif()
endfunction(can_build_aax)

can_build_aax(CLAP_WRAPPER_CAN_BUILD_AAX)
if (NOT PROJECT_IS_TOP_LEVEL)
    # the wrapper functions run in the parent's scope, so hand it the result
    set(CLAP_WRAPPER_CAN_BUILD_AAX ${CLAP_WRAPPER_CAN_BUILD_AAX} PARENT_SCOPE)
endif()

if (CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    set(EMSCRIPTEN 1)
endif()

if (EMSCRIPTEN OR ("${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "wasm32") OR ("${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "wasm64"))
    set(ANY_WASM_TOOLCHAIN 1 PARENT_SCOPE)
endif()

if (ANY_WASM_TOOLCHAIN)
    set(CLAP_WRAPPER_PLATFORM "EMS" CACHE STRING "Clap Wrapper Platform: WebAssembly")
elseif (APPLE)
    set(CLAP_WRAPPER_PLATFORM "MAC" CACHE STRING "Clap Wrapper Platform: MAC")
elseif(UNIX)
    set(CLAP_WRAPPER_PLATFORM "LIN" CACHE STRING "Clap Wrapper Platform: Linux")
elseif(WIN32)
    set(CLAP_WRAPPER_PLATFORM "WIN" CACHE STRING "Clap Wrapper Platform: Windows")
endif()


# Setup a filesystem replacement on apple
# deployment targets below 10.15 do not support std::filesystem
if (APPLE)
    add_library(macos_filesystem_support INTERFACE)
    # Empty is the SDK's default, 10.15 or later in any SDK that builds this project. CMake
    # defines the variable empty on Apple, so a parent project that sets no target lands here.
    if (("${CMAKE_OSX_DEPLOYMENT_TARGET}" STREQUAL "") OR ("${CMAKE_OSX_DEPLOYMENT_TARGET}" VERSION_GREATER_EQUAL "10.15"))
        message(STATUS "cmake-wrapper: using std::filesystem as macOS deployment it ${CMAKE_OSX_DEPLOYMENT_TARGET}; using std::filesystem")
        target_compile_definitions(macos_filesystem_support INTERFACE -DMACOS_USE_STD_FILESYSTEM)
    else()
        guarantee_cpm()
        message(STATUS "cmake-wrapper: Downloading Gulrak Filesystem as a macOS deployment ${CMAKE_OSX_DEPLOYMENT_TARGET} < 10.15 stub")
        CPMAddPackage("gh:gulrak/filesystem#v1.5.14")
        target_link_libraries(macos_filesystem_support INTERFACE ghc_filesystem)
        target_compile_definitions(macos_filesystem_support INTERFACE -DMACOS_USE_GHC_FILESYSTEM)
    endif()
endif()


# Compiler options for warnings, errors etc
add_library(clap-wrapper-compile-options INTERFACE)
add_library(clap-wrapper-compile-options-public INTERFACE)
target_link_libraries(clap-wrapper-compile-options INTERFACE clap-wrapper-compile-options-public)

# The wrapper sources need C++17 - std::filesystem, if-initializers - and carry that requirement
# themselves rather than leaving it to whoever is building them. The top-level CMakeLists sets
# CMAKE_CXX_STANDARD, but only when it *is* the top level, so a project that reaches the wrapper
# through add_subdirectory got no floor at all and failed in clap_proxy.cpp and
# preset_discovery.cpp against a generator default older than 17 - Xcode's, for one, which is how
# this surfaced while following docs/ios.md.
#
# A floor, not a pin: a consumer building at 20 stays at 20. It only raises a build that was
# below 17, which was never a configuration this project supported.
target_compile_features(clap-wrapper-compile-options-public INTERFACE cxx_std_17)

if (WIN32)
    # windows.h defines min and max as macros, which breaks std::min and std::max
    target_compile_definitions(clap-wrapper-compile-options INTERFACE NOMINMAX)
endif()

# This is useful for debugging cmake link problems2
# target_compile_definitions(clap-wrapper-compile-options INTERFACE -DTHIS_BUILD_USED_CLAP_WRAPPER_COMPILE_OPTIONS=1)
# target_compile_definitions(clap-wrapper-compile-options-public INTERFACE -DTHIS_BUILD_USED_CLAP_WRAPPER_COMPILE_OPTIONS_PUBLIC=1)
add_library(clap-wrapper-sanitizer-options INTERFACE)

target_compile_options(clap-wrapper-compile-options-public INTERFACE -D${CLAP_WRAPPER_PLATFORM}=1 -DCLAP_WRAPPER_VERSION="${CLAP_WRAPPER_VERSION}")
if (APPLE)
    target_link_libraries(clap-wrapper-compile-options-public INTERFACE macos_filesystem_support)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU" AND (NOT (CMAKE_CXX_COMPILER_FRONTEND_VARIANT MATCHES "MSVC")))
    message(STATUS "clap-wrapper: using gcc/llvm-clang compile options")

    target_compile_options(clap-wrapper-compile-options INTERFACE -Wall -Wextra -Wno-unused-parameter -Wpedantic)
    if (WIN32)
        # CLang cant do werror on linux thanks to vst3 sdk
        if (CMAKE_CXX_COMPILER_ID MATCHES "GNU")
            target_compile_options(clap-wrapper-compile-options INTERFACE -Werror)
            # Darned VST3 confuses "windows" with "msvc"
            message(STATUS "clap-wrapper: Turning off some warnings for windows gcc")
            target_compile_options(clap-wrapper-compile-options INTERFACE
                    -Wno-expansion-to-defined
                    -Wno-unknown-pragmas)
        endif()
    else()
        message(STATUS "clap-wrapper: Warnings are Errors")
        target_compile_options(clap-wrapper-compile-options INTERFACE -Werror)
    endif()
    if ("${CMAKE_CXX_STANDARD}" GREATER_EQUAL 20)
        message(STATUS "clap-wrapper: Turning off char8_t c++20 changes")
        target_compile_options(clap-wrapper-compile-options-public INTERFACE
                $<$<COMPILE_LANGUAGE:CXX>:-fno-char8_t>
                $<$<COMPILE_LANGUAGE:OBJCXX>:-fno-char8_t>
        )
    endif()
    if (${CLAP_WRAPPER_ENABLE_SANITIZER})
        message(STATUS "clap-wrapper: enabling sanitizer build")

        target_compile_options(clap-wrapper-sanitizer-options INTERFACE
                -fsanitize=address,undefined,float-divide-by-zero
                -fsanitize-address-use-after-return=always
                -fsanitize-address-use-after-scope
                )
        target_link_options(clap-wrapper-sanitizer-options INTERFACE
                -fsanitize=address,undefined,float-divide-by-zero
                -fsanitize-address-use-after-return=always
                -fsanitize-address-use-after-scope
                )
        target_link_libraries(clap-wrapper-compile-options INTERFACE clap-wrapper-sanitizer-options)
    endif()

endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "MSVC" OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT MATCHES "MSVC")
    message(STATUS "clap-wrapper: using MSVC/CLangCL compile options")
    target_compile_options(clap-wrapper-compile-options-public INTERFACE /utf-8 /Zc:__cplusplus)
    if ("${CMAKE_CXX_STANDARD}" GREATER_EQUAL 20)
        message(STATUS "clap-wrapper: Turning off char8_t c++20 changes")
        target_compile_options(clap-wrapper-compile-options-public INTERFACE /Zc:char8_t-)
    endif()
endif()


# A platform-specific way to copy after build
function(target_copy_after_build)
    set(oneValueArgs
            TARGET
            FLAVOR
            )
    cmake_parse_arguments(CAB "" "${oneValueArgs}" "" ${ARGN})

    if (${CAB_FLAVOR} STREQUAL "vst3")
        set(postfix "vst3")
        set(macdir "VST3")
        set(lindir ".vst3")
    elseif (${CAB_FLAVOR} STREQUAL "auv2")
        set(postfix "component")
        set(macdir "Components")
        set(lindir ".component")
    elseif (${CAB_FLAVOR} STREQUAL "auv3")
        set(postfix "appex")
        set(macdir "Components")
        set(lindir ".appex")
    elseif (${CAB_FLAVOR} STREQUAL "clap")
        set(postfix "clap")
        set(macdir "CLAP")
        set(lindir ".clap")
    elseif (${CAB_FLAVOR} STREQUAL "aax")
        set(postfix "aaxplugin")
    endif ()

    if (APPLE)
        set(macdest "~/Library/Audio/Plug-Ins/${macdir}")
        if (${CAB_FLAVOR} STREQUAL "aax")
            # AAX has no per-user folder, Pro Tools loads only from the system one. That is not
            # created here: without it there is no Pro Tools to copy for
            set(macdest "/Library/Application Support/Avid/Audio/Plug-Ins")
            if (NOT EXISTS "${macdest}")
                message(STATUS "clap-wrapper: not copying ${CAB_TARGET} after build, there is no ${macdest}")
                return()
            endif()
        endif()
        message(STATUS "clap-wrapper: will copy ${CAB_TARGET} / ${CAB_FLAVOR} after build")
        set(input_bundle "$<TARGET_FILE_DIR:${CAB_TARGET}>/../../../$<TARGET_PROPERTY:${CAB_TARGET},LIBRARY_OUTPUT_NAME>.${postfix}")
        add_custom_command(TARGET ${CAB_TARGET} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E make_directory "${macdest}"
                COMMAND ${CMAKE_COMMAND} -E echo installing "${input_bundle}" "${macdest}/$<TARGET_PROPERTY:${CAB_TARGET},LIBRARY_OUTPUT_NAME>.${postfix}"
                COMMAND ${CMAKE_COMMAND} -E copy_directory "${input_bundle}" "${macdest}/$<TARGET_PROPERTY:${CAB_TARGET},LIBRARY_OUTPUT_NAME>.${postfix}"
                )
    elseif (UNIX)
        message(STATUS "clap-wrapper: will copy ${CAB_TARGET} / ${CAB_FLAVOR} after build")
        if (${CAB_FLAVOR} STREQUAL "clap")
            add_custom_command(TARGET ${CAB_TARGET} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E make_directory "~/${lindir}"
                    COMMAND ${CMAKE_COMMAND} -E echo installing "$<TARGET_FILE:${CAB_TARGET}> to ~/${lindir}/$<TARGET_FILE_NAME:${CAB_TARGET}>"
                    COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:${CAB_TARGET}>" "~/${lindir}/$<TARGET_FILE_NAME:${CAB_TARGET}>"
            )
        else(${CAB_FLAVOR} STREAQUAL "vst3")
            set(input_bundle "$<TARGET_FILE_DIR:${CAB_TARGET}>/../../../$<TARGET_PROPERTY:${CAB_TARGET},LIBRARY_OUTPUT_NAME>.${postfix}")
            set(output_bundle "~/${lindir}/$<TARGET_PROPERTY:${CAB_TARGET},LIBRARY_OUTPUT_NAME>.${postfix}")
            add_custom_command(TARGET ${CAB_TARGET} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E make_directory "~/${lindir}"
                COMMAND ${CMAKE_COMMAND} -E echo "install ${CAB_FLAVOR} from : ${input_bundle}"
                COMMAND ${CMAKE_COMMAND} -E echo "install ${CAB_FLAVOR} to   : ${output_bundle}"
                COMMAND ${CMAKE_COMMAND} -E copy_directory "${input_bundle}" "${output_bundle}"
            )
        endif()
    endif ()
endfunction(target_copy_after_build)

# Make sure the clap shared targes have been ejected
function(guarantee_clap_wrapper_shared)
    if (TARGET clap-wrapper-shared-detail)  # this has been called
        return()
    endif()

    # Define the extensions target
    add_library(clap-wrapper-extensions INTERFACE)
    target_include_directories(clap-wrapper-extensions INTERFACE include)

    add_library(clap-wrapper-shared-detail STATIC
            src/clap_proxy.h
            src/clap_proxy.cpp
            src/detail/shared/sha1.h
            src/detail/shared/sha1.cpp
            src/detail/shared/util.h
            src/detail/shared/util.cpp
            src/detail/clap/fsutil.h
            src/detail/clap/fsutil.cpp
            src/detail/clap/automation.h
            src/detail/clap/preset_discovery.h
            src/detail/clap/preset_discovery.cpp
            )
    target_link_libraries(clap-wrapper-shared-detail PUBLIC clap clap-wrapper-extensions clap-wrapper-compile-options-public)
    target_link_libraries(clap-wrapper-shared-detail PRIVATE clap-wrapper-compile-options)

    if (TARGET fmt-header-only)
        message(STATUS "clap-wrapper: fmt-header-only is an existing target; using that for clap-wrapper")
        target_link_libraries(clap-wrapper-shared-detail PUBLIC fmt-header-only)
    else()
        message(STATUS "clap-wrapper: using included fmt library since no fmt-header-only available")
        target_include_directories(clap-wrapper-shared-detail PUBLIC libs/fmt)
    endif()

    target_include_directories(clap-wrapper-shared-detail PUBLIC src)

    if (APPLE)
        target_sources(clap-wrapper-shared-detail PRIVATE
                src/detail/clap/mac_helpers.mm
                )
        target_link_libraries(clap-wrapper-shared-detail PRIVATE macos_filesystem_support)
    endif()
endfunction(guarantee_clap_wrapper_shared)

# The category a macOS app the wrapper makes is filed under (LSApplicationCategoryType):
# Finder groups the Applications folder by it, and the Apps view sorts by it. `category` is
# one of Apple's public.app-category.* identifiers; empty means Music, which is what a
# standalone or an AUv3's host app is. `result` gets the identifier, for the Info.plist.
function(macos_app_category category result)
    if ("${category}" STREQUAL "")
        set(category "public.app-category.music")
    endif()
    if (NOT category MATCHES "^public\\.app-category\\.[a-z]+(-[a-z]+)*$")
        message(FATAL_ERROR "clap-wrapper: MACOS_APP_CATEGORY '${category}' is not an app category such as public.app-category.music")
    endif()
    set(${result} "${category}" PARENT_SCOPE)
endfunction(macos_app_category)

# add a SetFile POST_BUILD for bundles if you aren't using xcode
# PKGINFO: the PkgInfo file to copy, for a bundle that is not BNDL????; Xcode derives it from the
# CFBundlePackageType and CFBundleSignature in the Info.plist instead
function(macos_bundle_flag)
    set(oneValueArgs TARGET PKGINFO)
    cmake_parse_arguments(MBF "" "${oneValueArgs}" "" ${ARGN})

    if ("${MBF_PKGINFO}" STREQUAL "")
        set(MBF_PKGINFO ${CLAP_WRAPPER_CMAKE_CURRENT_SOURCE_DIR}/cmake/macBundlePkgInfo)
    endif()

    if (NOT APPLE)
        message(WARNING "Calling macos_bundle_flag on non APPLE system. Is this intentional?")
        return()
    endif()

    if (NOT ${CMAKE_GENERATOR} STREQUAL "Xcode")
        add_custom_command(TARGET ${MBF_TARGET} POST_BUILD
            WORKING_DIRECTORY $<TARGET_PROPERTY:${MBF_TARGET},LIBRARY_OUTPUT_DIRECTORY>
            COMMAND ${CMAKE_COMMAND} -E copy
                ${MBF_PKGINFO}
                "$<TARGET_FILE_DIR:${MBF_TARGET}>/../PkgInfo")
    endif()
    set_target_properties(${MBF_TARGET}
            PROPERTIES
            MACOSX_BUNDLE TRUE
            XCODE_ATTRIBUTE_GENERATE_PKGINFO_FILE "YES"
            )
endfunction(macos_bundle_flag)

# MacOS can load from bundle/Contents/PlugIns. This allows you to stage a clap into that
# location optionally. Called by the target_add_xyz_wrapper functions to allow self contained
# non  relinked macos bundles
function(macos_include_clap_in_bundle)
    set(oneValueArgs
            TARGET
            MACOS_EMBEDDED_CLAP_LOCATION
            MACOSX_EMBEDDED_CLAP_LOCATION
    )

    cmake_parse_arguments(MBC "" "${oneValueArgs}" "" ${ARGN})

    if (NOT DEFINED MBC_MACOS_EMBEDDED_CLAP_LOCATION AND DEFINED MBC_MACOSX_EMBEDDED_CLAP_LOCATION)
        # resolve the alias
        set(MBC_MACOS_EMBEDDED_CLAP_LOCATION ${MBC_MACOSX_EMBEDDED_CLAP_LOCATION})
    endif()

    if (NOT DEFINED MBC_MACOSX_EMBEDDED_CLAP_LOCATION AND DEFINED MBC_MACOS_EMBEDDED_CLAP_LOCATION)
        # resolve the alias
        set(MBC_MACOSX_EMBEDDED_CLAP_LOCATION ${MBC_MACOS_EMBEDDED_CLAP_LOCATION})
    endif()

    if (NOT APPLE)
        message(WARNING "Calling macos_include_clap_in_bundle on non APPLE system. Is this intentional?")
        return()
    endif()

    if (NOT ${MBC_MACOS_EMBEDDED_CLAP_LOCATION} STREQUAL "")
        message(STATUS "clap-wrapper: including embedded clap in target ${MBC_TARGET}")
        add_custom_command(TARGET ${MBC_TARGET} PRE_BUILD
                WORKING_DIRECTORY $<TARGET_PROPERTY:${MBC_TARGET},LIBRARY_OUTPUT_DIRECTORY>
                COMMAND ${CMAKE_COMMAND} -E echo "Installing ${MBC_MACOS_EMBEDDED_CLAP_LOCATION} in $<TARGET_PROPERTY:${MBC_TARGET},MACOSX_BUNDLE_BUNDLE_NAME>.$<TARGET_PROPERTY:${MBC_TARGET},BUNDLE_EXTENSION>/Contents/PlugIns/$<TARGET_PROPERTY:${MBC_TARGET},MACOSX_BUNDLE_BUNDLE_NAME>.clap"
                COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_PROPERTY:${MBC_TARGET},MACOSX_BUNDLE_BUNDLE_NAME>.$<TARGET_PROPERTY:${MBC_TARGET},BUNDLE_EXTENSION>/Contents/PlugIns"
                COMMAND ${CMAKE_COMMAND} -E copy_directory ${MBC_MACOS_EMBEDDED_CLAP_LOCATION} "$<TARGET_PROPERTY:${MBC_TARGET},MACOSX_BUNDLE_BUNDLE_NAME>.$<TARGET_PROPERTY:${MBC_TARGET},BUNDLE_EXTENSION>/Contents/PlugIns/$<TARGET_PROPERTY:${MBC_TARGET},MACOSX_BUNDLE_BUNDLE_NAME>.clap"
                )
    endif ()
endfunction(macos_include_clap_in_bundle)

if(${CMAKE_SIZEOF_VOID_P} EQUAL 4)
    # a 32 bit build is odd enough that it might be an error. Chirp.
    message(STATUS "clap-wrapper: configured as 32 bit build. Intentional?")
endif()
message(STATUS "clap-wrapper: source dir is ${CLAP_WRAPPER_CMAKE_CURRENT_SOURCE_DIR}, platform is ${CLAP_WRAPPER_PLATFORM}")

