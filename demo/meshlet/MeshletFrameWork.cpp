#include "MeshletFrameWork.h"
#include "Runtime/BaseLib/include/LogService.h"
#include "Runtime/RenderCore/include/CommandQueue.h"
#include "Runtime/RenderSystem/include/RenderEngine.h"
#include "Runtime/RenderSystem/include/SceneManager.h"
#include "Runtime/RenderSystem/include/ShaderAssetLoader.h"
#include <imgui.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>

using namespace RenderCore;
using namespace RenderSystem;
using namespace mathutil;
using MeshletLOD::Capture;
using MeshletLOD::ViewMode;

MeshletFrameWork::MeshletFrameWork(const GNXEngine::WindowProps& props, MeshletOptions options)
    : AppFrameWork(props), mOptions(std::move(options)), mWidth(props.width), mHeight(props.height)
{
}

void MeshletFrameWork::Fail(const char* reason)
{
    std::fprintf(stderr, "Meshlet: %s\n", reason);
    mExitCode = 1;
    GNXEngine::GetRenderWindow()->RequestClose();
}

void MeshletFrameWork::Initlize()
{
    AppFrameWork::Initlize();
    mRenderDevice = GetRenderDevice();
    if (!mRenderDevice || !mRenderDevice->GetFeatures().shader.taskShader ||
        !mRenderDevice->GetFeatures().shader.meshShader)
        return Fail("Task and mesh shaders are required");

    if (!LoadMeshletData(mOptions.path, mData, mBounds, mExtent))
        return Fail("Failed to load the meshlet asset");
    mParams = MeshletLOD::MakeParams(mData);

    // UHD 630 can stall on larger Metal object grids. Keep the original MPG3 parts
    // intact and bound the number of task groups in each command.
    const auto backend = mRenderDevice->GetRenderDeviceType();
    const auto& features = mRenderDevice->GetFeatures();
    const bool intelMetal = backend == RenderDeviceType::METAL && features.deviceInfo.vendorName == "Intel";
    const auto& limits = features.limits;
    mGrid = MeshletLOD::MakeTaskGrid(limits.maxTaskWorkGroupCount[0], limits.maxTaskWorkGroupCount[1],
                                     limits.maxTaskWorkGroupTotalCount);
    if (intelMetal)
    {
        // MeshletDemo reserves every eighth mesh group on Intel. Keep the
        // padded output of a whole draw within the UHD 630's 32K mesh groups.
        constexpr uint32_t meshGroupsPerTask = ((kMeshletMaxGroupSize + 6u) / 7u) * 8u;
        mGrid.width = mGrid.batchSize = std::min(mGrid.width, 32768u / meshGroupsPerTask);
        mGrid.guardEmpty = true;
        mOptions.singleOnly = true;
    }
    if (!mGrid.batchSize)
        return Fail("Device has no usable task grid");
    mParams.groupsX = mGrid.width;
    if (mOptions.benchmark)
    {
        mShowPanel = false;
        mShowStats = false;
    }
    mInstances = MakeInstances(mExtent, mOptions.validate, mOptions.singleOnly);
    LOG_INFO("Cluster hierarchy: %u LODs, %zu groups, %u attributes per vertex",
             mData.lodCount, mData.groups.size(), mData.vertexAttributeCount);
    if (!mData.pages.empty())
        LOG_INFO("Meshlet page layout: %u root, %zu streaming, %zu group parts",
                 mData.GetRootPageCount(), mData.pages.size() - mData.GetRootPageCount(), mData.groupParts.size());
    if (mOptions.bvh)
        mParams.mode = ViewMode::BVH;
    if (!InitCullingData() || !CreatePipeline())
        return Fail("Failed to create the meshlet buffers or pipeline");

    // Size traversal by simultaneous instances, excluding the separate single-model slot.
    if ((!mOptions.direct || mOptions.validate) &&
        !mGpuCull.Init(mRenderDevice, mData, GetBVHLayout(), mOptions.singleOnly ? 1 : GridInstances,
                       mGrid, mLeavesSSBO, mLinksSSBO))
    {
        if (mOptions.validate || mOptions.benchmark)
            return Fail("Failed to initialize GPU BVH resources");
        mOptions.direct = true;
        std::fprintf(stderr, "Meshlet: GPU BVH resources unavailable, continuing with direct drawing\n");
    }

    std::printf("Meshlet path=%s batchSize=%u rowWidth=%u\n", mOptions.direct ? "direct" : "gpu-bvh",
                mGrid.batchSize, mGrid.width);

    // The demo renders directly to its target, with no temporal resolve pass.
    // Halton jitter would otherwise move a static silhouette between debug views.
    SceneManager::GetInstance()->SetTAAEnabled(false);
    SetImGuiEnabled(true);
    if (!GetImGui())
        return Fail("Failed to initialize the Meshlet debug panel");
    if (!mOptions.validate)
        mExitCode = 0;
    std::printf("Meshlet backend=%s format=MPG3 levels=%u clusters=%u groups=%zu tasks=%u nodes=%zu\n",
                backend == RenderDeviceType::DX12 ? "dx12" : backend == RenderDeviceType::VULKAN ? "vulkan" : "metal",
                mData.lodCount, mData.GetMeshletCount(), mData.groups.size(), mParams.taskCount, mData.hierarchy.nodes.size());
}

