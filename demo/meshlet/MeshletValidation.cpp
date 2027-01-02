#include "MeshletFrameWork.h"
#include "Runtime/ImageCodec/include/ImageEncoder.h"
#include "Runtime/RenderSystem/include/SceneManager.h"
#include <imgui.h>
#include <algorithm>
#include <cstdio>
#include <filesystem>

using MeshletLOD::ViewMode;
using namespace mathutil;

namespace
{
constexpr uint32_t GridFrame = 9;
constexpr uint32_t FirstImage = GridFrame + 2;
constexpr uint32_t FirstBVH = FirstImage + 6;
constexpr uint32_t HiddenFrame = FirstBVH + 4 * 2;
constexpr uint32_t BasicFrames = HiddenFrame + 1;
constexpr float Distances[] = {1, 2, 3, 4, 8, 12};
constexpr float Thresholds[] = {0.25f, 0.5f, 1, 2, 4};
constexpr uint32_t SweepFrames = 191 * std::size(Thresholds);

// One set of camera and threshold inputs for the headless and rendered checks.
struct Sample
{
    Vector3f offset{0, 0, 1};
    float fov = 45;
    float nearZ = 0.1f;
    float threshold = 1;
    bool grid = false;
};

Sample ValidationSample(uint32_t frame, float extent)
{
    Sample s;
    // Express the test poses in model extents, including the near-plane stress case.
    s.nearZ *= extent;
    if (frame < std::size(Distances))
        s.offset.z = Distances[frame];
    else if (frame == 6)
        s.threshold = 0; // equality with the leaf error
    else if (frame == 7)
        s.offset.z = 0.05f; // eye inside the near-plane region
    else if (frame == 8)
    {
        s.offset = Vector3f(-0.7f, 0.35f, 1.25f);
        s.threshold = 2.5f;
        s.fov = 68;
    }
    else if (frame < FirstImage)
    {
        s.grid = true;
        s.offset = Vector3f(0, 2.5f, 5.5f);
    }
    else if (frame >= BasicFrames)
    {
        const uint32_t index = frame - BasicFrames;
        s.offset.z = float(10 + index / std::size(Thresholds)) / 10.0f;
        s.threshold = Thresholds[index % std::size(Thresholds)];
    }
    s.offset = s.offset * extent;
    return s;
}

// A valid selection always has at least one instance's counters. An empty
// vector denotes failure, distinct from a valid all-zero (off-screen) cut.
std::vector<uint32_t> CheckedSelection(const MeshletLOD::MeshletFileData& data, const MeshletLOD::BVHLayout& layout,
                                      const MeshletLOD::Params& p, std::span<const MeshletLOD::Instance> instances,
                                      const MeshletLOD::Camera& view, uint32_t frame,
                                      MeshletLOD::TraversalStats* stats = nullptr,
                                      std::vector<MeshletLOD::CandidatePart>* candidates = nullptr)
{
    const auto reference = MeshletLOD::Reference(data, p, instances, view);
    auto bvh = MeshletLOD::TraverseBVH(data, layout, p, instances, view, nullptr, stats, candidates);
    const auto diff = MeshletLOD::SelectionDifference(p, reference, bvh);
    if (!diff.empty())
    {
        std::fprintf(stderr, "BVH / full scan mismatch: frame=%u cull=%u threshold=%.8g %s\n",
                     frame, p.frustumCull, p.threshold, diff.c_str());
        return {};
    }
    if (!p.frustumCull)
    {
        const size_t masks = p.FeedbackWords(MeshletLOD::Capture::Counts);
        for (uint32_t i = 0; i < p.instanceCount; ++i)
        {
            const auto mask = std::span(bvh).subspan(masks + size_t(i) * p.maskWords, p.maskWords);
            if (!MeshletLOD::HasExactCoverage(data, mask))
            {
                std::fprintf(stderr, "A path has zero or multiple hits: frame=%u instance=%u threshold=%.8g\n",
                             frame, i, p.threshold);
                return {};
            }
        }
    }
    return bvh;
}
}

