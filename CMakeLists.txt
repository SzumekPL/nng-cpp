cmake_minimum_required(VERSION 3.24)
project(nng_cpp LANGUAGES C CXX)

include(FetchContent)
# Only the static library with inproc, ipc and tcp: no tests, tools, statistics, HTTP, TLS, WebSocket, UDP.
set(BUILD_SHARED_LIBS OFF)
foreach(off NNG_TESTS NNG_TOOLS NNG_ENABLE_NNGCAT NNG_ENABLE_STATS NNG_ENABLE_HTTP NNG_ENABLE_TLS
        NNG_TRANSPORT_WS NNG_TRANSPORT_FDC NNG_TRANSPORT_UDP)
    set(${off} OFF CACHE BOOL "" FORCE)
endforeach()
FetchContent_Declare(nng
    GIT_REPOSITORY https://github.com/nanomsg/nng.git
    GIT_TAG        v2.1.0 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none # only downloads; added below, where EXCLUDE_FROM_ALL can be given
)
FetchContent_MakeAvailable(nng)
if(WIN32)
    # NNG 2.1.0 makes the same check, but loses its answer (two headers, unquoted), and leaves ipc:// out.
    include(CheckSymbolExists)
    check_symbol_exists(AF_UNIX "winsock2.h;afunix.h" NNG_HAVE_UNIX_SOCKETS)
endif()
add_subdirectory(${nng_SOURCE_DIR} ${nng_BINARY_DIR} EXCLUDE_FROM_ALL) # also leaves out its install rules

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

include(GNUInstallDirs)
add_library(nng_cpp INTERFACE)
add_library(nng_cpp::nng_cpp ALIAS nng_cpp) # same name as after find_package
target_include_directories(nng_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # nng_cpp/ first: our nng.h and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/nng_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(nng_cpp INTERFACE nng)
target_compile_features(nng_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(nng_cpp CONFIG) + nng_cpp::nng_cpp.
install(FILES include/nng.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# nng.h, the library and the stand-ins in subdirectories, so they never overwrite another
# package's copy of the same files.
install(FILES ${nng_SOURCE_DIR}/include/nng/nng.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/nng_cpp/nng)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/nng_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/nng_cpp/nonstd)
install(TARGETS nng_cpp nng EXPORT nng_cpp-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/nng_cpp)
install(EXPORT nng_cpp-targets NAMESPACE nng_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/nng_cpp)
install(FILES cmake/nng_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/nng_cpp)

enable_testing()
add_executable(nng_test test/nng_test.cpp)
target_link_libraries(nng_test PRIVATE nng_cpp)
add_test(NAME nng_test COMMAND nng_test)
