# Generates a C++ header embedding python/vivarium_sdk_core/*.py as exact raw byte arrays.
if(NOT DEFINED CORE_DIR OR NOT DEFINED OUT_FILE)
  message(FATAL_ERROR "CORE_DIR and OUT_FILE must be provided.")
endif()

set(_core_files
  "_errors.py"
  "_transport.py"
  "_discovery.py"
  "_transaction.py"
  "_shm.py"
  "_client.py"
)

get_filename_component(_out_dir "${OUT_FILE}" DIRECTORY)
file(MAKE_DIRECTORY "${_out_dir}")

set(_out "#pragma once\n\n")
string(APPEND _out "#include <cstddef>\n")
string(APPEND _out "#include <string_view>\n\n")
string(APPEND _out "namespace vivarium::embedded_sdk {\n\n")
string(APPEND _out "struct EmbeddedFile {\n")
string(APPEND _out "    std::string_view name;\n")
string(APPEND _out "    const unsigned char* data;\n")
string(APPEND _out "    std::size_t size;\n")
string(APPEND _out "};\n\n")

set(_table_entries "")

foreach(_fname IN LISTS _core_files)
  set(_src "${CORE_DIR}/${_fname}")
  if(NOT EXISTS "${_src}")
    message(FATAL_ERROR "Missing SDK core source file: ${_src}")
  endif()

  string(REGEX REPLACE "[^a-zA-Z0-9]" "_" _sym "${_fname}")
  file(READ "${_src}" _hex HEX)
  string(LENGTH "${_hex}" _hex_len)
  math(EXPR _byte_count "${_hex_len} / 2")

  string(APPEND _out "inline constexpr unsigned char k_${_sym}[] = {\n")
  if(_byte_count GREATER 0)
    # Format hex pairs as comma-separated 0xNN byte literals wrapped at 16 bytes per line.
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _bytes "${_hex}")
    string(REGEX REPLACE "((0x[0-9a-f][0-9a-f],){16})" "    \\1\n" _wrapped "${_bytes}")
    string(REGEX REPLACE "\n(0x)" "\n    \\1" _wrapped "${_wrapped}")
    if(NOT _wrapped MATCHES "^    ")
      set(_wrapped "    ${_wrapped}")
    endif()
    string(APPEND _out "${_wrapped}\n")
  else()
    string(APPEND _out "    0x00\n")
  endif()
  string(APPEND _out "};\n")
  string(APPEND _out "inline constexpr std::size_t k_${_sym}_size = ${_byte_count};\n\n")

  string(APPEND _table_entries "    EmbeddedFile{\"${_fname}\", k_${_sym}, k_${_sym}_size},\n")
endforeach()

string(APPEND _out "inline constexpr EmbeddedFile k_core_files[] = {\n")
string(APPEND _out "${_table_entries}")
string(APPEND _out "};\n\n")
string(APPEND _out "inline constexpr std::size_t k_core_file_count = sizeof(k_core_files) / sizeof(k_core_files[0]);\n\n")
string(APPEND _out "} // namespace vivarium::embedded_sdk\n")

file(WRITE "${OUT_FILE}" "${_out}")
