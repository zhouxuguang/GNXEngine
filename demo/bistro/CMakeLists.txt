add_executable(bistro main.cpp BistroTextures.cpp BistroScene.cpp)
target_link_libraries(bistro PRIVATE GNXEngine AssetManager assimp nlohmann_json imgui_headers)
set_property(TARGET bistro PROPERTY FOLDER "demo/bistro")

get_filename_component(BISTRO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(BISTRO_SHADER_DIR "${BISTRO_ROOT}/Engine/Shader/built-in")
set(BISTRO_SHADER_FORMATS spirv)
set(BISTRO_SHADER_OUTPUTS)
if(WIN32)
    list(APPEND BISTRO_SHADER_FORMATS dxil)
elseif(APPLE)
    list(APPEND BISTRO_SHADER_FORMATS msl_macos)
endif()

foreach(shader IN ITEMS
        BasePass DeferredLighting DepthGenerateMasked FXAA ImGui SSAOBlur SSRTrace SSRComposite TAA
        TransparentGeometry TransparentComposite
        Atmosphere/NewSkyTransmittance Atmosphere/NewSkyMultiScattering Atmosphere/NewSkyView
        Atmosphere/NewSkyAerialPerspective Atmosphere/NewSkyComposite)
    set(shader_dependencies)
    if(shader STREQUAL "DeferredLighting" OR shader STREQUAL "TransparentGeometry")
        list(APPEND shader_dependencies
            "${BISTRO_SHADER_DIR}/SceneLights.hlsl"
            "${BISTRO_SHADER_DIR}/ShadowSampling.hlsl"
            "${BISTRO_SHADER_DIR}/StandardBRDF.hlsl")
    endif()
    if(shader STREQUAL "DeferredLighting")
        list(APPEND shader_dependencies
            "${BISTRO_SHADER_DIR}/Lighting.hlsl"
            "${BISTRO_SHADER_DIR}/FullscreenTriangle.hlsl")
    elseif(shader STREQUAL "TAA" OR shader STREQUAL "SSRTrace" OR shader STREQUAL "SSRComposite")
        list(APPEND shader_dependencies
            "${BISTRO_SHADER_DIR}/FullscreenTriangle.hlsl")
    elseif(shader STREQUAL "TransparentComposite")
        list(APPEND shader_dependencies
            "${BISTRO_SHADER_DIR}/FullscreenTriangle.hlsl")
    elseif(shader MATCHES "^Atmosphere/")
        list(APPEND shader_dependencies
            "${BISTRO_SHADER_DIR}/Atmosphere/AtmosphereDefine.hlsl"
            "${BISTRO_SHADER_DIR}/Atmosphere/NewSkyAtmosphereCommon.hlsl"
            "${BISTRO_SHADER_DIR}/FullscreenTriangle.hlsl")
    endif()
    set(shader_output "${BISTRO_ROOT}/data_asset/Shader/${shader}")
    get_filename_component(shader_output_dir "${shader_output}" DIRECTORY)
    foreach(format IN LISTS BISTRO_SHADER_FORMATS)
        set(output "${shader_output}.${format}.gnxasset")
        add_custom_command(OUTPUT "${output}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${shader_output_dir}"
            COMMAND $<TARGET_FILE:shader_compile> "${BISTRO_SHADER_DIR}/${shader}.shader" -a -f ${format} -o "${output}"
            DEPENDS shader_compile "${BISTRO_SHADER_DIR}/${shader}.shader"
                "${BISTRO_SHADER_DIR}/GNXEngineVariables.hlsl"
                "${BISTRO_SHADER_DIR}/GNXEngineCommon.hlsl"
                "${BISTRO_SHADER_DIR}/GBufferCommon.hlsl"
                "${BISTRO_SHADER_DIR}/ToneMapping.hlsl"
                ${shader_dependencies}
            VERBATIM)
        list(APPEND BISTRO_SHADER_OUTPUTS "${output}")
    endforeach()
endforeach()
add_custom_target(bistro_shaders DEPENDS ${BISTRO_SHADER_OUTPUTS})
add_dependencies(bistro bistro_shaders)
