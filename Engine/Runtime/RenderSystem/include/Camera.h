//
//  Camera.h
//  GNXEngine
//
//  Created by zhouxuguang on 2021/5/29.
//

#ifndef GNXENGINE_RENDERSYSYTEM_CAMERA_INCLUDE_H
#define GNXENGINE_RENDERSYSYTEM_CAMERA_INCLUDE_H


#include "RSDefine.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"
#include "Runtime/MathUtil/include/Vector3.h"
#include "Runtime/MathUtil/include/Vector2.h"
#include "Runtime/RenderCore/include/RenderDefine.h"
#include "SceneObject.h"
#include "Runtime/MathUtil/include/Ray.h"

USING_NS_MATHUTIL
USING_NS_RENDERCORE

NS_RENDERSYSTEM_BEGIN

class RENDERSYSTEM_API Camera : public SceneObject
{
public:
    Camera(RenderDeviceType renderType, const std::string& name);
    
    virtual ~Camera();
    
    std::string GetName() const;
    
    //摆放相机
    void LookAt(const Vector3f& position, const Vector3f& target, const Vector3f& up);
    
    //设置投影矩阵的参数
    void SetLens(float fovY, uint32_t width, uint32_t height, float zNear, float zFar);
    
    void SetPosition(float x, float y, float z);
    
    void SetPosition(const Vector3f& position);
    
    //获得相机的世界坐标位置
    virtual Vector3f GetPosition() const;
    
    //获得视线方向，单位化的
    virtual Vector3f GetViewDirection() const;
    
    //获得视图矩阵
    virtual Matrix4x4f GetViewMatrix() const;
    
    //获得投影矩阵（包含 TAA 子像素抖动）
    Matrix4x4f GetProjectionMatrix() const;

    // 获得不含抖动的投影矩阵（用于视锥剔除等不应对齐到抖动采样点的计算）
    Matrix4x4f GetUnjitteredProjectionMatrix() const;

    // 设置/清除投影矩阵的 NDC 空间子像素抖动（由 TAA 每帧驱动）
    void SetProjectionJitter(float ndcX, float ndcY);
    void ClearProjectionJitter();
    bool HasProjectionJitter() const { return mProjectionJitterX != 0.0f || mProjectionJitterY != 0.0f; }
    
    void SetNearClipDistance(float nearClipDistance);
    
    float GetNearZ() const;
    
    void SetFarClipDistance(float farClipDistance);
    
    float GetFarZ() const;
    
    float GetFOV() const;
    
    float GetAspect() const;
    
    Vector3f GetTarget() const;
    
    // 获得渲染视口的大小
    Vector2i GetViewSize() const;
    
    // 根据屏幕坐标产生射线
    Rayf GenerateRay(float screenX, float screenY) const;
    
protected:
    bool mViewDirty = true;
    Matrix4x4f mProjection;
    Matrix4x4f mView;
    Matrix4x4f mAdjust;    //调整矩阵，将OpenGL的投影矩阵适配道各个后端图形API
    
    //相机相对于世界坐标的位置和朝向
    Vector3f mPosition;
    Vector3f mRight;
    Vector3f mUp;
    Vector3f mLook;
    
    //缓存视锥体信息
    float mNearZ = 0.0f;
    float mFarZ = 0.0f;
    float mAspect = 0.0f;
    float mFov = 0.0f;
    
    uint32_t mWidth = 0;
    uint32_t mHeight = 0;

    // TAA 子像素抖动（NDC 偏移，叠加在投影矩阵上）
    float mProjectionJitterX = 0.0f;
    float mProjectionJitterY = 0.0f;
    
    RenderDeviceType mRenderDeviceType;
    std::string mName;
    
    void UpdateViewMatrix();
};

typedef std::shared_ptr<Camera> CameraPtr;

NS_RENDERSYSTEM_END

#endif /* GNXENGINE_RENDERSYSYTEM_CAMERA_INCLUDE_H */