bool MeshletFrameWork::ValidateBVH(std::string path, bool sweep, bool singleOnly)
{
    RenderSystem::MeshletFileData data;
    AxisAlignedBoxf bounds;
    float extent;
    if (!LoadMeshletData(path, data, bounds, extent))
        return false;

    const auto layout = MeshletLOD::MakeBVHLayout(data);
    const auto instances = MakeInstances(extent, true, singleOnly);
    auto p = MeshletLOD::MakeParams(data);
    std::printf("Meshlet CPU BVH format=MPG3 levels=%u clusters=%u parts=%zu nodes=%zu\n",
                data.lodCount, data.GetMeshletCount(), data.groupParts.size(), data.hierarchy.nodes.size());

    // The rendered test uses two frames for the same grid pose. Here we
    // check every pose, including every sweep point, in both culling modes.
    const uint32_t poses = singleOnly ? GridFrame : GridFrame + 1;
    const uint32_t samples = poses + (sweep ? SweepFrames : 0);
    for (uint32_t cull : {0u, 1u})
    {
        p.frustumCull = cull;
        uint64_t full = 0, tested = 0, leaves = 0, nodes = 0, errorCuts = 0, frustumCuts = 0;
        uint32_t mixed = 0;
        for (uint32_t i = 0; i < samples; ++i)
        {
            const uint32_t frame = i < poses ? i : BasicFrames + i - poses;
            const auto s = ValidationSample(frame, extent);
            p.threshold = s.threshold;
            p.firstInstance = s.grid ? 1 : 0;
            p.instanceCount = s.grid ? GridInstances : 1;
            const MeshletLOD::Camera view{
                Matrix4x4f::CreateLookAt(bounds.center + s.offset, bounds.center, {0, 1, 0}),
                Matrix4x4f::CreateInfiniteReverseZPerspective(s.fov, float(CaptureWidth) / CaptureHeight, s.nearZ),
                float(CaptureWidth), s.nearZ};
            MeshletLOD::TraversalStats stats;
            const auto cut = CheckedSelection(data, layout, p, instances, view, frame, &stats);
            if (cut.empty())
                return false;
            full += uint64_t(p.instanceCount) * data.GetMeshletCount();
            tested += stats.testedClusters;
            leaves += stats.visitedLeaves;
            nodes += stats.visitedNodes;
            errorCuts += stats.errorCulled;
            frustumCuts += stats.frustumCulled;
            const auto levels = std::span(cut).subspan(2 * p.instanceCount, p.levelCount);
            if (i >= poses && std::count_if(levels.begin(), levels.end(), [](uint32_t n) { return n > 0; }) > 1)
                ++mixed;
        }
        std::printf("cull=%u frames=%u full=%llu tested=%llu nodes=%llu leaves=%llu "
                    "errorCulled=%llu frustumCulled=%llu mixed=%u ids=match\n",
                    cull, samples, (unsigned long long)full, (unsigned long long)tested,
                    (unsigned long long)nodes, (unsigned long long)leaves, (unsigned long long)errorCuts,
                    (unsigned long long)frustumCuts, mixed);
    }
    std::printf("PASS cpu-bvh checks=%u exactPathFrames=%u sweep=%u\n", samples * 2, samples, samples - poses);
    return true;
}

