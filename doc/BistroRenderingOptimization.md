# GNXEngine Bistro 渲染优化记录

这轮工作先修复了 SSAO 算完后未参与光照的问题，再分别优化 GPU 上的 SSAO 和 CPU 上的绘制提交。在 Apple M5 Pro 上，SSAO 两个 pass 的合计 GPU 耗时中位数从 **3.453 ms 降到 0.868 ms（降低 74.9%）**。开启 Metal API Validation 和抓帧支持时，Bistro Debug 固定机位的整帧中位数从 **79.0 ms 降到 36.3 ms（降低约 54%）**。

## SSAO 接线与 GPU 优化

1. **把 SSAO 接入延迟光照。** 原先 FrameGraph 已生成、传递并绑定 `gSSAO`，但 `DeferredLighting.shader` 没有采样它。修复后，屏幕空间 AO 只衰减间接漫反射，保留原有材质 AO。关闭 SSAO 时绑定遮蔽系数为 `1.0` 的占位纹理，维持原有光照。Bistro 的构建目标也会生成更新后的 `DeferredLighting` shader。 [DeferredLighting.shader](../Engine/Shader/built-in/DeferredLighting.shader) · [DeferredLightingPass.cpp](../Engine/Runtime/RenderSystem/source/DeferredLightingPass.cpp)
2. **降低 SSAO 输出分辨率和采样数。** 原配置在全分辨率下每像素采样 64 次。最终配置在半宽、半高的 AO 纹理上每像素采样 24 次，主 framebuffer 仍为 `2560×1440`。采样核按实际采样数生成。半分辨率加 32 次采样的初版实测降低 69.6%，调整为 24 次后达到 74.9%。 [DeferredSceneRenderer.cpp](../Engine/Runtime/RenderSystem/source/DeferredSceneRenderer.cpp) · [SSAOPass.cpp](../Engine/Runtime/RenderSystem/source/SSAOPass.cpp)
3. **让模糊步长匹配实际 AO 尺寸。** 保留 `5×5` 双边滤波，AO 计算和模糊都在 `1280×720` 执行。滤波从 AO 输入纹理读取尺寸，以一个 AO texel 为步长。`SSAOBlur` 已加入 Bistro 的 shader 构建依赖。 [SSAOBlur.shader](../Engine/Shader/built-in/SSAOBlur.shader) · [Bistro CMakeLists.txt](../demo/bistro/CMakeLists.txt)

固定 `BistroExterior` 相机，预热 40 帧后各采样 120 帧。SSAO 和 Blur 分别使用 Metal fragment 阶段时间戳，合计项取每帧两段之和的中位数。整帧 GPU 一行使用该帧 Metal 命令缓冲区的执行时间。

| 指标 | 全分辨率、64 次采样 | 半分辨率、24 次采样 |
| --- | ---: | ---: |
| `SSAOPass_SSAO` 中位数 | 3.011 ms | 0.597 ms |
| `SSAOPass_Blur` 中位数 | 0.442 ms | 0.271 ms |
| **SSAO 合计中位数** | **3.453 ms** | **0.868 ms** |
| 整帧 GPU 中位数 | 8.085 ms | 6.790 ms |

## Debug 整帧的 CPU 提交优化

同一 Debug 构建直接启动时，固定机位的整帧中位数约为 22.7 ms。在开启 Metal API Validation 和抓帧支持后，实测约为 79.0 ms。主线程调用栈采样显示，深度预处理、阴影和 GBuffer 的绘制提交是主要开销，其中有大量重复的 Metal 管线状态设置，也有绘制列表及材质引用的复制和析构。

- **Metal 管线状态去重。** 同一个 render encoder 已绑定同一管线时，跳过重复的管线和固定状态设置。若调用过动态 `SetFillMode`，再次绑定同一管线时仍恢复管线的填充模式。 [MTLRenderEncoder.mm](../Engine/Runtime/RenderCore/source/metal/MTLRenderEncoder.mm)
- **FrameGraph 接管绘制列表。** 深度预处理、阴影和 GBuffer 把构建好的列表移动到 pass 自有数据。FrameGraph 同步执行的 setup 可以借用构建参数，延迟执行的回调从 pass data 读取列表。 [DepthRenderer.cpp](../Engine/Runtime/RenderSystem/source/DepthRenderer.cpp) · [ShadowMapModule.cpp](../Engine/Runtime/RenderSystem/source/ShadowMapModule.cpp) · [GBufferRenderer.cpp](../Engine/Runtime/RenderSystem/source/GBufferRenderer.cpp)
- **逐物体绘制借用材质列表。** `RenderInfo::materials` 使用 `std::span<const MaterialPtr>`，绘制调用期间借用仍由网格或 pass 持有的列表，避免逐物体复制材质向量及其中的 `shared_ptr`。 [MeshDrawUtil.h](../Engine/Runtime/RenderSystem/include/mesh/MeshDrawUtil.h)

下表是开启 `MTL_DEBUG_LAYER=1` 和 `MTL_CAPTURE_ENABLED=1` 的固定机位 Debug 对照。各组使用同一 SSAO 优化配置，预热 40 帧后各采样 120 帧。整帧时间取相邻两次 `RenderFrame` 开始的时间差。

| CPU 改动组合 | 整帧中位数 | 状态 |
| --- | ---: | --- |
| CPU 提交优化前 | 79.0 ms | 对照 |
| 仅 Metal 管线状态去重 | 48.3 ms | 拆分对照 |
| 管线去重 + FrameGraph 绘制列表与材质复制优化 | **36.3 ms** | 当前版本，P95 为 **37.0 ms** |
| 三项 CPU 改动 + 实验性纹理与采样器缓存 | 32.3 ms | 实验版本，缓存已撤回 |

当前版本在同样的 Metal 设置下跑自动镜头，采样窗口的中位数为 **36.3 ms**，P95 为 **37.2 ms**。自动镜头按实际播放时间推进，因此不同构建的采样窗口可能经过不同的镜头位置，固定机位数据用于直接比较。

## 提交与复测

| 提交 | 内容 |
| --- | --- |
| `6bf9ff96` | 将 SSAO 应用于延迟光照 |
| `9db64ba7` | 降低 SSAO 分辨率和采样数 |
| `0e1ef210` | 跳过重复的 Metal 图形管线绑定 |
| `6f31c626` | 减少 FrameGraph 绘制列表和材质复制 |

使用同一机型、相机、实际 framebuffer 尺寸和 Metal 验证选项运行两个版本。`GNX_SSAO_REFERENCE=1` 可恢复全分辨率、64 次采样的对照配置。

```sh
cmake --build build --config Debug --target bistro
./build/Debug/bistro --static BistroExterior
GNX_SSAO_REFERENCE=1 ./build/Debug/bistro --static BistroExterior
```

本轮使用的程序化 `.gputrace` 抓帧、Metal GPU 时间戳和 Bistro CPU 帧间隔记录属于本地测量工具。拥有这份本地诊断改动时，可以用 `GNX_METAL_CAPTURE_PATH` 保存 Xcode 抓帧，用 `GNX_METAL_PROFILE_SSAO=1` 记录 GPU 两段分别的耗时，或用 `GNX_BISTRO_PROFILE_FRAME=1` 记录整帧间隔与主线程帧内工作时间。抓帧与计时分开运行，减少采集本身对结果的影响。

以上数据来自本机 Apple M5 Pro 和 macOS Metal。Bistro Debug 已完成构建与运行验证，画面像素对照和手机端性能仍待验证。
