if(NOT DEFINED INCLUDE_DIR OR "${INCLUDE_DIR}" STREQUAL "")
  message(FATAL_ERROR "CheckPublicHeaders.cmake requires INCLUDE_DIR")
endif()

file(GLOB_RECURSE _headers "${INCLUDE_DIR}/*.hpp" "${INCLUDE_DIR}/*.h")
if(NOT _headers)
  message(FATAL_ERROR "No public headers found under ${INCLUDE_DIR}")
endif()

set(_forbidden_patterns
  "#include[ \t]*[<\"][^>\"]*(windows\\.h|winsock2\\.h|sddl\\.h|bcrypt\\.h|shellapi\\.h|sys/socket\\.h|sys/un\\.h|sys/mman\\.h|poll\\.h|spawn\\.h|unistd\\.h|libproc\\.h|utf8_path\\.hpp|lsp_frame\\.hpp|platform_security\\.hpp|sdk_core_embedded\\.hpp|nlohmann|Eigen|eigen3|gtest|omp\\.h)"
)

foreach(_hdr IN LISTS _headers)
  file(READ "${_hdr}" _content)
  foreach(_pat IN LISTS _forbidden_patterns)
    if(_content MATCHES "${_pat}")
      message(FATAL_ERROR "Public header '${_hdr}' matched forbidden include pattern '${_pat}'")
    endif()
  endforeach()
endforeach()

message(STATUS "Public header isolation check passed (${_headers}).")