bool MeshletFrameWork::LoadMeshletData(std::string& path, MeshletFileData& data,
                                       AxisAlignedBoxf& bounds, float& extent)
{
    if (path.empty())
        path = GetProjectAssetDir() + "meshlet/xyzrgb_dragon.meshlet";

    if (!LoadMeshletFile(path, data))
    {
        std::fprintf(stderr, "Expected a complete MPG3 asset with a BVH (max %u vertices, %u triangles, %u clusters/group). "
                     "Re-export with meshlet_gen: %s\n", kMeshletMaxVertices, kMeshletMaxTriangles,
                     kMeshletMaxGroupSize, path.c_str());
        return false;
    }

    MeshletBounds box;
    for (const auto& group : data.groups)
        if (group.lodLevel == 0)
            box.Include(group.bounds);
    bounds = AxisAlignedBoxf({box.lower[0], box.lower[1], box.lower[2]},
                             {box.upper[0], box.upper[1], box.upper[2]});
    extent = std::max({bounds.Width(), bounds.Height(), bounds.Depth(), 1e-4f});
    return true;
}

std::vector<MeshletLOD::Instance> MeshletFrameWork::MakeInstances(float extent, bool validation, bool singleOnly)
{
    // Slot 0 is the single model at the origin. Slots 1..200 are the original grid.
    std::vector<MeshletLOD::Instance> instances;
    instances.reserve(singleOnly ? 1 : GridInstances + 1);
    Matrix4x4f identity;
    identity.MakeIdentity();
    instances.push_back(MeshletLOD::MakeInstance(identity));
    if (singleOnly)
        return instances;
    const float spacing = 1.6f * extent;
    for (uint32_t i = 0; i < GridInstances; ++i)
    {
        auto model = Matrix4x4f::CreateTranslate((i % 20 - 9.5f) * spacing, 0, (i / 20 - 4.5f) * spacing);
        if (validation && i % 3 == 0)
            model = model * Matrix4x4f::CreateRotationY(0.45f) * Matrix4x4f::CreateScale(0.6f, 1.3f, 0.85f);
        instances.push_back(MeshletLOD::MakeInstance(model));
    }
    return instances;
}

