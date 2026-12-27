//
//  Light.h
//  GNXEngine
//
//  Created by zhouxuguang on 2022/7/29.
//

#ifndef GNX_ENGINE_LIGHT_INCLUDE_HPP_FFGVFDGVKF
#define GNX_ENGINE_LIGHT_INCLUDE_HPP_FFGVFDGVKF

#include "RSDefine.h"
#include "Runtime/MathUtil/include/Vector3.h"
#include "SceneObject.h"
#include <algorithm>

NS_RENDERSYSTEM_BEGIN

using namespace mathutil;

//光源基类
class RENDERSYSTEM_API Light : public SceneObject
{
public:
    //光源类型
    enum LightType
    {
        PointLight = 0,
        SpotLight = 1,
        DirectionLight = 2
    };
    
    Light();
    
    explicit Light(const std::string &name);
     
    virtual ~Light();
    
    const Vector3f &getPosition(void) const;
    
    void setPosition(const Vector3f & position);
    
    const Vector3f & getColor() const;
    
    void setColor(const Vector3f & color);
    
    const Vector3f & getStrength() const;
    
    void setStrength(const Vector3f& strength);
    
    float getFalloffStart() const;
    
    void setFalloffStart(float falloffStart);
    
    float getFalloffEnd() const;
    
    void setFalloffEnd(float falloffEnd);
    
    const std::string& getName() const;
    
    virtual LightType getLightType() const = 0;

    // 是否投射阴影（当前仅方向光与聚光灯支持）；光源在阴影数组中的槽位，-1 表示无阴影
    bool getCastShadow() const { return mCastShadow; }
    void setCastShadow(bool castShadow) { mCastShadow = castShadow; }
    int getShadowSlot() const { return mShadowSlot; }
    void setShadowSlot(int slot) { mShadowSlot = slot; }
    float getShadowSoftness() const { return mShadowSoftness; }
    void setShadowSoftness(float softness) { mShadowSoftness = std::clamp(softness, 0.0f, 1.0f); }
    
private:
    Vector3f mPosition;
    Vector3f mColor;
    Vector3f mStrength;
    
    float mFalloffStart = 0.0f; // 线性衰减的起点
    float mFalloffEnd = 0.0f;   // 尚未设置有效半径时不参与局部光照和阴影
    
    std::string mName;
    bool mCastShadow = false;
    int mShadowSlot = -1;
    float mShadowSoftness = 1.0f; // 阴影混合权重，半影宽度由 PCSS 决定
};

//点光源
class RENDERSYSTEM_API PointLight : public Light
{
public:
    PointLight();
    
    explicit PointLight(const std::string &name);
    
    ~PointLight();
    
    LightType getLightType() const;
    
private:
};

//聚光灯
class RENDERSYSTEM_API SpotLight : public Light
{
public:
    SpotLight();
    
    explicit SpotLight(const std::string &name);
    
    ~SpotLight();
    
    float getSpotPower() const;
    
    void setSpotPower(float spotPower);

    // 投影聚光灯的外锥边界，同时用于光照衰减和阴影相机。
    float getShadowConeCos() const;
    
    const Vector3f& getDirection() const;
    
    void setDirection(const Vector3f& direction);
    
    LightType getLightType() const;
    
private:
    float mSpotPower = 1.0f;
    Vector3f mDirection;
};

//平行光
class RENDERSYSTEM_API DirectionLight : public Light
{
public:
    DirectionLight();
    
    explicit DirectionLight(const std::string &name);
    
    ~DirectionLight();
    
    const Vector3f& getDirection() const;
    
    void setDirection(const Vector3f& direction);
    
    LightType getLightType() const;
    
private:
    Vector3f mDirection;
};


NS_RENDERSYSTEM_END

#endif /* GNX_ENGINE_LIGHT_INCLUDE_HPP_FFGVFDGVKF */
