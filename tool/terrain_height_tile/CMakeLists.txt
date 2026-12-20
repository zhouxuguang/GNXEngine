add_executable(terrain_height_tile main.cpp)
target_include_directories(terrain_height_tile SYSTEM PRIVATE
    ${PROJECT_SOURCE_DIR}/Engine/Runtime/RenderSystem/include)
set_property(TARGET terrain_height_tile PROPERTY FOLDER "Tool")
