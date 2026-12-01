# FEX's thunk generator (thunkgen) built for the machine that runs the build (tools/fex/build-fex.sh): the build of the
# thunk libraries runs it, and the ARM64 build cannot run its own.
cmake_minimum_required(VERSION 3.14)
project(pinguin-thunkgen C CXX)
set(CMAKE_CXX_STANDARD 20)
set(FMT_INSTALL OFF)
add_subdirectory(${FEX_SOURCE}/External/fmt fmt EXCLUDE_FROM_ALL)
add_subdirectory(${FEX_SOURCE}/ThunkLibs/Generator generator)
