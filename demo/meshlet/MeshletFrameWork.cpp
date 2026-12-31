//
//  MeshletFrameWork.cpp
//  meshlet
//
//  Demonstrates loading a pre-built .meshlet file and rendering via mesh shaders.
//
//  Pipeline:
//    MS: reads Meshlet descriptor + vertex positions + packed triangle indices
//        outputs triangles with cluster group colors
//    FS: simple color output
//

#include "MeshletFrameWork.h"
#include "Runtime/RenderCore/include/RenderEncoder.h"
#include "Runtime/RenderCore/include/CommandBuffer.h"
#include "Runtime/RenderCore/include/CommandQueue.h"
#include "Runtime/RenderCore/include/ShaderFunction.h"
#include "Runtime/RenderCore/include/RenderDefine.h"
#include "Runtime/RenderCore/include/RenderPass.h"
#include "Runtime/RenderSystem/include/RenderEngine.h"
#include "Runtime/RenderSystem/include/ShaderAssetLoader.h"
#include "Runtime/BaseLib/include/LogService.h"
#include "Runtime/BaseLib/include/FileUtil.h"
#include "Runtime/RenderSystem/include/SceneManager.h"

using namespace RenderCore;
using namespace RenderSystem;
using namespace mathutil;

// cbMeshletParams: 匹配 shader 中 cbuffer cbMeshletParams 布局
// 注：数组在 cbuffer 中被对齐到 float4 (16字节) — 这里用 uint4 匹配，末尾 padding 保证对齐
struct cbMeshletParams
{
    uint32_t LODMeshletOffsets[5][4]; // 5 × uint4 = 5 × 16 bytes = 80 bytes
    uint32_t LODMeshletCounts[5][4];  // 同上
    uint32_t instanceCount;
    uint32_t meshletCount;
    uint32_t numPartitions;
    uint32_t pad[1];  // 对齐到 16 字节边界
};

MeshletFrameWork::MeshletFrameWork(const GNXEngine::WindowProps& props, const std::string& meshletPath)
    : GNXEngine::AppFrameWork(props)
    , mMeshletPath(meshletPath)
{
    mWidth  = props.width;
    mHeight = props.height;
}

void MeshletFrameWork::Initlize()
{
    GNXEngine::AppFrameWork::Initlize();
    mRenderDevice = GetRenderDevice();

    LoadMeshletData();
    if (mMeshletData.GetLODCount() == 0)
        return;

    InitCullingData();
    CreatePipeline();

    constexpr uint32_t cols = 20;
    constexpr uint32_t rows = 10;
    mInstancesCount = cols * rows;
    std::vector<Matrix4x4f> instances(mInstancesCount);
    const float spacing = 1.6f * std::max(mMeshAABB.Width(), mMeshAABB.Depth());
    for (uint32_t row = 0; row < rows; ++row)
    {
        for (uint32_t col = 0; col < cols; ++col)
        {
            const float x = (col - (cols - 1) * 0.5f) * spacing;
            const float z = (row - (rows - 1) * 0.5f) * spacing;
            instances[row * cols + col] = Matrix4x4f::CreateTranslate(Vector3f(x, 0, z));
        }
    }

    // ---- cbMeshletParams UBO (传递给 Task Shader) ----
    {
        cbMeshletParams params{};
        params.instanceCount = mInstancesCount;
        params.numPartitions = mMeshletData.numPartitions;
        
        // Task Shader 交替访问槽位 0 和 1，单层资产两个槽位都用 LOD0。
        for (uint32_t slot = 0; slot < 2; ++slot)
        {
            const uint32_t lod = slot < mMeshletData.GetLODCount() ? slot : 0;
            params.LODMeshletOffsets[slot][0] = mMeshletData.lodMeshletOffsets[lod];
            params.LODMeshletCounts[slot][0] = mMeshletData.lodMeshletCounts[lod];
            params.meshletCount = std::max(params.meshletCount, mMeshletData.lodMeshletCounts[lod]);
        }
        mTaskGroupCountX = (params.meshletCount + 31) / 32;
        
        mMeshletParamsUBO = mRenderDevice->CreateUniformBufferWithSize(sizeof(cbMeshletParams));
        mMeshletParamsUBO->SetData(&params, 0, sizeof(cbMeshletParams));
    }

    mPerObjectUBO = mRenderDevice->CreateUniformBufferWithSize(sizeof(RenderSystem::cbPerObject));
    
    RCBufferDesc desc((uint32_t)sizeof(mathutil::Matrix4x4f) * instances.size(), RCBufferUsage::StorageBuffer, StorageModePrivate);
    mInstanceSSBO = mRenderDevice->CreateBuffer(desc, instances.data());
    mInstanceSSBO->SetName("Instances");
}

