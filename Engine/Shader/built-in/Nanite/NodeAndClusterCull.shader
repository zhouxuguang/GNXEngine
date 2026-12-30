#include "../GNXEngineCommon.hlsl"

struct FQueueState
{
	uint mTotalClusterCount;
	uint mClusterWriteOffset;
};

ByteAddressBuffer HierarchyBuffer : register(t0);
ByteAddressBuffer CurrentIndirectArgs : register(t1);
RWByteAddressBuffer OutResult : register(u2);
RWStructuredBuffer<FQueueState> QueueState : register(u3);
RWByteAddressBuffer OutMainAndPostNodeAndClusterBatches : register(u4);

cbuffer GlobalData
{
	float4x4 MATRIX_Model;
	uint4 Misc0;
	float4 Nanite_ViewOrigin;
	float4 Nanite_ViewForward; //=>FNaniteView.ViewForward
}

#define NANITE_MAX_BVH_NODE_FANOUT_BITS						2
#define NANITE_MAX_BVH_NODE_FANOUT_MASK						((1 << NANITE_MAX_BVH_NODE_FANOUT_BITS)-1)
#define NANITE_MAX_BVH_NODE_FANOUT							(1 << NANITE_MAX_BVH_NODE_FANOUT_BITS)
#define NANITE_BVH_NODE_ENABLE_MASK							((1 << NANITE_MAX_BVH_NODE_FANOUT)-1)
#define HIERARCHY_NODE_SLICE_SIZE	((4 + 4 + 4 + 1) * 4 * NANITE_MAX_BVH_NODE_FANOUT)

#define NANITE_MAX_CLUSTERS_PER_GROUP_BITS					9
#define NANITE_MAX_GROUP_PARTS_BITS							5
#define NANITE_MAX_RESOURCE_PAGES_BITS						16 // 2GB of 32kb root pages or 4GB of 64kb streaming pages

#define USE_MANUAL_LOD_LEVEL 0u
static const uint NodeQueueBase = 1024u * 8u; // 1024 个 uint2 候选之后是节点队列

struct FHierarchyNodeSlice
{
	float4	LODBounds;
	float3	BoxBoundsCenter;
	float3	BoxBoundsExtent;
	float	MinLODError;
	float	MaxParentLODError;
	uint	ChildStartReference;	// Can be node (index) or cluster (page:cluster)
	uint	NumChildren;
	uint	StartPageIndex;
	uint	NumPages;
	bool	bEnabled;
	bool	bLoaded;
	bool	bLeaf;
};

uint BitFieldExtractU32(uint Data, uint Size, uint Offset)
{
	// Shift amounts are implicitly &31 in HLSL, so they should be optimized away on most platforms
	// In GLSL shift amounts < 0 or >= word_size are undefined, so we better be explicit
	Size &= 31;
	Offset &= 31;
	return (Data >> Offset) & ((1u << Size) - 1u);
}

void StoreCluster(inout uint clusterOffset, FHierarchyNodeSlice hierarchyNodeSlice)
{
	uint clusterCount = hierarchyNodeSlice.NumChildren;
	uint pageIndex = hierarchyNodeSlice.ChildStartReference >> 8;
	uint localClusterOffset = hierarchyNodeSlice.ChildStartReference & 0xFFu;
	uint localClusterPageIndexEnd = localClusterOffset + clusterCount;
	for (uint localClusterPageIndex = localClusterOffset; localClusterPageIndex < localClusterPageIndexEnd; localClusterPageIndex ++)
	{
		OutMainAndPostNodeAndClusterBatches.Store2(clusterOffset * 8u, uint2(pageIndex, localClusterPageIndex));
		clusterOffset ++;
	}
}

FHierarchyNodeSlice UnpackHierarchyNodeSlice(uint4 RawData0, uint4 RawData1, uint4 RawData2, uint RawData3)
{
	const uint4 Misc0 = RawData1;
	const uint4 Misc1 = RawData2;
	const uint  Misc2 = RawData3;

	FHierarchyNodeSlice Node;
	Node.LODBounds				= asfloat(RawData0);

	Node.BoxBoundsCenter		= asfloat(Misc0.xyz);
	Node.BoxBoundsExtent		= asfloat(Misc1.xyz);

	Node.MinLODError			= f16tof32(Misc0.w);
	Node.MaxParentLODError		= f16tof32(Misc0.w >> 16);
	Node.ChildStartReference	= Misc1.w;						// When changing this, remember to also update StoreHierarchyNodeChildStartReference
	Node.bLoaded				= (Misc1.w != 0xFFFFFFFFu);

	Node.NumChildren			= BitFieldExtractU32(Misc2, NANITE_MAX_CLUSTERS_PER_GROUP_BITS, 0);
	Node.NumPages				= BitFieldExtractU32(Misc2, NANITE_MAX_GROUP_PARTS_BITS, NANITE_MAX_CLUSTERS_PER_GROUP_BITS);
	Node.StartPageIndex			= BitFieldExtractU32(Misc2, NANITE_MAX_RESOURCE_PAGES_BITS, NANITE_MAX_CLUSTERS_PER_GROUP_BITS + NANITE_MAX_GROUP_PARTS_BITS);
	Node.bEnabled				= Misc2 != 0u;
	Node.bLeaf					= Misc2 != 0xFFFFFFFFu;

	return Node;
}