void MeshletFrameWork::ConfigureValidationFrame()
{
    auto camera = RenderSystem::SceneManager::GetInstance()->GetCamera("MainCamera");
    const auto center = mBounds.center;
    if (mOptions.singleOnly && mValidationFrame == GridFrame)
        mValidationFrame = FirstImage;
    const uint32_t frame = mValidationFrame;
    auto s = ValidationSample(frame, mExtent);
    mSingle = !s.grid;
    mWireframe = false;
    // Let ImGui measure the auto-sized panel before taking its screenshot.
    mShowPanel = frame < FirstImage;
    mImageName = nullptr;
    mParams.capture = MeshletLOD::Capture::Selection;
    mParams.frustumCull = frame == GridFrame + 1 || frame == HiddenFrame;
    mParams.mode = frame == 7 || frame == GridFrame + 1 ? ViewMode::BVH : MeshletLOD::Params{}.mode;
    if (frame >= FirstImage && frame < HiddenFrame)
    {
        // Identical geometry, different shading. Verify the actual RGBA8 attachment
        // independently of the mask written by the mesh shader.
        // The auto-sized inspector and sampled GPU totals need one identical
        // frame to settle after changing depth, threshold or leaf selection.
        const uint32_t view = frame < FirstBVH ? frame - FirstImage : 6 + (frame - FirstBVH) / 2;
        constexpr const char* names[] = {"lod", "clusters", "groups", "error", "wireframe", "panel",
                                         "bvh-depth", "bvh-frontier", "bvh-leaf", "bvh-sphere"};
        if (frame < FirstBVH || (frame - FirstBVH) % 2)
            mImageName = names[view];
        if (view < 4)
            mParams.mode = ViewMode(view);
        mWireframe = view == 4;
        mShowPanel = view >= 5 && IsImGuiEnabled();
        mParams.frustumCull = 1;
        s.offset = Vector3f(0, 0.08f, 1.65f) * mExtent;
        s.nearZ = std::min(0.1f, mExtent * 0.05f);
        if (view >= 6)
        {
            mParams.mode = ViewMode::BVH;
            mBVH.filter = view == 7 ? BVHView::Frontier : BVHView::Depth;
            mBVH.selectVisibleLeaf = view >= 8;
            mBVH.onlySelected = view >= 8;
            mBVH.showSphere = view == 9;
            s.offset = Vector3f(0.55f, 0.28f, 1.65f) * mExtent;
            if (view == 7)
                s.threshold = 4;
        }
    }
    mParams.threshold = s.threshold;
    // Turn completely away after a non-empty frame to catch stale draws and counters.
    if (frame == HiddenFrame)
        s.offset = Vector3f(0, 0, mExtent * 4);
    const auto target = frame == HiddenFrame ? center + s.offset * 2.f : center;
    camera->LookAt(center + s.offset, target, {0, 1, 0});
    camera->SetLens(s.fov, CaptureWidth, CaptureHeight, s.nearZ, std::max(1000.0f, 100 * mExtent));
}

bool MeshletFrameWork::CompareSelection(std::span<const uint32_t> actual)
{
    std::vector<MeshletLOD::CandidatePart> candidates;
    const auto expected = CheckedSelection(mData, GetBVHLayout(), mParams, mInstances, CurrentCamera(),
                                           mValidationFrame, nullptr, mOptions.validate ? &candidates : nullptr);
    uint32_t bvhTasks = 0;
    if (mOptions.validate && !mGpuCull.ValidateResult(mData, mParams.instanceCount, candidates, bvhTasks))
        return false;
    if (expected.empty())
        return false;
    const auto diff = MeshletLOD::SelectionDifference(mParams, expected, actual);
    if (!diff.empty())
    {
        std::fprintf(stderr, "GPU / CPU mismatch: frame=%u cull=%u threshold=%.8g %s\n",
                     mValidationFrame, mParams.frustumCull, mParams.threshold, diff.c_str());
        return false;
    }
    if (mParams.mode == ViewMode::BVH &&
        (mBVH.trace.size() != mData.hierarchy.nodes.size() ||
         mBVH.trace[mData.hierarchy.rootIndex].selected != expected[2 * mParams.inspectedInstance]))
    {
        std::fprintf(stderr, "BVH inspector count mismatch: frame=%u instance=%u\n",
                     mValidationFrame, mParams.inspectedInstance);
        return false;
    }
    const uint32_t n = mParams.instanceCount;
    const uint32_t levels = uint32_t(std::count_if(mTotals.levels.begin(), mTotals.levels.end(),
                                                   [](uint32_t count) { return count > 0; }));
    mCoverageFrames += !mParams.frustumCull;
    mCheckedPairs += uint64_t(n) * mData.GetMeshletCount();
    ++mCheckedFrames;
    if (mValidationFrame >= BasicFrames && levels > 1)
        ++mMixedFrames;
    if (mOptions.validate && mValidationFrame < BasicFrames)
        std::printf("frame=%u instances=%u cull=%u threshold=%.2f clusters=%llu triangles=%llu levels=%u "
                    "ids=match queueInit=match candidates=%zu bvhTasks=%u tasks=%u args=match\n",
                    mValidationFrame, n, mParams.frustumCull, mParams.threshold,
                    (unsigned long long)mTotals.clusters, (unsigned long long)mTotals.triangles, levels,
                    candidates.size(), bvhTasks, mOptions.direct ? n * mParams.taskCount : bvhTasks);
    return true;
}

