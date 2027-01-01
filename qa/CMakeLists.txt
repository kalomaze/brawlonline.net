cmake_minimum_required(VERSION 3.20)
project(pads LANGUAGES CXX)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
add_subdirectory(../dolphin/Externals/gtest gtest EXCLUDE_FROM_ALL)
add_executable(sticks
  ../core/src/Rollback/InputEquivalence.cpp
  ../dolphin/Source/Core/Common/FloatUtils.cpp
  ../dolphin/Source/UnitTests/Core/Rollback/InputEquivalenceTest.cpp
  unused.cpp)
target_include_directories(sticks PRIVATE ../core/include ../dolphin/Source/Core)
target_compile_features(sticks PRIVATE cxx_std_20)
target_link_libraries(sticks PRIVATE GTest::gtest_main)
enable_testing()
add_test(NAME all_sticks COMMAND sticks)
