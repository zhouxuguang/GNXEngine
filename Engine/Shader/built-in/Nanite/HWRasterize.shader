#include "../GNXEngineCommon.hlsl"

ByteAddressBuffer ClusterPageData;
ByteAddressBuffer MainAndPostNodeAndClusterBatches;

struct PrimitiveAttributesPacked
{
	nointerpolation uint4 PixelValue_ViewId_SwapVW_Mip_ArrayIndex_LevelOffset_ViewRect : TEXCOORD1;
};

struct VSOut
{
	PrimitiveAttributesPacked PrimitivePacked;
	float4 Position	: SV_Position;
};

cbuffer GlobalData
{
	float4x4 MATRIX_Model;
	uint4 Misc0;
	float4 Nanite_ViewOrigin;
	float4 Nanite_ViewForward;//=>FNaniteView.ViewForward
}

struct ClusterInfo
{
	uint BaseAddress;
	uint IndexDataOffset;
	uint IndexCount;
	float4 LODBounds;//bounding sphere
	float LODError;//
	float EdgeLength;//
};

ClusterInfo GetClusterinfo(uint inPageIndex, uint inClusterIndex)
{
	uint pageBaseAddressOffset = ClusterPageData.Load(4u+inPageIndex*4u);
	uint clusterCountOnPage = ClusterPageData.Load(pageBaseAddressOffset);//4u
	uint clusterDataOffset = ClusterPageData.Load(pageBaseAddressOffset+4u+4u*inClusterIndex);
	uint clusterBaseAddressOffset = pageBaseAddressOffset+4u+clusterCountOnPage*4u+clusterDataOffset;
	uint clusterIndexDataOffset = ClusterPageData.Load(clusterBaseAddressOffset);
	uint clusterIndexCount=ClusterPageData.Load(clusterBaseAddressOffset+4u);
	uint4 clusterLODBounds=ClusterPageData.Load4(clusterBaseAddressOffset+8u);
	uint clusterLODErrorAndEdgeLength=ClusterPageData.Load(clusterBaseAddressOffset+24u);
	ClusterInfo clusterInfo;
	clusterInfo.BaseAddress=clusterBaseAddressOffset;
	clusterInfo.IndexDataOffset=clusterIndexDataOffset;
	clusterInfo.IndexCount=clusterIndexCount;
	clusterInfo.LODBounds=asfloat(clusterLODBounds);
	clusterInfo.LODError=f16tof32(clusterLODErrorAndEdgeLength);
	clusterInfo.EdgeLength=f16tof32(clusterLODErrorAndEdgeLength>>16);
	return clusterInfo;
}

VSOut VS(uint vertexID : SV_VertexID, uint VisibleIndex : SV_InstanceID)
{
	VSOut Out = (VSOut)0;
	Out.Position = float4(0.0f, 0.0f, 0.0f, 1.0f);

	uint2 packedCluster = MainAndPostNodeAndClusterBatches.Load2(VisibleIndex * 8u);
	uint pageIndex = packedCluster.x;
	uint clusterIndex = packedCluster.y;
	ClusterInfo clusterInfo = GetClusterinfo(pageIndex, clusterIndex);

	// 每簇固定派发 384 个槽。短簇的填充槽组成退化三角形，不能访问索引表尾部之外。
	if (vertexID >= clusterInfo.IndexCount)
		return Out;

	uint currentVertexIndexOffset = clusterInfo.BaseAddress + clusterInfo.IndexDataOffset;
	uint currentVertexIndexDataOffset = currentVertexIndexOffset + vertexID * 4u;
	uint currentVertexIndex = ClusterPageData.Load(currentVertexIndexDataOffset);
	float3 positionMS = asfloat(ClusterPageData.Load3(clusterInfo.BaseAddress + 28u + currentVertexIndex * 12u));

	float4 posW = mul(float4(positionMS, 1.0), MATRIX_Model);
	Out.Position = mul(mul(posW, MATRIX_V), MATRIX_P);
	Out.PrimitivePacked.PixelValue_ViewId_SwapVW_Mip_ArrayIndex_LevelOffset_ViewRect.x = (pageIndex + 1) << 8 | (clusterIndex + 1);
	return Out;
}

uint2 PS(VSOut In) : SV_Target
{
	uint2 screenCoord = (uint2)In.Position.xy;
	uint pixelValue = In.PrimitivePacked.PixelValue_ViewId_SwapVW_Mip_ArrayIndex_LevelOffset_ViewRect.x;

	float z = In.Position.z; //depth => ue revert z,0.1->1000, => 0~1
	uint uintz = asuint(z); //a>b=> uinta > uintb
	//uint64_t psOut = (uint64_t)uintz << 32 | pixelValue;
	//InterlockedMin(VisBuffer64[screenCoord], psOut);

	return uint2(pixelValue, uintz);
}
