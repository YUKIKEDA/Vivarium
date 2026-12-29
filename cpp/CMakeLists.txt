cmake_minimum_required(VERSION 3.20)
project(vivarium_cpp VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

if(PROJECT_IS_TOP_LEVEL)
  set(_vivarium_default_tests ON)
else()
  set(_vivarium_default_tests OFF)
endif()

option(VIVARIUM_CPP_BUILD_TESTS "Build vivarium_cpp unit tests and C++ TestHost" ${_vivarium_default_tests})
option(VIVARIUM_CPP_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)
option(VIVARIUM_CPP_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

find_package(Threads REQUIRED)

set(VIVARIUM_SDK_CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../python/vivarium_sdk_core" CACHE PATH
  "Path to python/vivarium_sdk_core modules embedded into vivarium_cpp")
if(NOT EXISTS "${VIVARIUM_SDK_CORE_DIR}/_client.py")
  message(FATAL_ERROR
    "Could not locate Vivarium Python SDK core modules in '${VIVARIUM_SDK_CORE_DIR}'. "
    "Set -DVIVARIUM_SDK_CORE_DIR=<path-to-python/vivarium_sdk_core> when building cpp/ standalone.")
endif()

get_filename_component(_vivarium_default_codegen_dir "${VIVARIUM_SDK_CORE_DIR}/../vivarium_codegen" ABSOLUTE)
set(VIVARIUM_CODEGEN_DIR "${_vivarium_default_codegen_dir}" CACHE PATH
  "Path to python/vivarium_codegen module embedded into vivarium_cpp")
if(NOT EXISTS "${VIVARIUM_CODEGEN_DIR}/emitter.py")
  message(FATAL_ERROR
    "Could not locate Vivarium Python SDK emitter in '${VIVARIUM_CODEGEN_DIR}/emitter.py'. "
    "Set -DVIVARIUM_CODEGEN_DIR=<path-to-python/vivarium_codegen> when building cpp/ standalone.")
endif()

set(VIVARIUM_EMBEDDED_CORE_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/sdk_core_embedded.hpp")
set(VIVARIUM_SDK_CORE_FILES
  "${VIVARIUM_SDK_CORE_DIR}/_errors.py"
  "${VIVARIUM_SDK_CORE_DIR}/_transport.py"
  "${VIVARIUM_SDK_CORE_DIR}/_discovery.py"
  "${VIVARIUM_SDK_CORE_DIR}/_transaction.py"
  "${VIVARIUM_SDK_CORE_DIR}/_shm.py"
  "${VIVARIUM_SDK_CORE_DIR}/_client.py"
)

add_custom_command(
  OUTPUT "${VIVARIUM_EMBEDDED_CORE_HEADER}"
  COMMAND "${CMAKE_COMMAND}"
    "-DCORE_DIR=${VIVARIUM_SDK_CORE_DIR}"
    "-DEMITTER_FILE=${VIVARIUM_CODEGEN_DIR}/emitter.py"
    "-DOUT_FILE=${VIVARIUM_EMBEDDED_CORE_HEADER}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_sdk_core.cmake"
  DEPENDS
    ${VIVARIUM_SDK_CORE_FILES}
    "${VIVARIUM_CODEGEN_DIR}/emitter.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_sdk_core.cmake"
  COMMENT "Embedding python/vivarium_sdk_core and emitter.py into sdk_core_embedded.hpp"
  VERBATIM
)

add_custom_target(vivarium_cpp_embed_sdk_core DEPENDS "${VIVARIUM_EMBEDDED_CORE_HEADER}")

function(vivarium_apply_compiler_options target_name)
  if(MSVC)
    target_compile_options(${target_name} PRIVATE /W4 /utf-8 /permissive- /EHsc /Zc:__cplusplus)
    if(VIVARIUM_CPP_WARNINGS_AS_ERRORS)
      target_compile_options(${target_name} PRIVATE /WX)
    endif()
    target_compile_definitions(${target_name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
  else()
    target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
    if(VIVARIUM_CPP_WARNINGS_AS_ERRORS)
      target_compile_options(${target_name} PRIVATE -Werror)
    endif()
    if(VIVARIUM_CPP_ENABLE_SANITIZERS)
      target_compile_options(${target_name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
      target_link_options(${target_name} PRIVATE -fsanitize=address,undefined)
    endif()
  endif()
endfunction()

add_library(vivarium_cpp STATIC
  src/json.cpp
  src/lsp_frame.cpp
  src/schema.cpp
  src/sdk_emitter.cpp
  src/platform_security.cpp
  src/shared_memory.cpp
  src/discovery.cpp
  src/supervision.cpp
  src/host.cpp
  "${VIVARIUM_EMBEDDED_CORE_HEADER}"
)
add_library(vivarium::cpp ALIAS vivarium_cpp)
set_target_properties(vivarium_cpp PROPERTIES EXPORT_NAME cpp)
add_dependencies(vivarium_cpp vivarium_cpp_embed_sdk_core)

target_include_directories(vivarium_cpp
  PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
)

target_link_libraries(vivarium_cpp
  PUBLIC
    Threads::Threads
)

if(WIN32)
  target_link_libraries(vivarium_cpp PRIVATE advapi32 bcrypt shell32)
endif()

vivarium_apply_compiler_options(vivarium_cpp)

install(TARGETS vivarium_cpp
  EXPORT vivarium_cppTargets
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/vivarium"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  FILES_MATCHING PATTERN "*.hpp"
)

install(EXPORT vivarium_cppTargets
  FILE vivarium_cppTargets.cmake
  NAMESPACE vivarium::
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/vivarium_cpp"
)

configure_package_config_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/vivarium_cppConfig.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/vivarium_cppConfig.cmake"
  INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/vivarium_cpp"
)

write_basic_package_version_file(
  "${CMAKE_CURRENT_BINARY_DIR}/vivarium_cppConfigVersion.cmake"
  VERSION "${PROJECT_VERSION}"
  COMPATIBILITY SameMajorVersion
)

install(FILES
  "${CMAKE_CURRENT_BINARY_DIR}/vivarium_cppConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/vivarium_cppConfigVersion.cmake"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/vivarium_cpp"
)

if(VIVARIUM_CPP_BUILD_TESTS)
  enable_testing()

  add_executable(vivarium_cpp_tests
    tests/cpp_unit_tests.cpp
  )
  target_include_directories(vivarium_cpp_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(vivarium_cpp_tests PRIVATE vivarium_cpp)
  vivarium_apply_compiler_options(vivarium_cpp_tests)

  add_executable(vivarium_cpp_test_host
    tests/test_host/test_cqrs_app.cpp
    tests/test_host/main.cpp
  )
  target_include_directories(vivarium_cpp_test_host PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(vivarium_cpp_test_host PRIVATE vivarium_cpp)
  vivarium_apply_compiler_options(vivarium_cpp_test_host)

  # Compile each public header in its own translation unit to guarantee self-containment.
  file(GLOB _vivarium_public_headers "${CMAKE_CURRENT_SOURCE_DIR}/include/vivarium/*.hpp")
  set(_vivarium_header_check_sources "")
  foreach(_hdr IN LISTS _vivarium_public_headers)
    get_filename_component(_hdr_name "${_hdr}" NAME_WE)
    set(_tu "${CMAKE_CURRENT_BINARY_DIR}/header_check/check_${_hdr_name}.cpp")
    file(WRITE "${_tu}" "#include \"vivarium/${_hdr_name}.hpp\"\n")
    list(APPEND _vivarium_header_check_sources "${_tu}")
  endforeach()
  add_library(vivarium_cpp_header_check STATIC ${_vivarium_header_check_sources})
  target_link_libraries(vivarium_cpp_header_check PRIVATE vivarium_cpp)
  vivarium_apply_compiler_options(vivarium_cpp_header_check)

  add_test(NAME vivarium_cpp_tests COMMAND vivarium_cpp_tests)
endif()
