add_executable(ocean main.cpp)
target_link_libraries(ocean PRIVATE GNXEngine AssetManager)
set_property(TARGET ocean PROPERTY FOLDER "demo/ocean")

set(ocean_shader_dir "${PROJECT_SOURCE_DIR}/Engine/Shader/built-in/Ocean")
set(ocean_output_dir "${PROJECT_SOURCE_DIR}/data_asset/Shader/Ocean")
set(ocean_shaders
    OceanFFT_InitSpectrum
    OceanFFT_UpdateSpectrum
    OceanFFT_Horizontal
    OceanFFT_Vertical
    OceanFFT_Assemble
    OceanSubdivisionClear
    OceanSubdivisionIndex
    OceanSubdivisionMark
    OceanSubdivisionUpdate
    OceanSubdivisionCull
    OceanSky
    OceanSurface)
file(GLOB ocean_headers CONFIGURE_DEPENDS "${ocean_shader_dir}/*.hlsl")

if(WIN32)
    set(ocean_formats spirv dxil)
elseif(APPLE)
    set(ocean_formats msl_macos)
else()
    set(ocean_formats spirv)
endif()

set(ocean_outputs)
foreach(shader IN LISTS ocean_shaders)
    set(source "${ocean_shader_dir}/${shader}.shader")
    foreach(format IN LISTS ocean_formats)
        set(output "${ocean_output_dir}/${shader}.${format}.gnxasset")
        add_custom_command(OUTPUT "${output}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${ocean_output_dir}"
            COMMAND $<TARGET_FILE:shader_compile> "${source}" -a -f ${format} -o "${output}"
            DEPENDS shader_compile "${source}" ${ocean_headers}
                "${ocean_shader_dir}/../FullscreenTriangle.hlsl"
                "${ocean_shader_dir}/../Culling.hlsl"
                "${ocean_shader_dir}/../Surface/AdaptiveTriangle.hlsl"
                "${ocean_shader_dir}/../Surface/IndexedDrawCommand.hlsl"
                "${ocean_shader_dir}/../Surface/PatchCull.hlsl"
            VERBATIM)
        list(APPEND ocean_outputs "${output}")
    endforeach()
endforeach()
add_custom_target(ocean_demo_shaders DEPENDS ${ocean_outputs})
set_property(TARGET ocean_demo_shaders PROPERTY FOLDER "demo/ocean")
add_dependencies(ocean ocean_demo_shaders)