#define HIERARCHY_NODE_SLICE_SIZE	((4 + 4 + 4 + 1) * 4 * NANITE_MAX_BVH_NODE_FANOUT)

FHierarchyNodeSlice GetHierarchyNodeSlice(ByteAddressBuffer InputBuffer, uint NodeIndex, uint ChildIndex)
{
	const uint BaseAddress	= NodeIndex * HIERARCHY_NODE_SLICE_SIZE;

	const uint4 RawData0	= InputBuffer.Load4(BaseAddress + 16 * ChildIndex);
	const uint4 RawData1	= InputBuffer.Load4(BaseAddress + (NANITE_MAX_BVH_NODE_FANOUT * 16) + 16 * ChildIndex);
	const uint4 RawData2	= InputBuffer.Load4(BaseAddress + (NANITE_MAX_BVH_NODE_FANOUT * 32) + 16 * ChildIndex);
	const uint  RawData3	= InputBuffer.Load( BaseAddress + (NANITE_MAX_BVH_NODE_FANOUT * 48) +  4 * ChildIndex);
	
	return UnpackHierarchyNodeSlice(RawData0, RawData1, RawData2, RawData3);
}

float2 GetProjectionScales(float4 sphere)
{
	if (MATRIX_P[3][3] >= 1.0f)
	{
		//not ortho
		return float2(1.0f, 1.0f);
	}
	//translated world
	//min z(0.1) * 0.1,max(0.9) z * 100.0

	float3 center = sphere.xyz;
	float radius = sphere.w;
	
	float distanceToSphereCenterSq = dot(center, center);
	float distanceToSphereCenter = sqrt(distanceToSphereCenterSq);
	
	float zVS = dot(Nanite_ViewForward.xyz, center);//center
	
	float xVSSq = distanceToSphereCenterSq - zVS * zVS;
	float xVS = sqrt(max(0.0f, xVSSq));

	float distanceToTangentPointSq = distanceToSphereCenterSq - radius * radius;
	float distanceToTangentPoint = sqrt(max(0.0f, distanceToTangentPointSq));

	float sinTheta = radius / distanceToSphereCenter;
	float cosTheta = distanceToTangentPoint / distanceToSphereCenter;

	float a = (-sinTheta * xVS + cosTheta * zVS) / distanceToSphereCenter;
	float b = (sinTheta * xVS + cosTheta * zVS) / distanceToSphereCenter;

	float minZ = max(0.1f, zVS - radius);
	float maxZ = max(0.1f, zVS + radius);
	
	if (zVS + radius > 0.1f)
	{
		return float2(minZ * a, maxZ * b);
	}
	
	return float2(0.0f, 0.0f);
}

bool ShouldVisitChild(FHierarchyNodeSlice hierarchyNodeSlice)
{
	float3 boundingSphere = hierarchyNodeSlice.LODBounds.xyz;
	float4 boundingSpherePositionWS = mul(float4(boundingSphere, 1.0f), MATRIX_Model);
	boundingSpherePositionWS = float4(boundingSpherePositionWS.xyz - Nanite_ViewOrigin.xyz, 1.0f);

	//QEM : Quadric Error Metric
	float2 projectionScales = GetProjectionScales(float4(boundingSpherePositionWS.xyz, hierarchyNodeSlice.LODBounds.w));
	float lodScale = Nanite_ViewOrigin.w;
	float threshold = lodScale * hierarchyNodeSlice.MaxParentLODError;
	if (projectionScales.x <= threshold)
	{
		// projectionScales.y > minLODError
		return true;
	}
	return false;
}

struct NextClusterSelectionArgs
{
	uint mNextArgOffset;
	uint mNextArgCount;
	bool mIsNextArgOffsetInited;
};

