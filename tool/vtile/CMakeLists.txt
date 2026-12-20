add_executable(vtile main.cpp Image.cpp)
target_include_directories(vtile SYSTEM PRIVATE
    ${PROJECT_SOURCE_DIR}/Engine/Runtime/RenderSystem/include
    ${PROJECT_SOURCE_DIR}/ThirdParty/glfw/glfw/deps
)
target_link_libraries(vtile PRIVATE miniz)
set_property(TARGET vtile PROPERTY FOLDER "Tool")
