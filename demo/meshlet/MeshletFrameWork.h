#pragma once

#include "MeshletGpuCull.h"
#include "MeshletLOD.h"
#include "Runtime/GNXEngine/include/AppFrameWork.h"
#include "Runtime/RenderCore/include/CommandBuffer.h"
#include "Runtime/RenderCore/include/GraphicsPipeline.h"
#include "Runtime/RenderCore/include/RCBuffer.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include "Runtime/RenderCore/include/UniformBuffer.h"
#include "Runtime/MathUtil/include/AABB.h"

struct MeshletOptions
{
    std::string path;
    std::string captureDirectory;
    bool validate = false;
    bool sweep = false;
    bool bvh = false;
    bool singleOnly = false;
    bool direct = false;
    bool benchmark = false;
    bool rebuildBVH = false;
};

class MeshletFrameWork : public GNXEngine::AppFrameWork
{
public:
    MeshletFrameWork(const GNXEngine::WindowProps& props, MeshletOptions options);
    void Initlize() override;
    void Resize(uint32_t width, uint32_t height) override;
    void RenderFrame() override;
    int ExitCode() const { return mExitCode; }
    static bool ValidateBVH(std::string path, bool sweep, bool singleOnly);

private:
    void Fail(const char* reason);
    static bool LoadMeshletData(std::string& path, RenderSystem::MeshletFileData& data,
                                mathutil::AxisAlignedBoxf& bounds, float& extent);
    static std::vector<MeshletLOD::Instance> MakeInstances(float extent, bool validation, bool singleOnly);
    bool InitCullingData();
    bool CreatePipeline();
    void FrameModel();
    void DrawPanel();
    MeshletLOD::Camera CurrentCamera() const;
    const MeshletLOD::BVHLayout& GetBVHLayout();
    void DrawBVHBoxes(std::span<const uint32_t> indices, const mathutil::Matrix4x4f& viewProjection,
                      const MeshletLOD::Instance& instance);
    void DrawBVHView();
    void BindDrawResources(const RenderCore::RenderEncoderPtr& encoder);
    bool Draw(const RenderCore::CommandBufferPtr& command, RenderCore::RenderPass* offscreen = nullptr);
    bool RenderScene();
    bool ReadSelection();
    bool CompareSelection(std::span<const uint32_t> actual);

    // Scripted views exercise the same camera, task shader and mesh pipeline as the demo.
    void ConfigureValidationFrame();
    bool RenderOffscreen(const RenderCore::CommandBufferPtr& command);
    bool CheckImage();
    void FinishValidationFrame(bool success);
    bool MeasureFrame(const RenderCore::CommandBufferPtr& command);

    MeshletOptions mOptions;
    int mExitCode = 1;
    RenderCore::RenderDevicePtr mRenderDevice;
    MeshletGpuCull mGpuCull;
    RenderCore::GraphicsPipelinePtr mMeshPipeline;
    RenderCore::RCBufferPtr mMeshletDescSSBO, mMeshletVertsSSBO, mMeshletTriSSBO, mVertexPosSSBO;
    RenderCore::RCBufferPtr mLinksSSBO, mGroupsSSBO, mLeavesSSBO, mInstanceSSBO;
    MeshletLOD::TaskGrid mGrid{};
    std::vector<RenderCore::UniformBufferPtr> mBatchParams;
    std::vector<double> mGpuTimes;
    RenderCore::RCBufferPtr mFeedback, mReadback, mClearBuffer;
    RenderCore::CommandBufferPtr mPendingStats;
    RenderSystem::MeshletFileData mData;
    mathutil::AxisAlignedBoxf mBounds;
    float mExtent = 1;
    std::vector<MeshletLOD::Instance> mInstances;
    MeshletLOD::Params mParams;
    MeshletLOD::CullView mCullView{};
    MeshletLOD::Totals mTotals;
    struct BVHView
    {
        MeshletLOD::BVHLayout layout;
        std::vector<MeshletLOD::Visit> trace;
        std::vector<uint32_t> filtered;
        uint32_t selected = RenderSystem::MeshletHierarchyNode::kInvalidIndex;
        int depth = 2;
        int instance = 90; // Near the centre of the grid.
        int page = 0;
        enum Filter { Depth, Frontier, Hits } filter = Depth;
        bool onlySelected = false;
        bool showSphere = false;
        bool selectVisibleLeaf = false;
        uint32_t drawnBoxes = 0;
    } mBVH;
    uint32_t mWidth, mHeight;
    static constexpr uint32_t CaptureWidth = 1280, CaptureHeight = 720;
    static constexpr uint32_t GridInstances = 20 * 10;
    bool mSingle = true;
    bool mWireframe = false;
    bool mShowStats = true;
    float mUntilSample = 0;
    std::string mCheckMessage;
    bool mLastMatch = false;
    uint32_t mValidationFrame = 0;
    uint32_t mCheckedFrames = 0;
    uint32_t mCoverageFrames = 0;
    uint32_t mMixedFrames = 0;
    uint64_t mCheckedPairs = 0;
    const char* mImageName = nullptr;
    bool mShowPanel = true;
    RenderCore::RCBufferPtr mImageReadback;
    RenderCore::RCTexture2DPtr mImage, mDepth;
    std::vector<uint8_t> mReferenceCoverage;
};
