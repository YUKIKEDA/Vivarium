cmake_minimum_required(VERSION 3.20)
project(vivarium_e2e_cpp_host LANGUAGES C CXX)

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../../../bindings/cpp ${CMAKE_CURRENT_BINARY_DIR}/vivarium_cpp)

set(VIVARIUM_FFI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../target/release")

add_executable(vivarium_e2e_cpp_host main.cpp)
target_link_libraries(vivarium_e2e_cpp_host PRIVATE Vivarium::vivarium)
target_include_directories(vivarium_e2e_cpp_host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/generated)

if(MSVC)
    target_compile_options(vivarium_e2e_cpp_host PRIVATE /W4 /WX /utf-8)
    target_link_libraries(vivarium_e2e_cpp_host PRIVATE "${VIVARIUM_FFI_DIR}/vivarium_ffi.dll.lib")
    add_custom_command(TARGET vivarium_e2e_cpp_host POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${VIVARIUM_FFI_DIR}/vivarium_ffi.dll"
            "$<TARGET_FILE_DIR:vivarium_e2e_cpp_host>/vivarium_ffi.dll"
    )
elseif(APPLE)
    target_compile_options(vivarium_e2e_cpp_host PRIVATE -Wall -Wextra -Werror)
    target_link_libraries(vivarium_e2e_cpp_host PRIVATE "${VIVARIUM_FFI_DIR}/libvivarium_ffi.dylib")
    set_target_properties(vivarium_e2e_cpp_host PROPERTIES
        BUILD_RPATH "${VIVARIUM_FFI_DIR}"
        INSTALL_RPATH "@executable_path"
    )
else()
    target_compile_options(vivarium_e2e_cpp_host PRIVATE -Wall -Wextra -Werror -pthread)
    target_link_libraries(vivarium_e2e_cpp_host PRIVATE "${VIVARIUM_FFI_DIR}/libvivarium_ffi.so" pthread)
    set_target_properties(vivarium_e2e_cpp_host PROPERTIES
        BUILD_RPATH "${VIVARIUM_FFI_DIR}"
        INSTALL_RPATH "$ORIGIN"
    )
endif()
