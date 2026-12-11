cmake_minimum_required(VERSION 3.22.1)

project(synthkit_dsp_tests LANGUAGES CXX)

enable_testing()

add_executable(synthkit_dsp_test tests/synthkit_dsp_test.cpp)
target_compile_features(synthkit_dsp_test PRIVATE cxx_std_17)
target_include_directories(synthkit_dsp_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

add_test(NAME synthkit_dsp_test COMMAND synthkit_dsp_test)
