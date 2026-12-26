//
//  Material.h
//  GNXEngine
//
//  Created by zhouxuguang on 2022/8/20.
//

#ifndef GNXENGINE_MATERIAL_SDDFJGJ_INCLUDE
#define GNXENGINE_MATERIAL_SDDFJGJ_INCLUDE

#include "RSDefine.h"
#include "Runtime/MathUtil/include/Vector3.h"
#include "Runtime/MathUtil/include/Vector4.h"
#include "Runtime/RenderCore/include/RCTexture.h"
#include "Runtime/RenderCore/include/GraphicsPipeline.h"
#include "Runtime/RenderCore/include/UniformBuffer.h"
#include "TextureSlot.h"
#include "ShaderAsset.h"
#include <unordered_map>
#include <string>

NS_RENDERSYSTEM_BEGIN

class RENDERSYSTEM_API Material
{
public:
    // 材质类型枚举
    enum class MaterialType
    {
        PBR,                // PBR材质
        Diffuse,            // 简单漫反射
        SkinPBR,            // 蒙皮PBR材质
        Unlit,              // 无光照材质
        VirtualTexturePBR   // 虚拟纹理 PBR材质（带 page table + atlas 采样）
    };

    // 不透明度模式：Opaque 不透明；Mask 是 alpha mask（沿用 alphaMask 属性）；Blend 半透明（WBOIT）
    enum class AlphaMode
    {
        Opaque = 0,
        Mask = 1,
        Blend = 2
    };
    
    Material();
    
    ~Material();

    AlphaMode GetAlphaMode() const { return mAlphaMode; }
    void SetAlphaMode(AlphaMode mode) { mAlphaMode = mode; }
    bool IsTransparent() const { return mAlphaMode == AlphaMode::Blend; }

    float GetOpacity() const { return mOpacity; }
    void SetOpacity(float opacity) { mOpacity = opacity; }

    const mathutil::Vector4f& GetBaseColorFactor() const { return mBaseColorFactor; }
    void SetBaseColorFactor(const mathutil::Vector4f& color) { mBaseColorFactor = color; }

    const mathutil::Vector4f& GetEmissiveFactor() const { return mEmissiveFactor; }
    void SetEmissiveFactor(const mathutil::Vector3f& color);
    UniformBufferPtr GetEmissiveUBO();

    float GetMetallicFactor() const { return mMetallicFactor; }
    void SetMetallicFactor(float metallic) { mMetallicFactor = metallic; }

    float GetRoughnessFactor() const { return mRoughnessFactor; }
    void SetRoughnessFactor(float roughness) { mRoughnessFactor = roughness; }

    // 半透明电介质。封闭网格按视线穿过的长度计算吸收，薄片可指定单面的等效厚度。
    struct Transmission
    {
        float ior = 0.0f;                      // >1 启用透射，默认走普通 alpha 混合
        mathutil::Vector3f absorption{0, 0, 0}; // RGB 吸收系数，单位为世界长度的倒数
        float sheetThickness = 0.0f;           // 0 表示封闭网格
        float refractionDistance = 0.0f;       // 屏幕空间折射的估计行程，0 关闭折射偏移
    };
    const Transmission& GetTransmission() const { return mTransmission; }
    void SetTransmission(const Transmission& transmission) { mTransmission = transmission; }
    
    bool HasProperty(const std::string& name);
    
    std::string GetName() const;
    void SetName(const std::string& name);
    
    // 获得默认的材质
    static Material *GetDefault();
    static std::shared_ptr<Material> GetDefaultDiffuseMaterial();
    
    static std::shared_ptr<Material> CreateMaterial(const char *shaderStrPath);
    static Material *CreateMaterial(ShaderAssetPtr shader);
    
    // 设置材质关联的shader
    void SetShader(ShaderAssetPtr shader);
    const ShaderAssetPtr GetShader() const;
    
    // G-Buffer相关方法
    void SetMaterialType(MaterialType type);
    MaterialType GetMaterialType() const;
    
    // 设置G-Buffer shader
    void SetGBufferShader(ShaderAssetPtr shader);
    const ShaderAssetPtr GetGBufferShader() const;
    
    // 设置G-Buffer PSO
    void SetGBufferPSO(GraphicsPipelinePtr pso);
    GraphicsPipelinePtr GetGBufferPSO() const;
    
    // 获取材质对应的G-Buffer shader路径（用于自动加载）
    static const char* GetGBufferShaderPath(MaterialType type);
    
    // 设置颜色
    void SetColor(const std::string& name, const mathutil::Vector4f &color);
    bool GetColor(const std::string& name, mathutil::Vector4f &color);
    
    void SetValue(const std::string& name, const float value);
    bool GetValue(const std::string& name, float &value);
    
    void SetTexture(const std::string& name, RCTexturePtr texture);
    RCTexturePtr GetTexture(const std::string& name);
    
    // 设置纹理及其采样器描述
    void SetTexture(const std::string& name, RCTexturePtr texture, const SamplerDesc& samplerDesc);
    
    // 获取纹理槽（纹理+采样器描述）
    const TextureSlot* GetTextureSlot(const std::string& name) const;
    
    // 获取所有纹理槽
    const std::unordered_map<std::string, TextureSlot>& GetAllTextureSlots() const;
    
    void SetPSO(GraphicsPipelinePtr pso)
    {
        mPSO = pso;
    }
    
    GraphicsPipelinePtr GetPSO() const
    {
        return mPSO;
    }
    
private:
    typedef std::unordered_map<std::string, TextureSlot> TextureSlotMap;
    TextureSlotMap mTextureSlotMap;   //纹理槽信息（纹理+采样器描述）
    
    typedef std::unordered_map<std::string, float> FloatMap;
    FloatMap mFloatMapProps;     //浮点信息
    
    typedef std::unordered_map<std::string, mathutil::Vector4f> Vector4fMap;
    Vector4fMap mVectorMapProps;  //vector4
    
    typedef std::unordered_map<std::string, int> IntMap;
    IntMap mIntMapProps;      //字符串信息
    
    ShaderAssetPtr mShaderAsset = nullptr;
    
    std::string mName;
    
    GraphicsPipelinePtr mPSO = nullptr;
    
    // G-Buffer相关
    MaterialType mMaterialType = MaterialType::PBR;
    ShaderAssetPtr mGBufferShaderAsset = nullptr;
    GraphicsPipelinePtr mGBufferPSO = nullptr;

    mathutil::Vector4f mEmissiveFactor{1.0f, 1.0f, 1.0f, 1.0f};
    UniformBufferPtr mEmissiveUBO;

    // 半透明相关（前向 WBOIT 路径使用）
    AlphaMode mAlphaMode = AlphaMode::Opaque;
    float mOpacity = 1.0f;
    mathutil::Vector4f mBaseColorFactor = mathutil::Vector4f(1.0f, 1.0f, 1.0f, 1.0f);
    float mMetallicFactor = -1.0f;   // <0 表示使用 metallic 贴图
    float mRoughnessFactor = -1.0f;  // <0 表示使用 roughness 贴图
    Transmission mTransmission;
};

typedef std::shared_ptr<Material> MaterialPtr;

NS_RENDERSYSTEM_END

#endif /* GNXENGINE_MATERIAL_SDDFJGJ_INCLUDE */