void MeshletFrameWork::LoadMeshletData()
{
    // 可直接预览 meshlet_gen 输出，不覆盖原有示例资产。
    if (mMeshletPath.empty())
        mMeshletPath = GetProjectAssetDir() + "meshlet/horse_statue_01_1k.meshlet";

    if (!LoadMeshletFile(mMeshletPath, mMeshletData))
    {
        LOG_ERROR("Failed to load .meshlet file: %s. Use meshlet_gen tool first.", mMeshletPath.c_str());
        GNXEngine::GetRenderWindow()->RequestClose();
        return;
    }

    mMeshletCount = mMeshletData.GetMeshletCount();
    mVertexCount  = mMeshletData.GetVertexCount();

    // LOD0 组覆盖全部原始几何。旧资产没有组包围盒，保留顶点扫描路径。
    if (!mMeshletData.groups.empty())
    {
        MeshletBounds bounds;
        for (const auto& group : mMeshletData.groups)
            if (group.lodLevel == 0)
                bounds.Include(group.bounds);
        mMeshAABB = AxisAlignedBoxf({bounds.lower[0], bounds.lower[1], bounds.lower[2]},
                                    {bounds.upper[0], bounds.upper[1], bounds.upper[2]});
        LOG_INFO("Cluster hierarchy: %u LODs, %zu groups, %u attributes per vertex",
                 mMeshletData.lodCount, mMeshletData.groups.size(), mMeshletData.vertexAttributeCount);
    }
    else
    {
        std::vector<mathutil::Vector3f> positions;
        positions.reserve(mVertexCount);
        const float* pData = mMeshletData.vertexPositions.data();
        for (uint32_t i = 0; i < mVertexCount; ++i)
        {
            positions.push_back(mathutil::Vector3f(pData[i * 3], pData[i * 3 + 1], pData[i * 3 + 2]));
        }
        mMeshAABB = mathutil::AxisAlignedBoxf::FromPositions(positions);
    }

    LOG_INFO("Loaded meshlet: %u vertices, %u meshlets",
             mVertexCount, mMeshletCount);
    if (!mMeshletData.pages.empty())
    {
        LOG_INFO("Meshlet page layout: %u root, %zu streaming, %zu group parts",
                 mMeshletData.GetRootPageCount(),
                 mMeshletData.pages.size() - mMeshletData.GetRootPageCount(),
                 mMeshletData.groupParts.size());
    }
}

void MeshletFrameWork::InitCullingData()
{
    if (mVertexCount == 0) return;

    // ---- 1. Vertex positions SSBO ----
    {
        size_t posBytes = mMeshletData.vertexPositions.size() * sizeof(float);
        RCBufferDesc desc((uint32_t)posBytes, RCBufferUsage::StorageBuffer, StorageModeShared);
        mVertexPosSSBO = mRenderDevice->CreateBuffer(desc);
        mVertexPosSSBO->SetName("Meshlet_Vertices");
        void* dst = mVertexPosSSBO->Map();
        if (dst)
        {
            memcpy(dst, mMeshletData.vertexPositions.data(), posBytes);
            mVertexPosSSBO->Unmap();
        }
    }

    // ---- 2. Meshlet descriptor SSBO ----
    {
        size_t descBytes = mMeshletCount * sizeof(Meshlet);
        RCBufferDesc desc((uint32_t)descBytes, RCBufferUsage::StorageBuffer, StorageModeShared);
        mMeshletDescSSBO = mRenderDevice->CreateBuffer(desc);
        mMeshletDescSSBO->SetName("Meshlet_Descs");
        void* dst = mMeshletDescSSBO->Map();
        if (dst)
        {
            memcpy(dst, mMeshletData.meshlets.data(), descBytes);
            mMeshletDescSSBO->Unmap();
        }
    }

    // ---- 3. Meshlet vertex indices SSBO (uint32_t[]) ----
    {
        size_t vertIdxBytes = mMeshletData.meshletVertices.size() * sizeof(uint32_t);
        RCBufferDesc desc((uint32_t)vertIdxBytes, RCBufferUsage::StorageBuffer, StorageModeShared);
        mMeshletVertsSSBO = mRenderDevice->CreateBuffer(desc);
        mMeshletVertsSSBO->SetName("Meshlet_VertIndices");
        void* dst = mMeshletVertsSSBO->Map();
        if (dst)
        {
            memcpy(dst, mMeshletData.meshletVertices.data(), vertIdxBytes);
            mMeshletVertsSSBO->Unmap();
        }
    }

    // ---- 4. Meshlet triangle indices SSBO (uint32_t[], packed - 3 uint8 indices per uint32) ----
    {
        size_t triBytes = mMeshletData.meshletTriangles.size() * sizeof(uint32_t);
        RCBufferDesc desc((uint32_t)triBytes, RCBufferUsage::StorageBuffer, StorageModeShared);
        mMeshletTriSSBO = mRenderDevice->CreateBuffer(desc);
        mMeshletTriSSBO->SetName("Meshlet_TriIndices");
        void* dst = mMeshletTriSSBO->Map();
        if (dst)
        {
            memcpy(dst, mMeshletData.meshletTriangles.data(), triBytes);
            mMeshletTriSSBO->Unmap();
        }
    }

    // ---- 5. Meshlet partition SSBO (uint32_t[]) ----
    // 单簇资产省略分区表，也需要为着色器绑定一个有效的描述符。
    {
        const uint32_t implicitGroup = 0;
        const auto& ids = mMeshletData.meshletPartitions;
        const size_t partBytes = ids.empty() ? sizeof(implicitGroup) : ids.size() * sizeof(uint32_t);
        RCBufferDesc desc((uint32_t)partBytes, RCBufferUsage::StorageBuffer, StorageModeShared);
        mMeshletPartitionSSBO = mRenderDevice->CreateBuffer(desc);
        mMeshletPartitionSSBO->SetName("Meshlet_Partitions");
        void* dst = mMeshletPartitionSSBO->Map();
        if (dst)
        {
            memcpy(dst, ids.empty() ? &implicitGroup : ids.data(), partBytes);
            mMeshletPartitionSSBO->Unmap();
        }
        LOG_INFO("Uploaded %u meshlet partitions (%u groups)",
                 (uint32_t)mMeshletData.meshletPartitions.size(), mMeshletData.numPartitions);
    }

    LOG_INFO("Uploaded %u meshlet descriptors, %zu vertex indices, %zu packed triangles",
             mMeshletCount,
             mMeshletData.meshletVertices.size(),
             mMeshletData.meshletTriangles.size());
}

