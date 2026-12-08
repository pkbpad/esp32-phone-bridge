# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# The example's MINIMAL_BUILD setting is left out: PlatformIO cannot build with it.
project(bephone)
