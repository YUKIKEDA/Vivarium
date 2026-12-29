include_guard(GLOBAL)

# Provisions a portable CPython runtime alongside a CMake executable target using Vivarium.BundledPython.
#
# Usage:
#   vivarium_bundle_python(<target>
#     [OUTPUT_SUBDIR <dir>]         # Defaults to "python"
#     [VERSION <ver>]               # Defaults to "3.14.11"
#     [DISTRIBUTION <dist>]         # Optional distribution override
#     [RID <rid>]                   # Optional runtime identifier override
#     [PACKAGES <pkg1> <pkg2> ...]  # Optional pip packages installed into the bundle
#     [CACHE_DIR <dir>]             # Optional download cache directory (or VIVARIUM_PYTHON_CACHE_DIR env var)
#     [ARCHIVE_PATH <path>]         # Optional local archive path
#     [ARCHIVE_SHA256 <hash>]       # Optional archive SHA-256 verification hash
#     [TOOL_EXECUTABLE <path>]      # Optional standalone native vivarium-bundled-python executable
#     [TOOL_DLL <path>]             # Optional Vivarium.BundledPython.dll run via dotnet exec
#   )
function(vivarium_bundle_python target_name)
  if(NOT TARGET "${target_name}")
    message(FATAL_ERROR "vivarium_bundle_python: target '${target_name}' does not exist.")
  endif()

  set(_options)
  set(_one_value_args
    OUTPUT_SUBDIR
    VERSION
    DISTRIBUTION
    RID
    CACHE_DIR
    ARCHIVE_PATH
    ARCHIVE_SHA256
    TOOL_EXECUTABLE
    TOOL_DLL
  )
  set(_multi_value_args PACKAGES)
  cmake_parse_arguments(VBP "${_options}" "${_one_value_args}" "${_multi_value_args}" ${ARGN})

  if(NOT VBP_OUTPUT_SUBDIR)
    set(VBP_OUTPUT_SUBDIR "python")
  endif()
  if(NOT VBP_VERSION)
    set(VBP_VERSION "3.14.11")
  endif()
  if(NOT VBP_CACHE_DIR AND DEFINED ENV{VIVARIUM_PYTHON_CACHE_DIR} AND NOT "$ENV{VIVARIUM_PYTHON_CACHE_DIR}" STREQUAL "")
    set(VBP_CACHE_DIR "$ENV{VIVARIUM_PYTHON_CACHE_DIR}")
  endif()

  set(_tool_cmd "")
  if(VBP_TOOL_EXECUTABLE)
    if(NOT EXISTS "${VBP_TOOL_EXECUTABLE}")
      message(FATAL_ERROR "vivarium_bundle_python: TOOL_EXECUTABLE '${VBP_TOOL_EXECUTABLE}' not found.")
    endif()
    set(_tool_cmd "${VBP_TOOL_EXECUTABLE}")
  elseif(VBP_TOOL_DLL)
    if(NOT EXISTS "${VBP_TOOL_DLL}")
      message(FATAL_ERROR "vivarium_bundle_python: TOOL_DLL '${VBP_TOOL_DLL}' not found.")
    endif()
    find_program(_vbp_dotnet dotnet REQUIRED)
    set(_tool_cmd "${_vbp_dotnet}" exec "${VBP_TOOL_DLL}")
  else()
    if(WIN32)
      set(_cli_name "vivarium-bundled-python.exe")
    else()
      set(_cli_name "vivarium-bundled-python")
    endif()
    find_program(_vbp_cli
      NAMES "${_cli_name}" "vivarium-bundled-python"
      HINTS
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../artifacts/bundled-cli"
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../../artifacts/bundled-cli"
    )
    if(_vbp_cli)
      set(_tool_cmd "${_vbp_cli}")
    else()
      set(_candidate_dlls
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../src/Vivarium.BundledPython/bin/Release/net8.0/Vivarium.BundledPython.dll"
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../src/Vivarium.BundledPython/bin/Debug/net8.0/Vivarium.BundledPython.dll"
      )
      set(_found_dll "")
      foreach(_cand IN LISTS _candidate_dlls)
        if(EXISTS "${_cand}")
          set(_found_dll "${_cand}")
          break()
        endif()
      endforeach()
      if(_found_dll)
        find_program(_vbp_dotnet dotnet REQUIRED)
        set(_tool_cmd "${_vbp_dotnet}" exec "${_found_dll}")
      else()
        message(FATAL_ERROR
          "vivarium_bundle_python: could not locate vivarium-bundled-python executable or Vivarium.BundledPython.dll. "
          "Pass TOOL_EXECUTABLE or TOOL_DLL, or build src/Vivarium.BundledPython first.")
      endif()
    endif()
  endif()

  set(_cli_args
    "--output-dir=$<TARGET_FILE_DIR:${target_name}>"
    "--output-subdir=${VBP_OUTPUT_SUBDIR}"
    "--version=${VBP_VERSION}"
  )
  if(VBP_DISTRIBUTION)
    list(APPEND _cli_args "--distribution=${VBP_DISTRIBUTION}")
  endif()
  if(VBP_RID)
    list(APPEND _cli_args "--rid=${VBP_RID}")
  endif()
  if(VBP_PACKAGES)
    string(JOIN ";" _packages_joined ${VBP_PACKAGES})
    list(APPEND _cli_args "--packages=${_packages_joined}")
  endif()
  if(VBP_CACHE_DIR)
    list(APPEND _cli_args "--cache-dir=${VBP_CACHE_DIR}")
  endif()
  if(VBP_ARCHIVE_PATH)
    list(APPEND _cli_args "--archive-path=${VBP_ARCHIVE_PATH}")
  endif()
  if(VBP_ARCHIVE_SHA256)
    list(APPEND _cli_args "--archive-sha256=${VBP_ARCHIVE_SHA256}")
  endif()

  add_custom_command(TARGET "${target_name}" POST_BUILD
    COMMAND ${_tool_cmd} ${_cli_args}
    COMMENT "Provisioning bundled CPython ${VBP_VERSION} for ${target_name}"
    VERBATIM
  )
endfunction()