void MeshletFrameWork::CreatePipeline()
{
    if (!mRenderDevice || mVertexCount == 0) return;

    RenderSystem::GraphicsShaderInfo shaderInfo =
        RenderSystem::CreateGraphicsShaderInfo("MeshShader/MeshletDemo");

    if (!shaderInfo.graphicsShader)
    {
        LOG_ERROR("Failed to create meshlet graphics shader");
        return;
    }

    // color attachment
    shaderInfo.graphicsPipelineDesc.renderTargetCount = 1;
    shaderInfo.graphicsPipelineDesc.colorAttachmentDescriptors[0].blendingEnabled = false;
    shaderInfo.graphicsPipelineDesc.colorAttachmentDescriptors[0].writeMask = ColorWriteMaskAll;

    // depth
    shaderInfo.graphicsPipelineDesc.depthStencilDescriptor.depthCompareFunction = CompareFunctionGreaterThanOrEqual;
    shaderInfo.graphicsPipelineDesc.depthStencilDescriptor.depthWriteEnabled = true;
    // enable back-face culling for correct rendering
    shaderInfo.graphicsPipelineDesc.cullMode = CullModeBack;
    mMeshPipeline = mRenderDevice->CreateGraphicsPipeline(shaderInfo.graphicsPipelineDesc);
    if (!mMeshPipeline)
    {
        LOG_ERROR("Failed to create meshlet pipeline");
        return;
    }
    mMeshPipeline->AttachGraphicsShader(shaderInfo.graphicsShader);

    LOG_INFO("Meshlet mesh shader pipeline created successfully");
}

void MeshletFrameWork::Resize(uint32_t width, uint32_t height)
{
    AppFrameWork::Resize(width, height);
    mWidth  = width;
    mHeight = height;
    
    RenderSystem::SceneManager *sceneManager = RenderSystem::SceneManager::GetInstance();

    // ---- Camera：相机由 demo 自己创建并摆位（引擎窗口/AppFrameWork 不再创建相机）----
    // 只在首次创建时摆位，避免窗口 Resize 把用户的视角重置回初始值。
    RenderSystem::CameraPtr cameraPtr = sceneManager->GetCamera("MainCamera");
    if (!cameraPtr)
    {
        cameraPtr = sceneManager->CreateCamera("MainCamera");
        cameraPtr->LookAt(mathutil::Vector3f(0.8f, 2.9f, 3.8f), mathutil::Vector3f(0, 0.1f, 0), mathutil::Vector3f(0, 1, 0));
    }

    cameraPtr->SetLens(45, width, height, 0.1f, 1000.f);
}

