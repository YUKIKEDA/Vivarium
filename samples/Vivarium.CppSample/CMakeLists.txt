cmake_minimum_required(VERSION 3.20)
project(vivarium_cpp_sample VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(VIVARIUM_CPP_USE_INSTALLED "Consume vivarium_cpp via find_package(vivarium_cpp CONFIG REQUIRED)" OFF)

if(VIVARIUM_CPP_USE_INSTALLED)
  find_package(vivarium_cpp CONFIG REQUIRED)
else()
  add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../cpp" vivarium_cpp_build)
endif()

add_executable(vivarium_cpp_sample main.cpp)
target_link_libraries(vivarium_cpp_sample PRIVATE vivarium::cpp)

if(MSVC)
  target_compile_options(vivarium_cpp_sample PRIVATE /W4 /WX /utf-8 /permissive- /EHsc /Zc:__cplusplus)
  target_compile_definitions(vivarium_cpp_sample PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(vivarium_cpp_sample PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror)
endif()
