# Superproject entry point for the vendored Boost 1.89.0 release tarball.
# (The official release tarball ships BoostRoot.cmake under tools/cmake but no
# root CMakeLists.txt; this mirrors the boostorg/boost superproject entry.)
cmake_minimum_required(VERSION 3.5...3.20)

project(Boost VERSION 1.89.0 LANGUAGES CXX)

set(BOOST_SUPERPROJECT_VERSION ${PROJECT_VERSION})
set(BOOST_SUPERPROJECT_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR})

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/include")

include(BoostRoot)
