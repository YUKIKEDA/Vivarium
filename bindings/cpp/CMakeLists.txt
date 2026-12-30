cmake_minimum_required(VERSION 3.20)
project(VivariumCpp VERSION 0.1.0 LANGUAGES C CXX)

add_library(vivarium INTERFACE)
add_library(Vivarium::vivarium ALIAS vivarium)

target_compile_features(vivarium INTERFACE cxx_std_20)
target_include_directories(vivarium INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../crates/vivarium-ffi/include>
    $<INSTALL_INTERFACE:include>
)

if(WIN32)
    target_compile_definitions(vivarium INTERFACE VIVARIUM_FFI_IMPORT)
endif()

option(VIVARIUM_CPP_BUILD_TESTS "Build standalone C++20 header unit tests" OFF)
if(VIVARIUM_CPP_BUILD_TESTS)
    enable_testing()
    set(VIVARIUM_FFI_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../target/release" CACHE PATH "Directory containing built vivarium_ffi library")
    find_library(VIVARIUM_FFI_TEST_LIB
        NAMES vivarium_ffi.dll vivarium_ffi
        HINTS "${VIVARIUM_FFI_LIB_DIR}"
        REQUIRED
    )
    add_executable(vivarium_cpp_tests tests/cpp_binding_tests.cpp)
    target_link_libraries(vivarium_cpp_tests PRIVATE vivarium "${VIVARIUM_FFI_TEST_LIB}")
    if(MSVC)
        target_compile_options(vivarium_cpp_tests PRIVATE /W4 /WX /utf-8)
    else()
        target_compile_options(vivarium_cpp_tests PRIVATE -Wall -Wextra -Werror)
    endif()
    add_test(NAME vivarium_cpp_tests COMMAND vivarium_cpp_tests)
    if(WIN32)
        add_custom_command(TARGET vivarium_cpp_tests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${VIVARIUM_FFI_LIB_DIR}/vivarium_ffi.dll"
                "$<TARGET_FILE_DIR:vivarium_cpp_tests>"
        )
    else()
        set_tests_properties(vivarium_cpp_tests PROPERTIES
            ENVIRONMENT "LD_LIBRARY_PATH=${VIVARIUM_FFI_LIB_DIR};DYLD_LIBRARY_PATH=${VIVARIUM_FFI_LIB_DIR}"
        )
    endif()
endif()

include(CMakePackageConfigHelpers)
configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/VivariumConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/VivariumConfig.cmake
    INSTALL_DESTINATION lib/cmake/Vivarium
)

install(TARGETS vivarium EXPORT VivariumTargets)
install(DIRECTORY include/ DESTINATION include)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/../../crates/vivarium-ffi/include/vivarium_ffi.h DESTINATION include)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/VivariumConfig.cmake
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/VivariumTools.cmake
    DESTINATION lib/cmake/Vivarium
)
install(EXPORT VivariumTargets NAMESPACE Vivarium:: DESTINATION lib/cmake/Vivarium)