bool MeshletFrameWork::RenderOffscreen(const RenderCore::CommandBufferPtr& command)
{
    using namespace RenderCore;
    constexpr uint32_t w = CaptureWidth, h = CaptureHeight;
    if (!mImage)
    {
        mImage = mRenderDevice->CreateTexture2D(kTexFormatRGBA8, TextureUsage::TextureUsageRenderTarget, w, h, 1);
        mDepth = mRenderDevice->CreateTexture2D(kTexFormatDepth32Float, TextureUsage::TextureUsageRenderTarget, w, h, 1);
        if (!mOptions.benchmark)
            mImageReadback = mRenderDevice->CreateBuffer(
                RCBufferDesc(w * h * 4, RCBufferUsage::TransferDst, StorageModeShared));
    }
    if (!mImage || !mDepth || (!mOptions.benchmark && (!mImageReadback || !mImageReadback->IsValid())))
        return false;
    RenderPass pass;
    pass.renderRegion = Rect2D(0, 0, w, h);
    auto color = std::make_shared<RenderPassColorAttachment>();
    color->texture = mImage;
    color->clearColor = {0.045f, 0.065f, 0.105f, 0};
    pass.colorAttachments.push_back(color);
    pass.depthAttachment = std::make_shared<RenderPassDepthAttachment>();
    pass.depthAttachment->texture = mDepth;
    pass.depthAttachment->clearDepth = 0;
    // ImGui's projection adapts to the target viewport. Scissors are in window
    // pixels, so scale them as well for a fixed-size capture on HiDPI monitors.
    if (mShowPanel)
        ImGui::GetDrawData()->ScaleClipRects({float(w) / mWidth, float(h) / mHeight});
    if (!Draw(command, &pass))
        return false;

    if (mOptions.benchmark)
        return true;

    // The render pass leaves this attachment in the backend's post-render layout.
    // Make its writes visible to the copy and transition it to a transfer source.
    command->ResourceBarrier(mImage, ResourceAccessType::TransferSrc);
    auto copy = command->CreateBlitEncoder();
    if (!copy)
        return false;
    copy->CopyTextureToBuffer(mImage, 0, 0, {0, 0}, {int(w), int(h)}, mImageReadback, 0, w * 4, 0);
    copy->EndEncode();
    return true;
}

