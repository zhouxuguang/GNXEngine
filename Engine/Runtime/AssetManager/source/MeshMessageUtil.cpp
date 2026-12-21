#include "MeshMessageUtil.h"
#include "pb_common.h"
#include "pb_decode.h"
#include "pb_encode.h"
#include "MeshMessage.pb.h"
#include "Runtime/BaseLib/include/LogService.h"
#include "PBUtils.h"
#include <memory>

NS_ASSETMANAGER_BEGIN

bool nanopb_encode_gnx_submeshinfo(pb_ostream_t* stream, const pb_field_t* field, void* const* arg) 
{
	std::vector<SubMeshMessage>* pSubMeshInfos = (std::vector<SubMeshMessage>*)*arg;
	if (!pSubMeshInfos)
	{
		return true;
	}

	for (size_t i = 0; i < pSubMeshInfos->size(); i ++)
	{
		SubMeshMessage& subMeshInfo = (*pSubMeshInfos)[i];

		if (!pb_encode_tag(stream, PB_WT_STRING, field->tag)) 
		{
			return false;
		}

		if (!pb_encode_submessage(stream, SubMeshMessage_fields, &subMeshInfo)) 
		{
			return false;
		}
	}

	return true;
}

bool nanopb_decode_gnx_submeshinfo(pb_istream_t* stream, const pb_field_t* field, void** arg)
{
	std::vector<SubMeshMessage>* pSubMeshInfos = (std::vector<SubMeshMessage>*)*arg;
	if (!pSubMeshInfos)
	{
		pSubMeshInfos = new std::vector<SubMeshMessage>();
		*arg = pSubMeshInfos;
	}

	while (stream->bytes_left > 0)
	{
		SubMeshMessage subMeshInfo = SubMeshMessage_init_default;
		if (!pb_decode(stream, SubMeshMessage_fields, &subMeshInfo))
		{
			return false;
		}
		pSubMeshInfos->push_back(subMeshInfo);
	}

	return true;
}

bool nanopb_encode_gnx_vertex_channel_info(pb_ostream_t* stream, const pb_field_t* field, void* const* arg)
{
	std::vector<VertexChannelMessage>* pVertexChannelInfos = (std::vector<VertexChannelMessage>*)*arg;
	if (!pVertexChannelInfos)
	{
		return true;
	}

	for (size_t i = 0; i < pVertexChannelInfos->size(); i++)
	{
		VertexChannelMessage& vertexChannelInfo = (*pVertexChannelInfos)[i];

		if (!pb_encode_tag_for_field(stream, field))
		{
			return false;
		}

		if (!pb_encode_submessage(stream, VertexChannelMessage_fields, &vertexChannelInfo))
		{
			return false;
		}
	}

	return true;
}

bool nanopb_decode_gnx_vertex_channel_info(pb_istream_t* stream, const pb_field_t* field, void** arg)
{
	std::vector<VertexChannelMessage>* pChannelInfos = (std::vector<VertexChannelMessage>*)*arg;
	if (!pChannelInfos)
	{
		pChannelInfos = new std::vector<VertexChannelMessage>();
		*arg = pChannelInfos;
	}

	while (stream->bytes_left > 0)
	{
		VertexChannelMessage channelInfo = VertexChannelMessage_init_default;
		if (!pb_decode(stream, VertexChannelMessage_fields, &channelInfo))
		{
			return false;
		}

		pChannelInfos->push_back(channelInfo);
	}

	// 这里返回true处理下一个repeated的值
	return true;
}

MeshMessageUtil::MeshMessageUtil()
{
}

MeshMessageUtil::~MeshMessageUtil()
{
}

bool MeshMessageUtil::DecodeMeshMessage(const uint8_t* pData, uint32_t dataSize, Mesh* mesh)
{
	if (!pData || dataSize <= 0 || !mesh)
	{
		return false;
	}

	// 1 先填充结构体，设置编解码回调函数 2 执行解码
	MeshMessage meshMessage = MeshMessage_init_default;
	std::vector<SubMeshMessage> submeshes;
	std::vector<VertexChannelMessage> channelInfos;
	meshMessage.vertexData.funcs.decode = nanopb_decode_gnx_bytes;
	meshMessage.indiceData.funcs.decode = nanopb_decode_gnx_bytes;
	meshMessage.subMeshInfos.funcs.decode = nanopb_decode_gnx_submeshinfo;
	meshMessage.subMeshInfos.arg = &submeshes;
	meshMessage.vertexChannelInfos.funcs.decode = nanopb_decode_gnx_vertex_channel_info;
	meshMessage.vertexChannelInfos.arg = &channelInfos;

	// decode data
	pb_istream_t dec_stream = pb_istream_from_buffer(pData, dataSize);
	const bool decoded = pb_decode(&dec_stream, MeshMessage_fields, &meshMessage);
	std::unique_ptr<pb_bytes_array_t, decltype(&free)> vertices(
		static_cast<pb_bytes_array_t*>(meshMessage.vertexData.arg), free);
	std::unique_ptr<pb_bytes_array_t, decltype(&free)> indices(
		static_cast<pb_bytes_array_t*>(meshMessage.indiceData.arg), free);
	if (!decoded)
	{
		LOG_INFO("pb decode error in %s, error %s\n", __func__, dec_stream.errmsg);
		return false;
	}

	VertexData& vertexData = mesh->GetVertexData();
	vertexData.Resize(meshMessage.vertexCount, meshMessage.vertexSize);

	if (!vertices || vertices->size != vertexData.GetDataSize() ||
		!indices || indices->size % sizeof(uint32_t) != 0)
		return false;
	memcpy(vertexData.GetDataPtr(), vertices->bytes, vertices->size);
	mesh->SetIndices(reinterpret_cast<const uint32_t*>(indices->bytes), indices->size / sizeof(uint32_t));

	ChannelInfo* channels = vertexData.GetChannels();
	for (const auto& channel : channelInfos)
	{
		const size_t index = static_cast<size_t>(channel.vertexChannel);
		if (index >= kShaderChannelCount)
			return false;
		channels[index].offset = channel.offset;
		channels[index].stride = channel.stride;
		channels[index].format = static_cast<VertexFormat>(channel.format);
	}

	for (const auto& section : submeshes)
	{
		SubMeshInfo subMeshInfo{};
		subMeshInfo.firstIndex = section.firstIndex;
		subMeshInfo.indexCount = section.indexCount;
		subMeshInfo.vertexCount = section.vertexCount;
		subMeshInfo.topology = static_cast<PrimitiveMode>(section.topology);
		mesh->AddSubMeshInfo(subMeshInfo);
	}

	return true;
}