void MeshletFrameWork::RenderFrame()
{
    if (!mRenderDevice || !mMeshPipeline || mMeshletCount == 0)
    {
        return;
    }

    static uint64_t lastTime = 0;
    uint64_t thisTime = baselib::GetTickNanoSeconds();
    float deltaTime = float(thisTime - lastTime) * 0.000000001f;
    lastTime = thisTime;
    LOG_INFO("deltaTime = %f\n", deltaTime);

    RenderSystem::SceneManager *sceneManager = RenderSystem::SceneManager::GetInstance();
    sceneManager->Update(deltaTime);

    // ---- Render ----
    CommandQueuePtr graphicsQueue = mRenderDevice->GetCommandQueue(QueueType::Graphics, 0);
    CommandBufferPtr commandBuffer = graphicsQueue->CreateCommandBuffer();

    {
        RenderEncoderPtr renderEncoder = commandBuffer->CreateDefaultRenderEncoder(
            MakeClearColor(0.1f, 0.15f, 0.25f, 1.0f));
        if (!renderEncoder) return;

        renderEncoder->SetGraphicsPipeline(mMeshPipeline);
        
        // Bind camera UBO from SceneManager (cbPerCamera)
        // 需要同时绑定到 Task 和 Mesh 阶段：
        //   - Task Shader 使用 frustumPlanes 做视锥剔除
        //   - Mesh Shader 使用 MATRIX_V/MATRIX_P 做顶点变换
        RenderSystem::RenderInfo renderInfo = sceneManager->GetRenderInfo();
        renderEncoder->SetTaskUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
        renderEncoder->SetMeshUniformBuffer("cbPerCamera", renderInfo.cameraUBO);

        // Bind cbMeshletParams UBO (instanceCount, meshletCount → Task Shader)
        // 同时绑定到 Mesh Shader，因为 MS 需要读取 gNumPartitions 来做分区着色
        renderEncoder->SetTaskUniformBuffer("cbMeshletParams", mMeshletParamsUBO);
        renderEncoder->SetMeshUniformBuffer("cbMeshletParams", mMeshletParamsUBO);

        // Fill and bind per-object UBO (cbPerObject: model matrix)
        {
            RenderSystem::cbPerObject objData;
            objData.MATRIX_M.MakeIdentity();
            objData.MATRIX_M_INV.MakeIdentity();
            objData.MATRIX_Normal.MakeIdentity();
            mPerObjectUBO->SetData(&objData, 0, sizeof(RenderSystem::cbPerObject));
        }
        renderEncoder->SetMeshUniformBuffer("cbPerObject", mPerObjectUBO);

        // bind SSBOs
        // 注意：Meshlets 和 Instances 在 Task Shader 和 Mesh Shader 中都会用到，
        // Metal mesh pipeline 中两个阶段使用独立的 buffer 表，必须分别绑定。
        if (mVertexPosSSBO)
        {
            // Vertices 仅在 Mesh Shader 中用于顶点变换
            renderEncoder->SetStorageBuffer("Vertices", mVertexPosSSBO, ShaderStage_Mesh);
        }
        if (mMeshletDescSSBO)
        {
            // Meshlets 在 Task Shader 中用于包围球剔除，在 Mesh Shader 中用于读取顶点/三角形数据
            renderEncoder->SetStorageBuffer("Meshlets", mMeshletDescSSBO, ShaderStage_Task);
            renderEncoder->SetStorageBuffer("Meshlets", mMeshletDescSSBO, ShaderStage_Mesh);
        }
        if (mMeshletVertsSSBO)
        {
            // VertexIndices 仅在 Mesh Shader 中用于索引解引用
            renderEncoder->SetStorageBuffer("VertexIndices", mMeshletVertsSSBO, ShaderStage_Mesh);
        }
        if (mMeshletTriSSBO)
        {
            // TriangleIndices 仅在 Mesh Shader 中用于输出三角形
            renderEncoder->SetStorageBuffer("TriangleIndices", mMeshletTriSSBO, ShaderStage_Mesh);
        }
        if (mInstanceSSBO)
        {
            // Instances 在 Task Shader 中用于变换包围球，在 Mesh Shader 中用于变换顶点
            renderEncoder->SetStorageBuffer("Instances", mInstanceSSBO, ShaderStage_Task);
            renderEncoder->SetStorageBuffer("Instances", mInstanceSSBO, ShaderStage_Mesh);
        }
        if (mMeshletPartitionSSBO)
        {
            // MeshletPartitions 仅在 Mesh Shader 中用于着色
            renderEncoder->SetStorageBuffer("MeshletPartitions", mMeshletPartitionSSBO, ShaderStage_Mesh);
        }

        // X 仅覆盖当前展示层的簇，Y 对应实例，避免将多层总簇数乘实例数塞入 X。
        renderEncoder->DrawMeshTasks(mTaskGroupCountX, mInstancesCount, 1);

        renderEncoder->EndEncode();
    }

    commandBuffer->PresentFrameBuffer();
}

void MeshletFrameWork::OnEvent(GNXEngine::Event& e)
{
    GNXEngine::AppFrameWork::OnEvent(e);
}
