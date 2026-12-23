//
//  GLFWRenderWindow.cpp
//  GNXEngine
//
//  GLFW 窗口实现（Windows / macOS / Linux）
//

#if !GNX_WINDOW_SDL

#include "GLFWRenderWindow.h"
#include "Events/ApplicationEvent.h"
#include "Events/KeyEvent.h"
#include "Events/MouseEvent.h"
#include "InputState.h"

NAMESPACE_GNXENGINE_BEGIN

extern RenderCore::NativeWindow GetPlatformWindow(GLFWwindow *window);

#if GNX_OS_WINDOWS
RenderCore::NativeWindow GetPlatformWindow(GLFWwindow *window)
{
    RenderCore::NativeWindow nw;
    nw.viewHandle = glfwGetWin32Window(window);
    return nw;
}
#endif

#if GNX_OS_LINUX
#include <X11/Xlib.h>
RenderCore::NativeWindow GetPlatformWindow(GLFWwindow *window)
{
    RenderCore::NativeWindow nw;
    nw.display = glfwGetX11Display();
    nw.viewHandle = reinterpret_cast<void*>(static_cast<uintptr_t>(glfwGetX11Window(window)));
    return nw;
}
#endif

GLFWRenderWindow::GLFWRenderWindow(const WindowProps& props)
{
    mData.width = props.width;
    mData.height = props.height;
    mData.title = props.title;
    // 固定 GLFW 后端平台，避免运行时自动探测
    // Windows→Win32 / macOS→Cocoa / Linux→X11（项目使用 glfwGetX11Display/Win32 原生接口）
#if GNX_OS_MACOS
    glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_COCOA);
#elif GNX_OS_WINDOWS
    glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_WIN32);
#elif GNX_OS_LINUX
    glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
#endif
    glfwInit();
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_SCALE_TO_MONITOR, GLFW_TRUE);
    mWindow = glfwCreateWindow(mData.width, mData.height, mData.title.c_str(), NULL, NULL);

    RenderCore::NativeWindow nativeWnd = GetPlatformWindow(mWindow);

    // 在这里选择底层的渲染器类型，创建它
#if GNX_OS_WINDOWS | GNX_OS_LINUX
#if GNX_OS_WINDOWS
    auto backend = RenderCore::RenderDeviceType::DX12;
    if (const char* requested = std::getenv("GNX_RENDER_BACKEND"))
    {
        const std::string value(requested);
        if (value == "vulkan")
            backend = RenderCore::RenderDeviceType::VULKAN;
        else if (value == "dx12")
            backend = RenderCore::RenderDeviceType::DX12;
    }
#else
    auto backend = RenderCore::RenderDeviceType::VULKAN;
#endif
    mRenderDevice = CreateRenderDevice(backend, nativeWnd);
#elif GNX_OS_MACOS
    mRenderDevice = CreateRenderDevice(RenderCore::RenderDeviceType::METAL, nativeWnd);
#endif

    // HiDPI 支持：使用 framebuffer 的物理像素尺寸创建交换链，
    // 而不是窗口的逻辑尺寸（高 DPI 下两者不同）
    int fbWidth = 0, fbHeight = 0;
    glfwGetFramebufferSize(mWindow, &fbWidth, &fbHeight);
    mData.width = static_cast<uint32_t>(fbWidth);
    mData.height = static_cast<uint32_t>(fbHeight);

    mRenderDevice->Resize(mData.width, mData.height);
    SetVSync(false);
    Init();

}

GLFWRenderWindow::GLFWRenderWindow(const WindowProps& props, void* externalWindowHandle)
{
    mData.width = props.width;
    mData.height = props.height;
    mData.title = props.title;
    mUseExternalWindow = (externalWindowHandle != nullptr);

    if (mUseExternalWindow)
    {
        // 使用外部窗口（如 Qt）
        // 设置输入模式为 Event，由 Qt 事件驱动输入状态
        InputState::GetInstance().SetMode(InputMode::Event);

        // 固定 GLFW 后端平台（与独立窗口保持一致）
#if GNX_OS_MACOS
        glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_COCOA);
#elif GNX_OS_WINDOWS
        glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_WIN32);
#elif GNX_OS_LINUX
        glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
#endif
        glfwInit();

        // 创建一个隐藏的 GLFW 窗口用于事件轮询
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        mWindow = glfwCreateWindow(1, 1, "Hidden GLFW Window", NULL, NULL);

        // 使用外部窗口句柄创建 RenderDevice
        RenderCore::NativeWindow nw;
        nw.viewHandle = externalWindowHandle;
#if GNX_OS_WINDOWS
        auto backend = RenderCore::RenderDeviceType::DX12;
        if (const char* requested = std::getenv("GNX_RENDER_BACKEND"))
            if (std::string(requested) == "vulkan")
                backend = RenderCore::RenderDeviceType::VULKAN;
        mRenderDevice = CreateRenderDevice(backend, nw);
#elif GNX_OS_MACOS
        mRenderDevice = CreateRenderDevice(RenderCore::RenderDeviceType::METAL, nw);
#elif GNX_OS_LINUX
		mRenderDevice = CreateRenderDevice(RenderCore::RenderDeviceType::VULKAN, nw);
