//
//  Light.cpp
//  GNXEngine
//
//  Created by zhouxuguang on 2022/7/29.
//

#include "Light.h"
#include <cmath>

NS_RENDERSYSTEM_BEGIN

Light::Light()
{
}

Light::Light(const std::string& name)
{
    mName = name;
}

Light::~Light()
{
    //
}

const Vector3f & Light::getPosition(void) const
{
    return mPosition;
}

void Light::setPosition(const Vector3f & position)
{
    mPosition = position;
}

const Vector3f & Light::getColor() const
{
    return mColor;
}

void Light::setColor(const Vector3f & color)
{
    mColor = color;
}

const Vector3f & Light::getStrength() const
{
    return mStrength;
}

void Light::setStrength(const Vector3f& strength)
{
    mStrength = strength;
}

float Light::getFalloffStart() const
{
    return mFalloffStart;
}

void Light::setFalloffStart(float falloffStart)
{
    mFalloffStart = falloffStart;
}

float Light::getFalloffEnd() const
{
    return mFalloffEnd;
}

void Light::setFalloffEnd(float falloffEnd)
{
    mFalloffEnd = falloffEnd;
}

const std::string& Light::getName() const
{
    return mName;
}

///

PointLight::PointLight()
{
}

PointLight::PointLight(const std::string &name) : Light(name)
{
}

PointLight::~PointLight()
{
}

Light::LightType PointLight::getLightType() const
{
    return LightType::PointLight;
}

///

SpotLight::SpotLight()
{
    //
}

SpotLight::SpotLight(const std::string &name) : Light(name)
{
    //
}

SpotLight::~SpotLight()
{
}

float SpotLight::getSpotPower() const
{
    return mSpotPower;
}

void SpotLight::setSpotPower(float spotPower)
{
    mSpotPower = spotPower;
}

float SpotLight::getShadowConeCos() const
{
    // 光强降到轴心的 1% 时截断。宽光束限制在 70° 半角，避免透视投影接近 180°。
    constexpr float cos70 = 0.34202014f;
    return std::clamp(std::pow(0.01f, 1.0f / std::max(1.0f, mSpotPower)), cos70, 0.99999f);
}

const Vector3f& SpotLight::getDirection() const
{
    return mDirection;
}

void SpotLight::setDirection(const Vector3f& direction)
{
    mDirection = direction;
}

Light::LightType SpotLight::getLightType() const
{
    return LightType::SpotLight;
}

///

DirectionLight::DirectionLight()
{
}

DirectionLight::DirectionLight(const std::string &name) : Light(name)
{
    //
}

DirectionLight::~DirectionLight()
{
}

const Vector3f& DirectionLight::getDirection() const
{
    return mDirection;
}

void DirectionLight::setDirection(const Vector3f& direction)
{
    mDirection = direction;
}

Light::LightType DirectionLight::getLightType() const
{
    return LightType::DirectionLight;
}

NS_RENDERSYSTEM_END