bool MeshletFrameWork::InitCullingData()
{
    auto upload = [&](const auto& values, const char* name)
    {
        const size_t bytes = values.size() * sizeof(values[0]);
        if (bytes == 0 || bytes > UINT32_MAX)
            return RCBufferPtr{};
        auto buffer = mRenderDevice->CreateBuffer(
            RCBufferDesc(uint32_t(bytes), RCBufferUsage::StorageBuffer, StorageModePrivate), values.data());
        if (!buffer || !buffer->IsValid())
            return RCBufferPtr{};
        buffer->SetName(name);
        return buffer;
    };

    std::vector<MeshletLOD::ClusterLinks> links(mData.GetMeshletCount());
    std::vector<MeshletLOD::Group> groups;
    groups.reserve(mData.groups.size());
    for (size_t i = 0; i < links.size(); ++i)
        links[i] = {mData.clusters[i].memberOfGroup, mData.clusters[i].generatedByGroup};
    for (const auto& g : mData.groups)
        groups.push_back({g.parentLodBounds, g.parentLodError});
    mLeavesSSBO = upload(mData.groupParts, "Meshlet_LODLeaves");

    mVertexPosSSBO = upload(mData.vertexPositions, "Meshlet_Vertices");
    mMeshletDescSSBO = upload(mData.meshlets, "Meshlet_Descs");
    mMeshletVertsSSBO = upload(mData.meshletVertices, "Meshlet_VertIndices");
    mMeshletTriSSBO = upload(mData.meshletTriangles, "Meshlet_TriIndices");
    mLinksSSBO = upload(links, "Meshlet_Links");
    mGroupsSSBO = upload(groups, "Meshlet_LODGroups");
    mInstanceSSBO = upload(mInstances, "Meshlet_Instances");

    auto maxParams = mParams;
    maxParams.instanceCount = mOptions.singleOnly ? 1 : GridInstances;
    const uint64_t capacity = uint64_t(maxParams.instanceCount) * mParams.taskCount;
    if (!capacity || capacity > UINT32_MAX)
        return false;
    // Separate uniform buffers keep each draw's base stable until its frame retires.
    mBatchParams.resize(mGrid.Batches(uint32_t(capacity)));
    for (auto& params : mBatchParams)
    {
        params = mRenderDevice->CreateUniformBufferWithSize(sizeof(mParams));
        if (!params)
            return false;
    }
    // Persistent zero source for blits. Only explicit validation transfers ID masks.
    const size_t words = maxParams.FeedbackWords(Capture::Selection);
    if (words > UINT32_MAX / sizeof(uint32_t))
        return false;
    const auto bytes = uint32_t(words * sizeof(uint32_t));
    mFeedback = mRenderDevice->CreateBuffer(RCBufferDesc(bytes, RCBufferUsage::StorageBuffer |
        RCBufferUsage::TransferSrc | RCBufferUsage::TransferDst, StorageModePrivate));
    mReadback = mRenderDevice->CreateBuffer(RCBufferDesc(bytes, RCBufferUsage::TransferDst, StorageModeShared));
    mClearBuffer = mRenderDevice->CreateBuffer(RCBufferDesc(bytes, RCBufferUsage::TransferSrc, StorageModeShared),
                                              std::vector<uint32_t>(words, 0).data());
    return mVertexPosSSBO && mMeshletDescSSBO && mMeshletVertsSSBO &&
        mMeshletTriSSBO && mLinksSSBO && mGroupsSSBO && mLeavesSSBO && mInstanceSSBO &&
        mFeedback && mFeedback->IsValid() && mReadback && mReadback->IsValid() &&
        mClearBuffer && mClearBuffer->IsValid();
}

bool MeshletFrameWork::CreatePipeline()
{
    auto info = CreateGraphicsShaderInfo("MeshShader/MeshletDemo");
    if (!info.graphicsShader)
        return false;
    auto& desc = info.graphicsPipelineDesc;
    desc.renderTargetCount = 1;
    desc.colorAttachmentDescriptors[0].blendingEnabled = false;
    desc.colorAttachmentDescriptors[0].writeMask = ColorWriteMaskAll;
    desc.depthStencilDescriptor.depthCompareFunction = CompareFunctionGreaterThanOrEqual;
    desc.depthStencilDescriptor.depthWriteEnabled = true;
    desc.cullMode = CullModeBack;
    mMeshPipeline = mRenderDevice->CreateGraphicsPipeline(desc);
    if (!mMeshPipeline)
        return false;
    mMeshPipeline->AttachGraphicsShader(info.graphicsShader);
    return true;
}

