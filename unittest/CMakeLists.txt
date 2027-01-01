cmake_minimum_required(VERSION 3.17)

# 尝试从系统中查找 Catch2，找不到则通过 FetchContent 下载
find_package(Catch2 QUIET)

if(NOT Catch2_FOUND)
    include(FetchContent)

    FetchContent_Declare(
      Catch2
      GIT_REPOSITORY https://github.com/catchorg/Catch2.git
      GIT_TAG        v3.3.2
    )
    FetchContent_MakeAvailable(Catch2)

    # 将 Catch2 相关目标放入 ThirdParty/Catch2 文件夹
    set_property(TARGET Catch2 PROPERTY FOLDER "ThirdParty/Catch2")
    set_property(TARGET Catch2WithMain PROPERTY FOLDER "ThirdParty/Catch2")
endif()

enable_testing()

# BaseLib 单元测试
add_executable(test_baselib test_baselib.cpp)
target_link_libraries(test_baselib PRIVATE Catch2::Catch2WithMain BaseLib)
target_compile_definitions(test_baselib PRIVATE MATH3D_EXPORTS)
set_property(TARGET test_baselib PROPERTY FOLDER "unittest")
source_group("Source Files" FILES test_baselib.cpp)

add_test(NAME test_baselib COMMAND test_baselib)

# MathUtil 单元测试
# MathUtil 的 PRIVATE 依赖 BaseLib 不会传递，需要显式链接
add_executable(test_mathutil test_mathutil.cpp)
target_link_libraries(test_mathutil PRIVATE Catch2::Catch2WithMain MathUtil BaseLib)
target_compile_definitions(test_mathutil PRIVATE MATH3D_EXPORTS)
set_property(TARGET test_mathutil PROPERTY FOLDER "unittest")
source_group("Source Files" FILES test_mathutil.cpp)

add_test(NAME test_mathutil COMMAND test_mathutil)

add_executable(test_allocator test_allocator.cpp)
target_link_libraries(test_allocator PRIVATE Catch2::Catch2WithMain Allocator BaseLib tbb tbbmalloc mimalloc)
set_property(TARGET test_allocator PROPERTY FOLDER "unittest")
source_group("Source Files" FILES test_allocator.cpp)

add_test(NAME test_allocator COMMAND test_allocator)

# 代码审计缺陷的复现 / 回归测试（见 doc/BugAuditReport.md）
# 这些用例覆盖 ImageCodec / MathUtil / RenderSystem(Camera) 的已修复缺陷。
# 只链接 GNXEngine 共享库：MathUtil / ImageCodec / RenderSystem 的符号均已由其导出，
# 若再直接链接 BaseLib/MathUtil 这类 OBJECT 库，会因缺少其第三方依赖（zlib 等）而链接失败。
add_executable(test_bugfixes test_bugfixes.cpp)
target_link_libraries(test_bugfixes PRIVATE Catch2::Catch2WithMain GNXEngine)
target_compile_definitions(test_bugfixes PRIVATE MATH3D_EXPORTS)
set_property(TARGET test_bugfixes PROPERTY FOLDER "unittest")
source_group("Source Files" FILES test_bugfixes.cpp)

add_test(NAME test_bugfixes COMMAND test_bugfixes)

add_executable(test_clustered_lighting test_clustered_lighting.cpp)
target_link_libraries(test_clustered_lighting PRIVATE Catch2::Catch2WithMain GNXEngine)
target_compile_definitions(test_clustered_lighting PRIVATE MATH3D_EXPORTS)
set_property(TARGET test_clustered_lighting PROPERTY FOLDER "unittest")
add_test(NAME test_clustered_lighting COMMAND test_clustered_lighting)

add_executable(test_meshlet_sort test_meshlet_sort.cpp)
target_link_libraries(test_meshlet_sort PRIVATE Catch2::Catch2WithMain GNXEngine meshoptimizer)
set_property(TARGET test_meshlet_sort PROPERTY FOLDER "unittest")
add_test(NAME test_meshlet_sort COMMAND test_meshlet_sort)

add_executable(test_meshlet_pages test_meshlet_pages.cpp)
target_link_libraries(test_meshlet_pages PRIVATE Catch2::Catch2WithMain GNXEngine meshoptimizer)
set_property(TARGET test_meshlet_pages PROPERTY FOLDER "unittest")
add_test(NAME test_meshlet_pages COMMAND test_meshlet_pages)

add_executable(test_meshlet_hierarchy test_meshlet_hierarchy.cpp)
target_link_libraries(test_meshlet_hierarchy PRIVATE Catch2::Catch2WithMain GNXEngine meshoptimizer)
set_property(TARGET test_meshlet_hierarchy PROPERTY FOLDER "unittest")
add_test(NAME test_meshlet_hierarchy COMMAND test_meshlet_hierarchy)

add_executable(test_meshlet_clusters test_meshlet_clusters.cpp)
target_link_libraries(test_meshlet_clusters PRIVATE Catch2::Catch2WithMain GNXEngine meshoptimizer)
set_property(TARGET test_meshlet_clusters PROPERTY FOLDER "unittest")
add_test(NAME test_meshlet_clusters COMMAND test_meshlet_clusters)

add_executable(test_meshlet_lod test_meshlet_lod.cpp ../demo/meshlet/MeshletLOD.cpp)
target_include_directories(test_meshlet_lod PRIVATE ../demo/meshlet)
target_link_libraries(test_meshlet_lod PRIVATE Catch2::Catch2WithMain GNXEngine meshoptimizer)
set_property(TARGET test_meshlet_lod PROPERTY FOLDER "unittest")
add_test(NAME test_meshlet_lod COMMAND test_meshlet_lod)

# Requires a desktop session, the demo assets and hardware with Task/Mesh support.
option(GNX_MESHLET_GPU_TESTS "Run Meshlet LOD validation on the available desktop backends" OFF)
if(GNX_MESHLET_GPU_TESTS AND TARGET meshlet AND NOT APPLE AND NOT ANDROID)
    set(meshlet_backends vulkan)
    if(WIN32)
        list(APPEND meshlet_backends dx12)
    endif()
    foreach(backend IN LISTS meshlet_backends)
        add_test(NAME test_meshlet_lod_${backend} COMMAND meshlet --validate-lod)
        set_tests_properties(test_meshlet_lod_${backend} PROPERTIES
            ENVIRONMENT "GNX_RENDER_BACKEND=${backend}" RUN_SERIAL TRUE TIMEOUT 120 LABELS gpu)
    endforeach()

    # Request the validation layer when installed, including for Release runs.
    # CTest may not have a console on Windows. Send layer diagnostics directly
    # to stdout so a matching selection mask cannot hide an invalid draw or copy.
    set_property(TEST test_meshlet_lod_vulkan APPEND PROPERTY ENVIRONMENT
        "VK_LOADER_LAYERS_ENABLE=VK_LAYER_KHRONOS_validation"
        "VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true"
        "VK_KHRONOS_VALIDATION_DEBUG_ACTION=VK_DBG_LAYER_ACTION_LOG_MSG"
        "VK_KHRONOS_VALIDATION_LOG_FILENAME=stdout"
        "VK_KHRONOS_VALIDATION_REPORT_FLAGS=error")
    set_property(TEST test_meshlet_lod_vulkan PROPERTY FAIL_REGULAR_EXPRESSION
        "Validation Error|VUID-|SYNC-HAZARD-")
endif()
