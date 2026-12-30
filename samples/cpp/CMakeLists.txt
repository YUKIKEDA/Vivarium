cmake_minimum_required(VERSION 3.20)
project(vivarium_sample_cpp LANGUAGES C CXX)

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../bindings/cpp ${CMAKE_CURRENT_BINARY_DIR}/vivarium_cpp)
set(VIVARIUM_FFI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../target/release")

add_executable(vivarium_sample_cpp main.cpp)
target_link_libraries(vivarium_sample_cpp PRIVATE Vivarium::vivarium)
target_include_directories(vivarium_sample_cpp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/generated)
target_compile_definitions(vivarium_sample_cpp PRIVATE VIVARIUM_SAMPLES_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/..")

if(MSVC)
    target_compile_options(vivarium_sample_cpp PRIVATE /W4 /WX /utf-8)
    target_link_libraries(vivarium_sample_cpp PRIVATE "${VIVARIUM_FFI_DIR}/vivarium_ffi.dll.lib")
    add_custom_command(TARGET vivarium_sample_cpp POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${VIVARIUM_FFI_DIR}/vivarium_ffi.dll"
            "$<TARGET_FILE_DIR:vivarium_sample_cpp>/vivarium_ffi.dll"
    )
elseif(APPLE)
    target_compile_options(vivarium_sample_cpp PRIVATE -Wall -Wextra -Werror)
    target_link_libraries(vivarium_sample_cpp PRIVATE "${VIVARIUM_FFI_DIR}/libvivarium_ffi.dylib")
    set_target_properties(vivarium_sample_cpp PROPERTIES BUILD_RPATH "${VIVARIUM_FFI_DIR}")
else()
    target_compile_options(vivarium_sample_cpp PRIVATE -Wall -Wextra -Werror -pthread)
    target_link_libraries(vivarium_sample_cpp PRIVATE "${VIVARIUM_FFI_DIR}/libvivarium_ffi.so" pthread)
    set_target_properties(vivarium_sample_cpp PROPERTIES BUILD_RPATH "${VIVARIUM_FFI_DIR}")
endif()
