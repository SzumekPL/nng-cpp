include(CMakeFindDependencyMacro)
find_dependency(Threads) # on Linux NNG links it
include("${CMAKE_CURRENT_LIST_DIR}/nng_cpp-targets.cmake")
