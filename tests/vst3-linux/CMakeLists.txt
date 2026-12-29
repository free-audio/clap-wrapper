# Checks of the VST3 wrapper on Linux, through the VST3 api. A host with run loops and
# frames of its own (host.h) loads one fixture plugin (fixture.cpp), whose callbacks each
# check sets. Every check_*.cpp is an executable that returns non-zero on a failure;
#   cmake --build <dir> --target check-vst3-linux
# builds and runs them all.
add_library(vst3-linux-fixture MODULE fixture.cpp)
target_link_libraries(vst3-linux-fixture PRIVATE clap)
target_compile_features(vst3-linux-fixture PRIVATE cxx_std_17)
target_add_vst3_wrapper(TARGET vst3-linux-fixture OUTPUT_NAME "vst3-linux-fixture")

add_custom_target(check-vst3-linux)
file(GLOB checks CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/check_*.cpp)
foreach (source ${checks})
    get_filename_component(name ${source} NAME_WE)
    add_executable(vst3-linux-${name} ${source})
    target_link_libraries(vst3-linux-${name} PRIVATE clap base-sdk-vst3 ${CMAKE_DL_LIBS})
    target_compile_features(vst3-linux-${name} PRIVATE cxx_std_17)
    add_custom_target(run-vst3-linux-${name}
            COMMAND vst3-linux-${name} "$<TARGET_FILE:vst3-linux-fixture>"
            DEPENDS vst3-linux-${name} vst3-linux-fixture
            VERBATIM
    )
    add_dependencies(check-vst3-linux run-vst3-linux-${name})
endforeach ()