void MeshletFrameWork::Resize(uint32_t width, uint32_t height)
{
    // Keep the Metal drawable and ImGui scissors at the capture resolution on Retina.
    if ((mOptions.validate || mOptions.benchmark) && mRenderDevice && mRenderDevice->GetRenderDeviceType() == RenderDeviceType::METAL)
    {
        width = CaptureWidth;
        height = CaptureHeight;
    }
    AppFrameWork::Resize(width, height);
    mWidth = width;
    mHeight = height;
    if (!width || !height || !mMeshPipeline)
        return;
    auto scene = SceneManager::GetInstance();
    auto camera = scene->GetCamera("MainCamera");
    if (!camera)
    {
        camera = scene->CreateCamera("MainCamera");
        if (mOptions.validate || mOptions.benchmark)
            scene->DestroyCameraController();
        FrameModel();
    }
    camera->SetLens(45, width, height, std::min(0.1f, 0.05f * mExtent), std::max(1000.0f, mExtent * 100));
}

void MeshletFrameWork::FrameModel()
{
    auto scene = SceneManager::GetInstance();
    const auto offset = mSingle ? Vector3f(0, 0.08f, 1.65f) : Vector3f(0, 2.5f, 5.5f);
    scene->GetCamera("MainCamera")->LookAt(mBounds.center + offset * mExtent, mBounds.center, {0, 1, 0});
    if (auto controller = scene->GetCameraController())
        controller->SyncFromCamera();
}

