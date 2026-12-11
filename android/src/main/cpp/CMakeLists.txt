cmake_minimum_required(VERSION 3.22.1)

project(synthkit_android LANGUAGES CXX)

add_library(
  synthkit_android
  SHARED
  synthkit_android_ffi.cpp
)

target_compile_features(synthkit_android PRIVATE cxx_std_17)
target_include_directories(
  synthkit_android
  PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../../../../native"
)

if(ANDROID)
  # Ensure 16 KB ELF LOAD segment alignment for Google Play compliance across
  # all NDK versions (including NDK r27 and older).
  target_link_options(
    synthkit_android
    PRIVATE
    "-Wl,-z,max-page-size=16384"
    "-Wl,-z,common-page-size=16384"
  )
endif()

find_library(log-lib log)

target_link_libraries(
  synthkit_android
  ${log-lib}
)
