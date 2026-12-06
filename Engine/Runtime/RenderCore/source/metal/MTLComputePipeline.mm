//
//  MTLComputePipeline.mm
//  rendercore
//
//  Created by zhouxuguang on 2024/5/12.
//

#include "MTLComputePipeline.h"
#include "MTLPipelineCache.h"

NAMESPACE_RENDERCORE_BEGIN

MTLComputePipeline::MTLComputePipeline(id<MTLDevice> device, ShaderFunctionPtr kernelFunction, MTLSize threadgroupSize,
                                       const std::shared_ptr<MTLPipelineCache>& pipelineCache) : ComputePipeline(kernelFunction)
{
    mPipelineCache = pipelineCache;

    @autoreleasepool
    {
        assert(kernelFunction);
        NSError* error = nil;
        MTLShaderFunctionPtr shaderPtr = std::dynamic_pointer_cast<MTLShaderFunction>(kernelFunction);

#ifdef SUPPORTED_BINARY_ARCHIVE
        // Use MTLComputePipelineDescriptor (macOS 12+) to support binaryArchives hint
        MTLComputePipelineDescriptor* computeDes = [MTLComputePipelineDescriptor new];
        computeDes.computeFunction = shaderPtr->GetShaderFunction();
        if (mPipelineCache && !mPipelineCache->IsCaptureMode())
        {
            id<MTLBinaryArchive> archive = mPipelineCache->GetBinaryArchive();
            if (archive)
            {
                computeDes.binaryArchives = @[archive];
            }
        }

        MTLComputePipelineReflection* reflectionObj = nil;
        MTLPipelineOption option = MTLPipelineOptionBufferTypeInfo | MTLPipelineOptionArgumentInfo;
        mComputePSO = [device newComputePipelineStateWithDescriptor:computeDes
                                                            options:option
                                                         reflection:&reflectionObj
                                                              error:&error];
#else
        // Fallback for older SDKs: use legacy function-based API
        MTLComputePipelineReflection* reflectionObj = nil;
        MTLPipelineOption option = MTLPipelineOptionBufferTypeInfo | MTLPipelineOptionArgumentInfo;
        mComputePSO = [device newComputePipelineStateWithFunction:shaderPtr->GetShaderFunction()
                                                     options:option
                                                  reflection:&reflectionObj
                                                       error:&error];
#endif

        if (!mComputePSO)
        {
            NSLog(@"创建 Metal Compute Pipeline 失败: %@", error);
            return;
        }

        if (threadgroupSize.width || threadgroupSize.height || threadgroupSize.depth)
        {
            const MTLSize limit = device.maxThreadsPerThreadgroup;
            if (!threadgroupSize.width || !threadgroupSize.height || !threadgroupSize.depth
                || threadgroupSize.width > limit.width || threadgroupSize.height > limit.height
                || threadgroupSize.depth > limit.depth
                || threadgroupSize.width * threadgroupSize.height * threadgroupSize.depth > mComputePSO.maxTotalThreadsPerThreadgroup)
            {
                NSLog(@"Metal compute shader %@ has an unsupported threadgroup size (%lu, %lu, %lu), max threads %lu",
                      shaderPtr->GetShaderFunction().name, (unsigned long)threadgroupSize.width,
                      (unsigned long)threadgroupSize.height, (unsigned long)threadgroupSize.depth,
                      (unsigned long)mComputePSO.maxTotalThreadsPerThreadgroup);
                mComputePSO = nil;
                return;
            }
            mThreadgroupSize = threadgroupSize;
        }
        else
        {
            // Raw MSL and older assets may lack the shader's declared threadgroup size.
            const NSUInteger width = mComputePSO.threadExecutionWidth;
            mThreadgroupSize = MTLSizeMake(width, mComputePSO.maxTotalThreadsPerThreadgroup / width, 1);
        }

#ifdef SUPPORTED_BINARY_ARCHIVE
        if (mPipelineCache)
            mPipelineCache->AddComputePipelineFunctions(computeDes);
#endif

        if (!reflectionObj)
        {
            return;
        }

    #if SUPPORTED_NEW_REFLECT
        for (id<MTLBinding> arg in reflectionObj.bindings)
        {
            NSLog(@"MTLComputePipeline::GenerateRefectionInfo Found arg: %@, index = %lu\n", arg.name, (unsigned long)arg.index);

            mResourceMap[arg.name.UTF8String] = arg.index;
        }
    #else
        for (MTLArgument * arg in reflectionObj.arguments)
        {
            NSLog(@"MTLComputePipeline::GenerateRefectionInfo Found arg: %@, index = %lu\n", arg.name, (unsigned long)arg.index);

            mResourceMap[arg.name.UTF8String] = arg.index;
        }
    #endif
    }
}

void MTLComputePipeline::GetThreadGroupSizes(uint32_t &x, uint32_t &y, uint32_t &z)
{
    x = static_cast<uint32_t>(mThreadgroupSize.width);
    y = static_cast<uint32_t>(mThreadgroupSize.height);
    z = static_cast<uint32_t>(mThreadgroupSize.depth);
}

NAMESPACE_RENDERCORE_END