void MeshletFrameWork::DrawPanel()
{
    const float em = ImGui::GetFontSize();
    ImGui::SetNextWindowPos({em, em}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize({em * 20, 0}, ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.94f);
    auto flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings;
    if (mOptions.validate)
        flags |= ImGuiWindowFlags_NoInputs;
    if (!ImGui::Begin("Meshlet  /  LOD", nullptr, flags))
    {
        ImGui::End();
        return;
    }
    const auto file = std::filesystem::path(mOptions.path).filename().string();
    ImGui::TextWrapped("%s", file.c_str());
    ImGui::TextDisabled("%u LOD    %u 簇    %zu 组", mData.lodCount, mData.GetMeshletCount(), mData.groups.size());
    ImGui::Separator();
    ImGui::TextUnformatted("屏幕误差阈值");
    ImGui::SetNextItemWidth(-em * 4.2f);
    if (ImGui::SliderFloat("##threshold", &mParams.threshold, 0.0f, 8.0f, "%.2f px", ImGuiSliderFlags_AlwaysClamp))
        mUntilSample = 0;
    ImGui::SameLine();
    if (ImGui::Button("1 px", {em * 3.5f, 0}))
    {
        mParams.threshold = 1;
        mUntilSample = 0;
    }

    const char* modes[] = {"LOD 层级", "三角形簇 ID", "三角形簇组 ID", "屏幕误差热力图", "BVH 层级"};
    int mode = int(mParams.mode);
    ImGui::SetNextItemWidth(-1);
    if (ImGui::Combo("##view", &mode, modes, IM_ARRAYSIZE(modes)))
        mParams.mode = ViewMode(mode);
    if (mParams.mode == ViewMode::Error)
    {
        ImGui::TextColored({0.25f, 0.54f, 1, 1}, "0 px");
        ImGui::SameLine();
        ImGui::TextColored({0.07f, 0.95f, 0.8f, 1}, "  %.2f px", mParams.threshold * 0.5f);
        ImGui::SameLine();
        ImGui::TextColored({1, 0.32f, 0.15f, 1}, "  %.2f px", mParams.threshold);
    }
    ImGui::BeginDisabled(mWireframe || mParams.mode == ViewMode::Error);
    bool shaded = mParams.shaded != 0;
    if (ImGui::Checkbox("明暗", &shaded))
        mParams.shaded = shaded;
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Checkbox("线框", &mWireframe);
    ImGui::SameLine();
    bool cull = mParams.frustumCull != 0;
    if (ImGui::Checkbox("视锥剔除", &cull))
    {
        mParams.frustumCull = cull;
        mUntilSample = 0;
    }
    bool grid = !mSingle;
    if (!mOptions.singleOnly && ImGui::Checkbox("200 实例", &grid))
    {
        mSingle = !grid;
        mUntilSample = 0;
        FrameModel();
    }
    if (!mOptions.singleOnly)
        ImGui::SameLine();
    if (ImGui::Button("重置视角"))
        FrameModel();

    ImGui::Separator();
    if (ImGui::Checkbox("GPU 绘制统计", &mShowStats))
        mUntilSample = 0;
    if (mShowStats)
    {
        ImGui::Text("%llu 簇    %llu 三角形", (unsigned long long)mTotals.clusters,
                    (unsigned long long)mTotals.triangles);
        if (mTotals.clusters)
        {
            // Use the exact palette from IdColor(level + 2) in the mesh shader.
            const auto origin = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x;
            ImGui::Dummy({width, em * 0.45f});
            float x = origin.x;
            unsigned shown = 0;
            for (uint32_t i = 0; i < mTotals.levels.size(); ++i)
            {
                const auto count = mTotals.levels[i];
                if (!count)
                    continue;
                ImVec4 color(0, 0, 0, 1);
                ImGui::ColorConvertHSVtoRGB(std::fmod((i + 2) * 0.61803399f, 1.0f), 0.78f / 0.9f, 0.9f,
                                            color.x, color.y, color.z);
                const float end = x + width * float(count) / float(mTotals.clusters);
                ImGui::GetWindowDrawList()->AddRectFilled({x, origin.y}, {end, origin.y + em * 0.45f},
                                                           ImGui::ColorConvertFloat4ToU32(color));
                x = end;
                if (shown++ % 2)
                    ImGui::SameLine(10 * em);
                ImGui::TextColored(color, "LOD%u", i);
                ImGui::SameLine();
                ImGui::Text("%u", count);
            }
        }
    }
    if (ImGui::Button("校验逐簇 / BVH / GPU 选择", {-1, 0}))
        mParams.capture = Capture::Selection;
    if (!mCheckMessage.empty())
        ImGui::TextColored(mLastMatch ? ImVec4(0.3f, 0.9f, 0.65f, 1) : ImVec4(1, 0.35f, 0.2f, 1),
                           "%s", mCheckMessage.c_str());
    ImGui::End();
}

void MeshletFrameWork::BindDrawResources(const RenderEncoderPtr& encoder)
{
    encoder->SetGraphicsPipeline(mMeshPipeline);
    encoder->SetFillMode(mWireframe ? FillModeWireframe : FillModeSolid);
    const auto camera = SceneManager::GetInstance()->GetRenderInfo().cameraUBO;
    encoder->SetTaskUniformBuffer("cbPerCamera", camera);
    encoder->SetMeshUniformBuffer("cbPerCamera", camera);
    encoder->SetMeshUniformBuffer("cbMeshletParams", mBatchParams.front());

    for (auto stage : {ShaderStage_Task, ShaderStage_Mesh})
    {
        encoder->SetStorageBuffer("Meshlets", mMeshletDescSSBO, stage);
        encoder->SetStorageBuffer("Instances", mInstanceSSBO, stage);
        encoder->SetStorageBuffer("ClusterLinks", mLinksSSBO, stage);
    }
    encoder->SetStorageBuffer("LodGroups", mGroupsSSBO, ShaderStage_Task);
    encoder->SetStorageBuffer("LodLeaves", mLeavesSSBO, ShaderStage_Task);
    encoder->SetStorageBuffer("Vertices", mVertexPosSSBO, ShaderStage_Mesh);
    encoder->SetStorageBuffer("VertexIndices", mMeshletVertsSSBO, ShaderStage_Mesh);
    encoder->SetStorageBuffer("TriangleIndices", mMeshletTriSSBO, ShaderStage_Mesh);
    encoder->SetStorageBuffer("SelectionFeedback", mFeedback, ShaderStage_Mesh);
    if (!mOptions.direct)
        mGpuCull.BindCandidates(encoder);
    else
    {
        // Keep the shared pipeline fully bound even when there are no BVH resources.
        encoder->SetStorageBuffer("CandidateParts", mLinksSSBO, ShaderStage_Task);
        encoder->SetStorageBuffer("QueueState", mMeshletDescSSBO, ShaderStage_Task);
    }
}

bool MeshletFrameWork::Draw(const CommandBufferPtr& command, RenderPass* offscreen)
{
    const uint32_t capacity = mParams.taskCount * mParams.instanceCount;
    const uint32_t batches = mGrid.Batches(capacity);
    const bool split = mGrid.guardEmpty && batches > 1;
    RenderEncoderPtr encoder;
    for (uint32_t i = 0; i < batches; ++i)
    {
        if (split)
        {
            // Intel Metal can alias mesh output across draws in the same submission.
            if (encoder)
                encoder->EndEncode();
            if (!command->BeginRenderBatch(i, batches))
                return false;
            if (offscreen)
            {
                offscreen->depthAttachment->storeOp = ATTACHMENT_STORE_OP_STORE;
                if (i)
                {
                    offscreen->colorAttachments[0]->loadOp = ATTACHMENT_LOAD_OP_LOAD;
                    offscreen->depthAttachment->loadOp = ATTACHMENT_LOAD_OP_LOAD;
                }
            }
        }
        if (!i || split)
        {
            encoder = offscreen ? command->CreateRenderEncoder(*offscreen) :
                command->CreateDefaultRenderEncoder(MakeClearColor(0.045f, 0.065f, 0.105f, 1.0f));
            if (!encoder)
                return false;
            BindDrawResources(encoder);
        }
        // On guarded grids the base is measured from the end. Empty commands
        // run first, and all real parts still reach the rasterizer in order.
        const uint32_t batch = mGrid.guardEmpty ? batches - 1 - i : i;
        encoder->SetTaskUniformBuffer("cbMeshletParams", mBatchParams[batch]);
        if (mOptions.direct)
        {
            const uint32_t tasks = mGrid.Tasks(capacity, batch);
            encoder->DrawMeshTasks(std::min(tasks, mGrid.width), mGrid.Rows(tasks), 1);
        }
        else
            mGpuCull.DrawIndirect(encoder, batch);
    }

    if (mShowPanel && IsImGuiEnabled())
    {
        encoder->SetFillMode(FillModeSolid);
        GetImGui()->Render(encoder);
    }
    encoder->EndEncode();
    return true;
}

bool MeshletFrameWork::ReadSelection()
{
    const auto* words = static_cast<const uint32_t*>(mReadback->Map());
    if (!words)
        return false;
    mTotals.clusters = mTotals.triangles = 0;
    const auto* levels = words + 2 * mParams.instanceCount;
    mTotals.levels.assign(levels, levels + mParams.levelCount);
    for (uint32_t i = 0; i < mParams.instanceCount; ++i)
    {
        mTotals.clusters += words[2 * i];
        mTotals.triangles += words[2 * i + 1];
    }
    if (mParams.capture == Capture::Selection)
    {
        mLastMatch = CompareSelection({words, mParams.FeedbackWords(Capture::Selection)});
        mCheckMessage = mLastMatch ? "上次校验通过，逐簇 / BVH / GPU 一致" : "上次校验失败，详情见控制台";
    }
    mReadback->Unmap();
    return true;
}

bool MeshletFrameWork::RenderScene()
{
    auto queue = mRenderDevice->GetCommandQueue(QueueType::Graphics, 0);
    auto command = queue->CreateCommandBuffer();
    if (!command)
        return false;

    const bool capture = mParams.capture != Capture::Off;
    const bool checkUpload = mOptions.validate && mValidationFrame == 0;
    if (checkUpload && !mGpuCull.RecordUploadReadback(mRenderDevice, command))
        return false;
    const auto bytes = mParams.FeedbackWords(mParams.capture) * sizeof(uint32_t);
    if (capture)
    {
        command->ResourceBarrier(mFeedback, ResourceAccessType::TransferDst);
        auto clear = command->CreateBlitEncoder();
        clear->CopyBuffer(mClearBuffer, 0, mFeedback, 0, bytes);
        clear->EndEncode();
    }
    command->ResourceBarrier(mFeedback, ResourceAccessType::GraphicsShaderWrite);
    auto gpuParams = mParams;
    if (mWireframe)
        gpuParams.shaded = 0; // Pixel derivatives are undefined for hardware lines.
    gpuParams.taskFlags = (mOptions.direct ? 0u : MeshletLOD::UseBVH) |
                          (mGrid.guardEmpty ? MeshletLOD::GuardEmpty : 0u);
    const uint32_t batches = mGrid.Batches(gpuParams.taskCount * gpuParams.instanceCount);
    for (uint32_t i = 0; i < batches; ++i)
    {
        gpuParams.batchBase = i * mGrid.batchSize;
        mBatchParams[i]->SetData(&gpuParams, 0, sizeof(gpuParams));
    }

    // The asset and instance transforms are immutable. Reuse only GPU buffers for
    // an identical view. Validation rebuilds and verifies even repeated frames.
    const MeshletLOD::CullView view{CurrentCamera(), gpuParams};
    if (mOptions.validate || (!mOptions.direct && (mOptions.rebuildBVH || view != mCullView)))
    {
        const auto& params = mBatchParams.front();
        if (!mGpuCull.InitQueues(command, params, gpuParams.instanceCount))
            return false;
        if (mOptions.validate && !mGpuCull.RecordQueueReadback(command, gpuParams.instanceCount))
            return false;
        const auto camera = SceneManager::GetInstance()->GetRenderInfo().cameraUBO;
        if (!mGpuCull.Traverse(command, params, camera, mInstanceSSBO, gpuParams.instanceCount))
            return false;
        mCullView = view;
    }

    if ((mImageName || mOptions.benchmark) && !RenderOffscreen(command))
        return false;
    if (mOptions.benchmark)
    {
        // Time a complete frame without swapchain pacing, overlays or a readback.
        command->Submit();
        return MeasureFrame(command);
    }
    if (mImageName)
    {
        auto encoder = command->CreateDefaultRenderEncoder(MakeClearColor(0.045f, 0.065f, 0.105f, 1.0f));
        if (!encoder)
            return false;
        encoder->EndEncode();
    }
    else if (!Draw(command))
        return false;

    if (capture)
    {
        command->ResourceBarrier(mFeedback, ResourceAccessType::TransferSrc);
        auto copy = command->CreateBlitEncoder();
        copy->CopyBuffer(mFeedback, 0, mReadback, 0, bytes);
        copy->EndEncode();
    }
    if (mOptions.validate && !mGpuCull.RecordResultReadback(command, gpuParams.instanceCount))
        return false;
    command->PresentFrameBuffer();

    if (mParams.capture == Capture::Counts)
        mPendingStats = command;
    else if (mParams.capture == Capture::Selection)
    {
        command->WaitUntilCompleted();
        if (checkUpload && !mGpuCull.ValidateUpload(mData, GetBVHLayout()))
            return false;
        if (mOptions.validate && !mGpuCull.ValidateQueues(gpuParams.instanceCount))
            return false;
        if (!ReadSelection() || (mImageName && !CheckImage()))
            return false;
    }
    return true;
}

void MeshletFrameWork::RenderFrame()
{
    if (!mMeshPipeline || !mWidth || !mHeight)
    {
        if (ImGui::GetCurrentContext())
            ImGui::EndFrame();
        return;
    }

    // Only sampled frames request a copy. Consume the previous counters before
    // changing the instance layout or acquiring another frame slot.
    if (mPendingStats)
    {
        mPendingStats->WaitUntilCompleted();
        mPendingStats.reset();
        if (!ReadSelection())
            return Fail("Could not read GPU statistics");
    }

    mParams.capture = Capture::Off;
    if (mOptions.validate)
        ConfigureValidationFrame();
    if (IsImGuiEnabled())
    {
        // Keep the auto-sized panel measured even for model-only screenshots.
        if (mShowPanel || mImageName)
            DrawPanel();
    }
    if (mShowStats && mParams.capture == Capture::Off)
    {
        mUntilSample -= GetDeltaTime();
        if (mUntilSample <= 0)
        {
            mParams.capture = Capture::Counts;
            mUntilSample = 0.25f;
        }
    }

    mParams.instanceCount = mSingle ? 1 : GridInstances;
    mParams.firstInstance = mSingle ? 0 : 1;
    SceneManager::GetInstance()->Update(GetDeltaTime());
    // Project boxes after the controller update, with the camera used by this draw.
    if (IsImGuiEnabled())
    {
        if (mParams.mode == ViewMode::BVH)
            DrawBVHView();
        ImGui::Render();
    }
    if (!RenderScene())
        return Fail("Render or GPU readback failed");
    if (mOptions.validate)
        FinishValidationFrame(mLastMatch);
}
