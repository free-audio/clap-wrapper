# Unit tests of the standalone's ASIO backend: the sample formats, the buffer sizes, the
# names RtAudio gave drivers, the architecture check, the crash journal and its verdicts,
# and the driver list. All but the registry and PE tests have no platform api in them and
# build everywhere; those two are Windows only. The executable returns non-zero on a
# failure.
set(sa ${CMAKE_CURRENT_SOURCE_DIR}/../../src/detail/standalone)
add_executable(standalone-asio-tests
        standalone_asio_tests.cpp
        ${sa}/windows/asio_formats.cpp
        ${sa}/windows/asio_guard.cpp
        ${sa}/windows/asio_registry.cpp)
target_include_directories(standalone-asio-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
target_compile_features(standalone-asio-tests PRIVATE cxx_std_17)
if (WIN32)
    target_compile_definitions(standalone-asio-tests PRIVATE UNICODE NOMINMAX)
    target_link_libraries(standalone-asio-tests PRIVATE version advapi32)
endif()
