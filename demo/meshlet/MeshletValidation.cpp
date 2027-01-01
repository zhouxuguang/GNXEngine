#include "MeshletFrameWork.h"
#include "Runtime/ImageCodec/include/ImageEncoder.h"
#include "Runtime/RenderSystem/include/SceneManager.h"
#include <imgui.h>
#include <algorithm>
#include <bit>
#include <cstdio>
#include <filesystem>

using MeshletLOD::ViewMode;
using namespace mathutil;

namespace
{
constexpr uint32_t FirstImage = 11;
constexpr uint32_t FirstBVH = FirstImage + 6;
constexpr uint32_t BasicFrames = FirstBVH + 4 * 2;
constexpr float Distances[] = {1, 2, 3, 4, 8, 12};
constexpr float Thresholds[] = {0.25f, 0.5f, 1, 2, 4};
constexpr uint32_t SweepFrames = 191 * std::size(Thresholds);
}

void MeshletFrameWork::ConfigureValidationFrame()
{
    auto camera = RenderSystem::SceneManager::GetInstance()->GetCamera("MainCamera");
    const auto center = mBounds.center;
    const uint32_t frame = mValidationFrame;
    float fov = 45;
    float nearZ = 0.1f;
    Vector3f offset(0, 0, 1);
    mSingle = true;
    mWireframe = false;
    // Let ImGui measure the auto-sized panel before taking its screenshot.
    mShowPanel = frame < FirstImage;
    mImageName = nullptr;
    mParams.capture = MeshletLOD::Capture::Selection;
    mParams.frustumCull = 0;
    mParams.threshold = 1;
    mParams.mode = MeshletLOD::Params{}.mode;
    if (frame < std::size(Distances))
        offset.z = Distances[frame];
    else if (frame == 6)
        mParams.threshold = 0; // exact equality with the leaf error
    else if (frame == 7)
    {
        offset.z = 0.05f; // near-plane intersection, including the eye inside a sphere
        mParams.mode = ViewMode::BVH;
    }
    else if (frame == 8)
    {
        offset = Vector3f(-0.7f, 0.35f, 1.25f) * mExtent;
        mParams.threshold = 2.5f;
        fov = 68;
    }
    else if (frame == 9 || frame == 10)
    {
        mSingle = false;
        mParams.frustumCull = frame == 10;
        if (frame == 10)
            mParams.mode = ViewMode::BVH;
        offset = Vector3f(0, 2.5f, 5.5f) * mExtent;
    }
    else if (frame < BasicFrames)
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
        offset = Vector3f(0, 0.08f, 1.65f) * mExtent;
        nearZ = std::min(0.1f, mExtent * 0.05f);
        if (view >= 6)
        {
            mParams.mode = ViewMode::BVH;
            mBVH.filter = view == 7 ? BVHView::Frontier : BVHView::Depth;
            mBVH.selectVisibleLeaf = view >= 8;
            mBVH.onlySelected = view >= 8;
            mBVH.showSphere = view == 9;
            offset = Vector3f(0.55f, 0.28f, 1.65f) * mExtent;
            if (view == 7)
                mParams.threshold = 4;
        }
    }
    else
    {
        const uint32_t sample = frame - BasicFrames;
        offset.z = float(10 + sample / std::size(Thresholds)) / 10.0f;
        mParams.threshold = Thresholds[sample % std::size(Thresholds)];
    }
    camera->LookAt(center + offset, center, {0, 1, 0});
    camera->SetLens(fov, 1280, 720, nearZ, std::max(1000.0f, 100 * mExtent));
}

