cmake_minimum_required(VERSION 3.24)
project(brotli_cpp LANGUAGES C CXX)

include(FetchContent)
include(GNUInstallDirs)
FetchContent_Declare(brotli
    GIT_REPOSITORY https://github.com/google/brotli.git
    GIT_TAG        v1.2.1 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none # only downloads: brotli's own project exports no targets for find_package, always
                        # installs its man pages and sets CMAKE_BUILD_TYPE of the whole build
)
FetchContent_MakeAvailable(brotli)

# Decoder and encoder in one static library of our own; the tools and tests of brotli are not built.
file(GLOB brotli_sources ${brotli_SOURCE_DIR}/c/common/*.c ${brotli_SOURCE_DIR}/c/dec/*.c ${brotli_SOURCE_DIR}/c/enc/*.c)
add_library(brotli_cpp_c STATIC ${brotli_sources})
set_target_properties(brotli_cpp_c PROPERTIES POSITION_INDEPENDENT_CODE ON) # as brotli builds it
target_include_directories(brotli_cpp_c PUBLIC
    $<BUILD_INTERFACE:${brotli_SOURCE_DIR}/c/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/brotli_cpp>)
# By default the encoder ends the whole program, exit(1), when it runs out of memory. What this mode does wrong
# after a failed allocation is dealt with in detail::Encoder in brotli.hpp.
target_compile_definitions(brotli_cpp_c PRIVATE BROTLI_ENCODER_CLEANUP_ON_OOM)
if(MSVC)
    target_compile_definitions(brotli_cpp_c PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(UNIX)
    target_link_libraries(brotli_cpp_c PRIVATE m) # log2
endif()

# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
# SOURCE_SUBDIR points nowhere on purpose: we only need their headers, not their CMake projects.
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(tl_expected span_lite)

add_library(brotli_cpp INTERFACE)
add_library(brotli_cpp::brotli_cpp ALIAS brotli_cpp) # same name as after find_package
target_include_directories(brotli_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # brotli_cpp/ first: our brotli headers and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/brotli_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(brotli_cpp INTERFACE brotli_cpp_c)
target_compile_features(brotli_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(brotli_cpp CONFIG) + brotli_cpp::brotli_cpp.
install(FILES include/brotli.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# brotli's headers and the stand-ins in a subdirectory, so they never overwrite another package's copy of
# the same files (a system brotli installs brotli/*.h too).
install(DIRECTORY ${brotli_SOURCE_DIR}/c/include/brotli DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/brotli_cpp)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/brotli_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/brotli_cpp/nonstd)
install(TARGETS brotli_cpp brotli_cpp_c EXPORT brotli_cpp-targets)
install(EXPORT brotli_cpp-targets NAMESPACE brotli_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/brotli_cpp)
install(FILES cmake/brotli_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/brotli_cpp)

enable_testing()
add_executable(brotli_test test/brotli_test.cpp)
target_link_libraries(brotli_test PRIVATE brotli_cpp)
add_test(NAME brotli_test COMMAND brotli_test)