bool MeshletFrameWork::CheckImage()
{
    const auto* rgba = static_cast<const uint8_t*>(mImageReadback->Map());
    if (!rgba)
        return false;
    std::vector<uint8_t> mask(CaptureWidth * CaptureHeight);
    // A broken mesh-to-fragment handoff can produce opaque black geometry.
    // None of the diagnostic palettes use pure black.
    size_t colored = 0;
    for (size_t i = 0; i < mask.size(); ++i)
    {
        const auto* pixel = rgba + 4 * i;
        mask[i] = pixel[3] != 0;
        colored += mask[i] && (pixel[0] || pixel[1] || pixel[2]);
    }
    const size_t covered = std::count(mask.begin(), mask.end(), 1);
    bool ok = covered != 0 && (mShowPanel || colored == covered);
    if (mValidationFrame == FirstImage)
        mReferenceCoverage = mask;
    else if (mShowPanel)
        ok = ok && mask != mReferenceCoverage;
    else if (!mWireframe)
        ok = ok && mask == mReferenceCoverage;

    if (mParams.mode == ViewMode::BVH)
    {
        // Exclude both panels. The lit blue-grey surface has R <= 101 and a
        // channel spread <= 52. Skipped boxes can be grey across a whole layer.
        size_t overlay = 0, gold = 0;
        for (size_t y = 0; y < CaptureHeight; ++y)
            for (size_t x = 350; x < 930; ++x)
            {
                const auto* rgb = rgba + 4 * (CaptureWidth * y + x);
                overlay += rgb[0] > 108 || std::max(rgb[1], rgb[2]) - rgb[0] > 60;
                gold += rgb[0] >= 180 && rgb[1] >= 160 && rgb[2] < 95;
            }
        ok = ok && mBVH.drawnBoxes && overlay > 0;
        if (mBVH.onlySelected)
            ok = ok && mBVH.drawnBoxes == 1 && gold > 0 && mParams.highlightCount &&
                 mBVH.trace[mBVH.selected].selected > 0;
        std::printf("bvh boxes=%u overlay=%zu gold=%zu highlightedRange=%u\n",
                    mBVH.drawnBoxes, overlay, gold, mParams.highlightCount);
    }

    if (!mOptions.captureDirectory.empty())
    {
        const auto path = std::filesystem::path(mOptions.captureDirectory) / (std::string(mImageName) + ".png");
        imagecodec::VImage image(imagecodec::FORMAT_RGBA8, CaptureWidth, CaptureHeight, rgba);
        if (!imagecodec::ImageEncoder::EncodeFile(path.string().c_str(), image, imagecodec::kPNG_Format, 100))
            ok = false;
    }
    mImageReadback->Unmap();
    std::printf("image=%s covered=%zu colored=%zu result=%s\n", mImageName, covered, colored, ok ? "ok" : "failed");
    return ok;
}

void MeshletFrameWork::FinishValidationFrame(bool success)
{
    if (!success)
        return Fail("CPU/GPU validation or image readback failed");
    ++mValidationFrame;
    if (mValidationFrame < BasicFrames + (mOptions.sweep ? SweepFrames : 0))
        return;
    std::printf("PASS frames=%u pairs=%llu exactPathFrames=%u sweep=%u mixed=%u\n",
                mCheckedFrames, (unsigned long long)mCheckedPairs, mCoverageFrames,
                mOptions.sweep ? SweepFrames : 0, mMixedFrames);
    mExitCode = 0;
    GNXEngine::GetRenderWindow()->RequestClose();
}


// Benchmark only. Normal frames never wait for timing samples or read traversal data.
bool MeshletFrameWork::MeasureFrame(const RenderCore::CommandBufferPtr& command)
{
    command->WaitUntilCompleted();
    const double ms = command->GetGPUTimeMS();
    if (!(ms > 0))
    {
        std::fprintf(stderr, "GPU timestamps unavailable on this backend\n");
        return false;
    }
    if (++mValidationFrame > 40)
        mGpuTimes.push_back(ms);
    if (mGpuTimes.size() == 120)
    {
        std::sort(mGpuTimes.begin(), mGpuTimes.end());
        std::printf("GPU path=%s instances=%u offscreen=%ux%u threshold=%.2f cull=%u samples=%zu median=%.4fms p95=%.4fms\n",
                    mOptions.direct ? "direct" : mOptions.rebuildBVH ? "gpu-bvh-rebuild" : "gpu-bvh-reuse",
                    mParams.instanceCount, mWidth, mHeight,
                    mParams.threshold, mParams.frustumCull, mGpuTimes.size(),
                    (mGpuTimes[59] + mGpuTimes[60]) * 0.5, mGpuTimes[113]);
        GNXEngine::GetRenderWindow()->RequestClose();
    }
    return true;
}