#endif

        mRenderDevice->Resize(mData.width, mData.height);
        SetVSync(false);

    }
}

GLFWRenderWindow::~GLFWRenderWindow()
{
    Shutdown();
}

void GLFWRenderWindow::SetEventCallback(const EventCallbackFunc& callback)
{
    mData.eventCallback = callback;
}

inline void GLFWRenderWindow::SetVSync(bool enabled)
{
    if (enabled)
    {
        glfwSwapInterval(1);
    }
    else
    {
        glfwSwapInterval(0);
    }

    mData.VSync = enabled;
}

void GLFWRenderWindow::Resize(uint32_t width, uint32_t height)
{
    mData.width = width;
    mData.height = height;
    
    mRenderDevice->Resize(width, height);
}

void GLFWRenderWindow::Shutdown()
{
    // 幂等：析构函数也会调用本函数，若不置空 mWindow，
    // 再次调用会对已销毁的窗口指针重复 glfwDestroyWindow（悬垂指针/崩溃）。
    if (mWindow != nullptr)
    {
        glfwDestroyWindow(mWindow);
        mWindow = nullptr;
    }
    glfwTerminate();
}

bool GLFWRenderWindow::ShouldClose() const
{
    return glfwWindowShouldClose(mWindow);
}

void GLFWRenderWindow::RequestClose()
{
    if (mWindow)
    {
        glfwSetWindowShouldClose(mWindow, GLFW_TRUE);
    }
}

void GLFWRenderWindow::Init()
{
    // 只在使用 GLFW 窗口时才设置回调
    if (!mUseExternalWindow)
    {
        glfwSetWindowUserPointer(mWindow, &mData);

        // Set GLFW callbacks
        // HiDPI 支持：使用 framebuffer 尺寸回调（物理像素），
        // 而不是窗口尺寸回调（逻辑像素），确保高 DPI 下渲染分辨率正确
        glfwSetFramebufferSizeCallback(mWindow, [](GLFWwindow* window, int width, int height)
        {
            WindowData& data = *(WindowData*)glfwGetWindowUserPointer(window);
            data.width = static_cast<uint32_t>(width);
            data.height = static_cast<uint32_t>(height);

            WindowResizeEvent event(width, height);
            data.eventCallback(event);
        });

        glfwSetWindowCloseCallback(mWindow, [](GLFWwindow* window)
        {
            WindowData& data = *(WindowData*)glfwGetWindowUserPointer(window);
            WindowCloseEvent event;
            data.eventCallback(event);
        });

        glfwSetKeyCallback(mWindow, [](GLFWwindow* window, int key, int scancode, int action, int mods)
        {
            WindowData& data = *(WindowData*)glfwGetWindowUserPointer(window);

            switch (action)
            {
                case GLFW_PRESS:
                {
                    InputState::GetInstance().SetKeyState((KeyCode)key, true);
                    KeyPressedEvent event(key, 0);
                    data.eventCallback(event);
                    break;
                }
                case GLFW_RELEASE:
                {
                    InputState::GetInstance().SetKeyState((KeyCode)key, false);
                    KeyReleasedEvent event(key);
                    data.eventCallback(event);
                    break;
                }
                case GLFW_REPEAT:
                {
                    InputState::GetInstance().SetKeyState((KeyCode)key, true);
                    KeyPressedEvent event(key, true);
                    data.eventCallback(event);
                    break;
                }
            }
        });

        glfwSetMouseButtonCallback(mWindow, [](GLFWwindow* window, int button, int action, int mods)
        {
            WindowData& data = *(WindowData*)glfwGetWindowUserPointer(window);

            switch (action)
            {
                case GLFW_PRESS:
                {
                    InputState::GetInstance().SetMouseButtonState((MouseCode)button, true);
                    MouseButtonPressedEvent event(button);
                    data.eventCallback(event);
                    break;
                }
                case GLFW_RELEASE:
                {
                    InputState::GetInstance().SetMouseButtonState((MouseCode)button, false);
                    MouseButtonReleasedEvent event(button);
                    data.eventCallback(event);
                    break;
                }
            }
        });

        glfwSetScrollCallback(mWindow, [](GLFWwindow* window, double xOffset, double yOffset)
        {
            WindowData& data = *(WindowData*)glfwGetWindowUserPointer(window);

            // 标准化滚轮的数值
            if (yOffset < 0)
            {
                yOffset = -120;
            }
            else if (yOffset > 0)
            {
                yOffset = 120;
            }

            InputState::GetInstance().UpdateMouseScroll((float)xOffset, (float)yOffset);
            MouseScrolledEvent event((float)xOffset, (float)yOffset);
            data.eventCallback(event);
        });

        glfwSetCursorPosCallback(mWindow, [](GLFWwindow* window, double xPos, double yPos)
        {
            WindowData& data = *(WindowData*)glfwGetWindowUserPointer(window);

            InputState::GetInstance().SetMousePosition((float)xPos, (float)yPos);
            MouseMovedEvent event((float)xPos, (float)yPos);
            data.eventCallback(event);
        });
    }
}

void GLFWRenderWindow::TriggerEventCallback(Event& event)
{
    if (mData.eventCallback) 
    {
        mData.eventCallback(event);
    }
}

NAMESPACE_GNXENGINE_END

#endif // !GNX_WINDOW_SDL
