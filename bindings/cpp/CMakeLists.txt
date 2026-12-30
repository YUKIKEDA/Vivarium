cmake_minimum_required(VERSION 3.20)
project(VivariumCpp VERSION 2.0.0 LANGUAGES C CXX)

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
