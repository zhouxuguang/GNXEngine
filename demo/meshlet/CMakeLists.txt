add_executable(meshlet
    main.cpp
    MeshletFrameWork.cpp
    MeshletFrameWork.h
    MeshletGpuCull.cpp
    MeshletGpuCull.h
    MeshletGpuCullValidation.cpp
    MeshletLOD.cpp
    MeshletLOD.h
    MeshletBVHView.cpp
    MeshletValidation.cpp
)

target_link_libraries(meshlet GNXEngine imgui_headers)
set_property(TARGET meshlet PROPERTY FOLDER "demo/meshlet")

# The shader loader prefers packaged assets. Rebuild them together with the
# demo so the reflected buffer layouts cannot lag behind the C++ side.
if(NOT IOS AND NOT ANDROID)
    get_filename_component(MESHLET_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
    set(MESHLET_BUILTIN "${MESHLET_ROOT}/Engine/Shader/built-in")
    set(MESHLET_ASSETS "${MESHLET_ROOT}/data_asset/Shader")
    set(MESHLET_FORMATS spirv)
    if(WIN32)
        list(APPEND MESHLET_FORMATS dxil)
    elseif(APPLE)
        list(APPEND MESHLET_FORMATS msl_macos)
    endif()
    foreach(shader IN ITEMS MeshletDemo MeshletCullInit MeshletNodeCull MeshletBuildIndirectArgs)
        set(source "${MESHLET_BUILTIN}/MeshShader/${shader}.shader")
        set(includes "${MESHLET_BUILTIN}/MeshShader/MeshletTraversal.hlsl")
        if(NOT shader STREQUAL "MeshletCullInit")
            list(APPEND includes "${MESHLET_BUILTIN}/MeshShader/MeshletParams.hlsl")
        endif()
        if(shader STREQUAL "MeshletDemo" OR shader STREQUAL "MeshletNodeCull")
            list(APPEND includes "${MESHLET_BUILTIN}/GNXEngineVariables.hlsl" "${MESHLET_BUILTIN}/Culling.hlsl"
                "${MESHLET_BUILTIN}/MeshShader/MeshletLOD.hlsl")
        endif()
        foreach(format IN LISTS MESHLET_FORMATS)
            set(output "MeshShader/${shader}.${format}.gnxasset")
            add_custom_command(OUTPUT "${MESHLET_ASSETS}/${output}"
                COMMAND ${CMAKE_COMMAND} -E make_directory "${MESHLET_ASSETS}/MeshShader"
                COMMAND ${CMAKE_COMMAND} -E chdir "${MESHLET_ASSETS}"
                    $<TARGET_FILE:shader_compile> "${source}" -a -f ${format} -o "${output}"
                DEPENDS shader_compile "${source}" ${includes}
                VERBATIM)
            list(APPEND MESHLET_OUTPUTS "${MESHLET_ASSETS}/${output}")
        endforeach()
    endforeach()
    add_custom_target(meshlet_shaders DEPENDS ${MESHLET_OUTPUTS})
    add_dependencies(meshlet meshlet_shaders)
endif()
