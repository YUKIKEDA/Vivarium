include_guard(GLOBAL)

# Copies vivarium_ffi.dll beside target_name on Windows when consuming the installed package.
function(vivarium_copy_runtime_dlls target_name)
    if(WIN32 AND TARGET Vivarium::vivarium_ffi)
        add_custom_command(TARGET ${target_name} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:Vivarium::vivarium_ffi>"
                "$<TARGET_FILE_DIR:${target_name}>"
            COMMENT "Copying vivarium_ffi.dll beside ${target_name}"
            VERBATIM
        )
    endif()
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
