#ifndef GNX_OCEAN_SIMULATION_H
#define GNX_OCEAN_SIMULATION_H

#include "Runtime/RenderSystem/include/RSDefine.h"
#include "Runtime/RenderCore/include/CommandBuffer.h"

#include <array>

NS_RENDERSYSTEM_BEGIN

class RENDERSYSTEM_API OceanSimulation
{
public:
    bool Initialize();

    // Time in seconds. The Showcase preset animates at half speed.
    // For a fixed-time preview, start at the foam equilibrium for that phase.
    bool Update(const RenderCore::CommandBufferPtr& commands, float timeSeconds, bool steadyFoam = false);

    const RenderCore::RCTexture2DArrayPtr& GetDisplacement() const { return mDisplacement; }
    const RenderCore::RCTexture2DArrayPtr& GetSlope() const { return mSlope; }
    const RenderCore::RCTexture2DPtr& GetVariation() const { return mVariation; }

private:
    RenderCore::ComputePipelinePtr mInitialize;
    RenderCore::ComputePipelinePtr mUpdate;
    RenderCore::ComputePipelinePtr mHorizontal;
    RenderCore::ComputePipelinePtr mVertical;
    RenderCore::ComputePipelinePtr mAssemble;
    RenderCore::RCBufferPtr mSpectralBands;
    std::array<RenderCore::UniformBufferPtr, 3> mParameters;
    RenderCore::RCTexture2DArrayPtr mInitialSpectrum;
    RenderCore::RCTexture2DArrayPtr mSpectrum;
    RenderCore::RCTexture2DArrayPtr mSpectrumScratch;
    RenderCore::RCTexture2DArrayPtr mDisplacement;
    RenderCore::RCTexture2DArrayPtr mDisplacementScratch;
    RenderCore::RCTexture2DArrayPtr mSlope;
    RenderCore::RCTexture2DPtr mVariation;
    RenderCore::RCTexture2DPtr mVariationScratch;
    size_t mFrame = 0;
    bool mHasSpectrum = false;
};

NS_RENDERSYSTEM_END

#endif
