include_guard(GLOBAL)

# Runs `vivarium codegen` using the standalone Rust `vivarium` CLI (zero .NET dependency).
function(vivarium_codegen target_name)
    cmake_parse_arguments(VC "" "CONFIG;SCHEMA;OUT_DIR;NAMESPACE;CLI" "" ${ARGN})
    if(NOT VC_CLI)
        find_program(VC_CLI vivarium REQUIRED)
    endif()
    set(_args codegen --lang cpp --out "${VC_OUT_DIR}")
    if(VC_CONFIG)
        list(APPEND _args --config "${VC_CONFIG}")
    elseif(VC_SCHEMA)
        list(APPEND _args --schema "${VC_SCHEMA}")
    endif()
    if(VC_NAMESPACE)
        list(APPEND _args --namespace "${VC_NAMESPACE}")
    endif()
    add_custom_target(${target_name}_codegen
        COMMAND "${VC_CLI}" ${_args}
        COMMENT "Generating Vivarium C++20 contract for ${target_name}"
        VERBATIM
    )
    add_dependencies(${target_name} ${target_name}_codegen)
endfunction()

# Provisions a portable CPython runtime alongside a CMake executable target via `vivarium python bundle`.
function(vivarium_bundle_python target_name)
    cmake_parse_arguments(VP "" "VERSION;DISTRIBUTION;CACHE_DIR;OUTPUT_SUBDIR;CLI" "PACKAGES" ${ARGN})
    if(NOT VP_CLI)
        find_program(VP_CLI vivarium REQUIRED)
    endif()
    if(NOT VP_OUTPUT_SUBDIR)
        set(VP_OUTPUT_SUBDIR "python")
    endif()
    set(_args python bundle --output-dir "$<TARGET_FILE_DIR:${target_name}>" --output-subdir "${VP_OUTPUT_SUBDIR}")
    if(VP_VERSION)
        list(APPEND _args --version "${VP_VERSION}")
    endif()
    if(VP_DISTRIBUTION)
        list(APPEND _args --distribution "${VP_DISTRIBUTION}")
    endif()
    if(VP_CACHE_DIR)
        list(APPEND _args --cache-dir "${VP_CACHE_DIR}")
    endif()
    foreach(_pkg IN LISTS VP_PACKAGES)
        list(APPEND _args --package "${_pkg}")
    endforeach()
    add_custom_command(TARGET ${target_name} POST_BUILD
        COMMAND "${VP_CLI}" ${_args}
        COMMENT "Bundling portable CPython for ${target_name}"
        VERBATIM
    )
endfunction()
