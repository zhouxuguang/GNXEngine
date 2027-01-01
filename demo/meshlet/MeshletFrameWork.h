#pragma once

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
};

class MeshletFrameWork : public GNXEngine::AppFrameWork
{
public:
    MeshletFrameWork(const GNXEngine::WindowProps& props, MeshletOptions options);
    void Initlize() override;
    void Resize(uint32_t width, uint32_t height) override;
    void RenderFrame() override;
    int ExitCode() const { return mExitCode; }

private:
    void Fail(const char* reason);
    bool LoadMeshletData();
    bool InitCullingData();
    bool CreatePipeline();
    void FrameModel();
    void DrawPanel();
    void Draw(const RenderCore::RenderEncoderPtr& encoder);
    bool RenderScene();
    bool ReadSelection();
    bool CompareSelection(std::span<const uint32_t> actual);

    // Scripted views exercise the same camera, task shader and mesh pipeline as the demo.
    void ConfigureValidationFrame();
    bool RenderValidationImage(const RenderCore::CommandBufferPtr& command);
    bool CheckImage();
    void FinishValidationFrame(bool success);

    MeshletOptions mOptions;
    int mExitCode = 1;
    RenderCore::RenderDevicePtr mRenderDevice;
    RenderCore::GraphicsPipelinePtr mMeshPipeline;
    RenderCore::RCBufferPtr mMeshletDescSSBO, mMeshletVertsSSBO, mMeshletTriSSBO, mVertexPosSSBO;
    RenderCore::RCBufferPtr mLinksSSBO, mGroupsSSBO, mLeavesSSBO, mInstanceSSBO;
    RenderCore::UniformBufferPtr mParamsUBO;
    RenderCore::RCBufferPtr mFeedback, mReadback, mClearBuffer;
    RenderCore::CommandBufferPtr mPendingStats;
    RenderSystem::MeshletFileData mData;
    mathutil::AxisAlignedBoxf mBounds;
    float mExtent = 1;
    std::vector<MeshletLOD::Instance> mInstances;
    MeshletLOD::Params mParams;
    MeshletLOD::Totals mTotals;
    uint32_t mWidth, mHeight;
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
