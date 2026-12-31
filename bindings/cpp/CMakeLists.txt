cmake_minimum_required(VERSION 3.20)
project(VivariumCpp VERSION 0.1.0 LANGUAGES C CXX)
include(GNUInstallDirs)

add_library(vivarium INTERFACE)
add_library(Vivarium::vivarium ALIAS vivarium)

target_compile_features(vivarium INTERFACE cxx_std_20)
target_include_directories(vivarium INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../crates/vivarium-ffi/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

if(WIN32)
    target_compile_definitions(vivarium INTERFACE VIVARIUM_FFI_IMPORT)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(vivarium INTERFACE Threads::Threads)
endif()

set(VIVARIUM_FFI_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../target/release" CACHE PATH "Directory containing built vivarium_ffi library")
option(VIVARIUM_INSTALL_FFI "Install vivarium_ffi shared library alongside C++ headers" ON)
option(VIVARIUM_CPP_BUILD_TESTS "Build standalone C++20 header unit tests" OFF)
if(VIVARIUM_CPP_BUILD_TESTS)
    enable_testing()
    add_executable(vivarium_cpp_tests tests/cpp_binding_tests.cpp)
    target_link_libraries(vivarium_cpp_tests PRIVATE vivarium)
    if(MSVC)
        target_compile_options(vivarium_cpp_tests PRIVATE /W4 /WX /utf-8)
        target_link_libraries(vivarium_cpp_tests PRIVATE "${VIVARIUM_FFI_LIB_DIR}/vivarium_ffi.dll.lib")
        add_custom_command(TARGET vivarium_cpp_tests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${VIVARIUM_FFI_LIB_DIR}/vivarium_ffi.dll"
                "$<TARGET_FILE_DIR:vivarium_cpp_tests>/vivarium_ffi.dll"
        )
    elseif(APPLE)
        target_compile_options(vivarium_cpp_tests PRIVATE -Wall -Wextra -Werror)
        target_link_libraries(vivarium_cpp_tests PRIVATE "${VIVARIUM_FFI_LIB_DIR}/libvivarium_ffi.dylib")
        set_target_properties(vivarium_cpp_tests PROPERTIES BUILD_RPATH "${VIVARIUM_FFI_LIB_DIR}")
    else()
        target_compile_options(vivarium_cpp_tests PRIVATE -Wall -Wextra -Werror -pthread)
        target_link_libraries(vivarium_cpp_tests PRIVATE "${VIVARIUM_FFI_LIB_DIR}/libvivarium_ffi.so" pthread)
        set_target_properties(vivarium_cpp_tests PROPERTIES BUILD_RPATH "${VIVARIUM_FFI_LIB_DIR}")
    endif()
    add_test(NAME vivarium_cpp_tests COMMAND vivarium_cpp_tests)
endif()

include(CMakePackageConfigHelpers)
configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/VivariumConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/VivariumConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Vivarium
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/VivariumConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

install(TARGETS vivarium EXPORT VivariumTargets)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/../../crates/vivarium-ffi/include/vivarium_ffi.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/VivariumConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/VivariumConfigVersion.cmake
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/VivariumTools.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Vivarium
)
install(EXPORT VivariumTargets NAMESPACE Vivarium:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Vivarium)

if(VIVARIUM_INSTALL_FFI)
    if(WIN32)
        install(FILES "${VIVARIUM_FFI_LIB_DIR}/vivarium_ffi.dll" DESTINATION ${CMAKE_INSTALL_BINDIR})
        install(FILES "${VIVARIUM_FFI_LIB_DIR}/vivarium_ffi.dll.lib" DESTINATION ${CMAKE_INSTALL_LIBDIR} OPTIONAL)
        install(FILES "${VIVARIUM_FFI_LIB_DIR}/libvivarium_ffi.dll.a" DESTINATION ${CMAKE_INSTALL_LIBDIR} OPTIONAL)
    elseif(APPLE)
        install(FILES "${VIVARIUM_FFI_LIB_DIR}/libvivarium_ffi.dylib" DESTINATION ${CMAKE_INSTALL_LIBDIR})
        install(CODE "execute_process(COMMAND install_name_tool -id \"@rpath/libvivarium_ffi.dylib\" \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}/libvivarium_ffi.dylib\" COMMAND_ERROR_IS_FATAL ANY)")
    else()
        install(FILES "${VIVARIUM_FFI_LIB_DIR}/libvivarium_ffi.so" DESTINATION ${CMAKE_INSTALL_LIBDIR})
    endif()
endif()