bool MeshletFrameWork::CompareSelection(std::span<const uint32_t> actual)
{
    const auto view = CurrentCamera();
    const auto expected = MeshletLOD::Reference(mData, mParams, mInstances, view);
    const auto bvh = MeshletLOD::TraverseBVH(mData, GetBVHLayout(), mParams, mInstances, view);
    if (bvh != expected)
    {
        const auto mismatch = std::mismatch(bvh.begin(), bvh.end(), expected.begin(), expected.end());
        std::fprintf(stderr, "BVH / full scan mismatch: frame=%u feedback word=%zu threshold=%.8g\n",
                     mValidationFrame, size_t(mismatch.first - bvh.begin()), mParams.threshold);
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
    const uint32_t words = mParams.maskWords;
    const bool checkPaths = !mParams.frustumCull;
    uint32_t levels = 0;
    for (uint32_t level = 0; level < mParams.levelCount; ++level)
    {
        if (mTotals.levels[level] != expected[2 * n + level])
        {
            std::fprintf(stderr, "LOD%u count mismatch: frame=%u CPU=%u GPU=%u\n", level, mValidationFrame,
                         expected[2 * n + level], mTotals.levels[level]);
            return false;
        }
        levels += mTotals.levels[level] != 0;
    }
    for (uint32_t i = 0; i < n; ++i)
    {
        const size_t base = mParams.FeedbackWords(MeshletLOD::Capture::Counts) + size_t(i) * words;
        const auto mask = actual.subspan(base, words);
        for (uint32_t w = 0; w < words; ++w)
        {
            const uint32_t diff = mask[w] ^ expected[base + w];
            if (diff == 0)
                continue;
            const uint32_t bit = std::countr_zero(diff);
            std::fprintf(stderr, "LOD mismatch: frame=%u instance=%u cluster=%u CPU=%u GPU=%u threshold=%.8g\n",
                         mValidationFrame, i, 32 * w + bit, (expected[base + w] >> bit) & 1u,
                         (mask[w] >> bit) & 1u, mParams.threshold);
            return false;
        }
        if (actual[2 * i] != expected[2 * i] || actual[2 * i + 1] != expected[2 * i + 1])
        {
            std::fprintf(stderr, "Count mismatch: frame=%u instance=%u CPU=%u/%u GPU=%u/%u\n",
                         mValidationFrame, i, expected[2 * i], expected[2 * i + 1],
                         actual[2 * i], actual[2 * i + 1]);
            return false;
        }
        if (checkPaths && !MeshletLOD::HasExactCoverage(mData, mask))
        {
            std::fprintf(stderr, "A path has zero or multiple hits: frame=%u instance=%u\n", mValidationFrame, i);
            return false;
        }
    }

    mCoverageFrames += checkPaths;
    mCheckedPairs += uint64_t(n) * mData.GetMeshletCount();
    ++mCheckedFrames;
    if (mValidationFrame >= BasicFrames && levels > 1)
        ++mMixedFrames;
    if (mOptions.validate && mValidationFrame < BasicFrames)
        std::printf("frame=%u instances=%u cull=%u threshold=%.2f clusters=%llu triangles=%llu levels=%u ids=match\n",
                    mValidationFrame, n, mParams.frustumCull, mParams.threshold,
                    (unsigned long long)mTotals.clusters, (unsigned long long)mTotals.triangles, levels);
    return true;
}

bool MeshletFrameWork::RenderValidationImage(const RenderCore::CommandBufferPtr& command)
{
    using namespace RenderCore;
    constexpr uint32_t w = 1280, h = 720;
    if (!mImageReadback)
    {
        mImage = mRenderDevice->CreateTexture2D(kTexFormatRGBA8, TextureUsage::TextureUsageRenderTarget, w, h, 1);
        mDepth = mRenderDevice->CreateTexture2D(kTexFormatDepth32Float, TextureUsage::TextureUsageRenderTarget, w, h, 1);
        mImageReadback = mRenderDevice->CreateBuffer(
            RCBufferDesc(w * h * 4, RCBufferUsage::TransferDst, StorageModeShared));
    }
    if (!mImage || !mDepth || !mImageReadback || !mImageReadback->IsValid())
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
    auto encoder = command->CreateRenderEncoder(pass);
    if (!encoder)
        return false;
    // ImGui's projection adapts to the target viewport. Scissors are in window
    // pixels, so scale them as well for a fixed-size capture on HiDPI monitors.
    if (mShowPanel)
        ImGui::GetDrawData()->ScaleClipRects({float(w) / mWidth, float(h) / mHeight});
    Draw(encoder);
    encoder->EndEncode();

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
    std::vector<uint8_t> mask(1280 * 720);
    for (size_t i = 0; i < mask.size(); ++i)
        mask[i] = rgba[4 * i + 3] != 0;
    const size_t covered = std::count(mask.begin(), mask.end(), 1);
    bool ok = covered != 0;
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
        for (size_t y = 0; y < 720; ++y)
            for (size_t x = 350; x < 930; ++x)
            {
                const auto* rgb = rgba + 4 * (1280 * y + x);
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
        imagecodec::VImage image(imagecodec::FORMAT_RGBA8, 1280, 720, rgba);
        if (!imagecodec::ImageEncoder::EncodeFile(path.string().c_str(), image, imagecodec::kPNG_Format, 100))
            ok = false;
    }
    mImageReadback->Unmap();
    std::printf("image=%s covered=%zu result=%s\n", mImageName, covered, ok ? "ok" : "failed");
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