uint VisitBVHNode(FHierarchyNodeSlice hierarchyNodeSlice,
	inout NextClusterSelectionArgs nextClusterSelectionArgs,
	inout uint nodeOffset, inout uint clusterOffset)
{
	bool bShouldVisitChild = ShouldVisitChild(hierarchyNodeSlice);
	if (USE_MANUAL_LOD_LEVEL == 1u)
	{
		bShouldVisitChild = true;
	}

	if (bShouldVisitChild && !hierarchyNodeSlice.bLeaf && hierarchyNodeSlice.ChildStartReference != 0u)
	{
		if (!nextClusterSelectionArgs.mIsNextArgOffsetInited)
		{
			nextClusterSelectionArgs.mIsNextArgOffsetInited = true;
			nextClusterSelectionArgs.mNextArgOffset = nodeOffset;
		}

		OutMainAndPostNodeAndClusterBatches.Store(NodeQueueBase + nodeOffset * 4u, hierarchyNodeSlice.ChildStartReference);
		nextClusterSelectionArgs.mNextArgCount ++;
		nodeOffset ++;
	}

	else
	{
		if (bShouldVisitChild)
		{
			if (USE_MANUAL_LOD_LEVEL == 1u)
			{
				if (Misc0.x == hierarchyNodeSlice.NumPages)
				{
					StoreCluster(clusterOffset, hierarchyNodeSlice);
					return hierarchyNodeSlice.NumChildren;
				}
			}
			else
			{
				StoreCluster(clusterOffset, hierarchyNodeSlice);
				return hierarchyNodeSlice.NumChildren;
			}
		}
	}

	return 0u;
}

[numthreads(1, 1, 1)]//1 -> wave : 32 
void CS()
{
	uint totalClusterCount = 0u;
    //hierarchy node -> cluster :index
    //hierarchy node -> child node -> OutResult
    //0->1091 : 1092 uint => 52 uint bvh node => 4 child [13 uint]
	NextClusterSelectionArgs nextClusterSelectionArgs;
	nextClusterSelectionArgs.mIsNextArgOffsetInited = false;
	nextClusterSelectionArgs.mNextArgOffset = 0u;
	nextClusterSelectionArgs.mNextArgCount = 0u;

	uint dataOffset = 20u;
	uint currentArgOffset = 0u;
	uint currentStartIndexDataOffset = CurrentIndirectArgs.Load(dataOffset);
	uint currentArgCount = CurrentIndirectArgs.Load(dataOffset + 4);
	//cluster => uint2(pageIndex,clusterIndex) => 8byte
	
	//OutMainAndPostNodeAndClusterBatches:c0,c1 ... cn,1024 => node, 0,1,10,18,20
	uint currentWorkIndirectNodeOffset = currentStartIndexDataOffset + currentArgCount;
	uint clusterOffset = QueueState[0].mClusterWriteOffset;

	// RasterClear 只初始化了队列的起点和长度。第 0 轮由本线程写入根节点，
	// 不能假定从瞬态资源池取出的 Batches 原本为零。
	if (currentStartIndexDataOffset == 0u)
		OutMainAndPostNodeAndClusterBatches.Store(NodeQueueBase, 0u);

	for (uint i = 0; i < currentArgCount; i ++)
	{
		uint currentNodeIndex = OutMainAndPostNodeAndClusterBatches.Load(NodeQueueBase + (currentStartIndexDataOffset + i) * 4u);

		FHierarchyNodeSlice hierarchyNodeSlice = GetHierarchyNodeSlice(HierarchyBuffer, currentNodeIndex, 0u);
		totalClusterCount += VisitBVHNode(hierarchyNodeSlice, nextClusterSelectionArgs, currentWorkIndirectNodeOffset, clusterOffset);

		hierarchyNodeSlice = GetHierarchyNodeSlice(HierarchyBuffer, currentNodeIndex, 1u);
		totalClusterCount += VisitBVHNode(hierarchyNodeSlice, nextClusterSelectionArgs, currentWorkIndirectNodeOffset, clusterOffset);

		hierarchyNodeSlice = GetHierarchyNodeSlice(HierarchyBuffer, currentNodeIndex, 2u);
		totalClusterCount += VisitBVHNode(hierarchyNodeSlice, nextClusterSelectionArgs, currentWorkIndirectNodeOffset, clusterOffset);

		hierarchyNodeSlice = GetHierarchyNodeSlice(HierarchyBuffer, currentNodeIndex, 3u);
		totalClusterCount += VisitBVHNode(hierarchyNodeSlice, nextClusterSelectionArgs, currentWorkIndirectNodeOffset, clusterOffset);
	}

	QueueState[0].mTotalClusterCount = clusterOffset;
	QueueState[0].mClusterWriteOffset = clusterOffset;

	OutResult.Store4(0, uint4(384u, clusterOffset, 0u, 0u));
	OutResult.Store4(dataOffset, uint4(currentStartIndexDataOffset + currentArgCount,
		nextClusterSelectionArgs.mNextArgCount, 0u, 0u));
}