ByteVectorPtr MeshMessageUtil::EncodeMeshMessage(const Mesh* mesh)
{
	// 1 先填充结构体的值 2 获得编码后数据大小，分配编码后空间 3 编码
	MeshMessage meshMessage = MeshMessage_init_default;
	meshMessage.indiceType = IndiceType::IndiceType_UnsignedInt;
	meshMessage.indiceCount = mesh->GetIndices().size();
	meshMessage.vertexCount = mesh->GetVertexCount();
	meshMessage.vertexSize = mesh->GetVertexSize();

	const VertexData& vertexData = mesh->GetVertexData();

	// 顶点数据
	std::unique_ptr<pb_bytes_array_t, decltype(&free)> pDataBytes(
		static_cast<pb_bytes_array_t*>(malloc(PB_BYTES_ARRAY_T_ALLOCSIZE(vertexData.GetDataSize()))), free);
	if (!pDataBytes)
		return nullptr;
	pDataBytes->size = vertexData.GetDataSize();
	meshMessage.vertexData.arg = pDataBytes.get();
	meshMessage.vertexData.funcs.encode = nanopb_encode_gnx_bytes;
	memcpy(pDataBytes->bytes, vertexData.GetDataPtr(), pDataBytes->size);

	// 索引数据
	std::unique_ptr<pb_bytes_array_t, decltype(&free)> pIndiceBytes(
		static_cast<pb_bytes_array_t*>(malloc(PB_BYTES_ARRAY_T_ALLOCSIZE(mesh->GetIndices().size() * sizeof(uint32_t)))), free);
	if (!pIndiceBytes)
		return nullptr;
	pIndiceBytes->size = mesh->GetIndices().size() * sizeof(uint32_t);
	meshMessage.indiceData.arg = pIndiceBytes.get();
	meshMessage.indiceData.funcs.encode = nanopb_encode_gnx_bytes;
	memcpy(pIndiceBytes->bytes, mesh->GetIndices().data(), pIndiceBytes->size);

	// submesh信息
	std::vector<SubMeshMessage> submeshes;
	meshMessage.subMeshInfos.arg = &submeshes;
	for (int i = 0; i < mesh->GetSubMeshCount(); i ++)
	{
		SubMeshMessage subMesh = SubMeshMessage_init_default;
		const SubMeshInfo& subMeshInfo = mesh->GetSubMeshInfo(i);
		subMesh.firstIndex = subMeshInfo.firstIndex;
		subMesh.indexCount = subMeshInfo.indexCount;
		subMesh.topology = (PrimitiveType)subMeshInfo.topology;
		subMesh.vertexCount = subMeshInfo.vertexCount;
		submeshes.push_back(subMesh);
	}
	meshMessage.subMeshInfos.funcs.encode = nanopb_encode_gnx_submeshinfo;

	// 顶点通道信息
	std::vector<VertexChannelMessage> channels;
	meshMessage.vertexChannelInfos.arg = &channels;
	for (int i = 0; i < kShaderChannelCount; i ++)
	{
		const ChannelInfo& channelInfo = vertexData.GetChannel(i);
		if (!channelInfo.IsValid())
		{
			continue;
		}

		VertexChannelMessage vertexChannel = VertexChannelMessage_init_default;
		vertexChannel.offset = channelInfo.offset;
		vertexChannel.stride = channelInfo.stride;
		vertexChannel.format = (VertexDataFormat)channelInfo.format;
		vertexChannel.vertexChannel = (VertexChannel)i;

		channels.push_back(vertexChannel);
	}
	meshMessage.vertexChannelInfos.funcs.encode = nanopb_encode_gnx_vertex_channel_info;

	size_t encodedSize = 0;
	pb_get_encoded_size(&encodedSize, MeshMessage_fields, &meshMessage);
	ByteVectorPtr buffer = std::make_shared<ByteVector>();
	buffer->resize(encodedSize);

	// 编码
	pb_ostream_t enc_stream;
	enc_stream = pb_ostream_from_buffer(buffer->data(), buffer->size());
	if (!pb_encode(&enc_stream, MeshMessage_fields, &meshMessage))
	{
		//encode error happened
		LOG_INFO("pb encode error in %s [%s]\n", __func__, PB_GET_ERROR(&enc_stream));
		buffer->clear();
		return buffer;
	}

	buffer->resize(enc_stream.bytes_written);

	return buffer;
}

NS_ASSETMANAGER_END
