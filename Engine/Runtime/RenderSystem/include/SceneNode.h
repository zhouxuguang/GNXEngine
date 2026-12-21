//
//  SceneNode.h
//  GNXEngine
//
//  Created by zhouxuguang on 2022/7/29.
//

#ifndef GNX_ENGINE_SCENE_NODE_INCLUDE_H
#define GNX_ENGINE_SCENE_NODE_INCLUDE_H

#include "RSDefine.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include "Runtime/MathUtil/include/Vector3.h"
#include "Runtime/MathUtil/include/Quaternion.h"
#include "SceneObject.h"
#include "Component.h"
#include <type_traits>
#include <algorithm>
#include <optional>
#include <string>

NS_RENDERSYSTEM_BEGIN

using namespace mathutil;

//场景节点定义
class RENDERSYSTEM_API SceneNode
{
public:
    SceneNode();

    virtual ~SceneNode();

    // 禁用拷贝构造和拷贝赋值，避免浅拷贝导致双重释放
    SceneNode(const SceneNode&) = delete;
    SceneNode& operator=(const SceneNode&) = delete;

    // 禁用移动构造和移动赋值（SceneNode 不应被移动）
    SceneNode(SceneNode&&) = delete;
    SceneNode& operator=(SceneNode&&) = delete;

    // 获取节点名称
    const std::string& GetName() const { return mName; }

    // 设置节点名称
    void SetName(const std::string& name) { mName = name; }

    // 获取节点层级深度（根节点为0）
    int GetDepth() const;

    // 节点可见性
    bool IsVisible() const { return mIsVisible; }
    void SetVisible(bool visible) { mIsVisible = visible; }

    // 节点是否激活
    bool IsActive() const { return mIsActive; }
    void SetActive(bool active) { mIsActive = active; }

    // 获取父节点
    SceneNode* GetParent() const { return mParentNode; }

    // 查找子节点（仅直接子节点）
    SceneNode* FindChild(const std::string& name) const;

    // 递归查找所有子孙节点（包括子节点的子节点）
    SceneNode* FindChildRecursive(const std::string& name) const;

    // 获取所有子孙节点（递归）
    std::vector<SceneNode*> GetAllDescendants() const;

    // 移除子节点（不会删除节点，只是断开父子关系）
    void RemoveChild(SceneNode* child);

    // 销毁子节点（从场景树中删除并释放）
    void DestroyChild(SceneNode* child);

    virtual SceneNode *CreateChildSceneNode(const std::string &name,
                                             const Vector3f &translate = Vector3f(0, 0, 0),
                                             const Quaternionf &rotate = Quaternionf(1, 0, 0, 0),
                                             const Vector3f& scale = Vector3f(1, 1, 1));

    virtual SceneNode *CreateRendererNode(const std::string &name,
                                           const std::string& filePath,
                                    const Vector3f &translate = Vector3f(0, 0, 0),
                                    const Quaternionf &rotate = Quaternionf(1, 0, 0, 0),
                                           const Vector3f &scale = Vector3f(1, 1, 1));

    void AddSceneNode(SceneNode *pNode,
               const Vector3f &translate = Vector3f(0, 0, 0),
               const Quaternionf &rotate = Quaternionf(1, 0, 0, 0),
                      const Vector3f &scale = Vector3f(1, 1, 1));

    virtual void AttachObject(SceneObject *obj);

    virtual void DetachAllObjects(void);

    virtual void DetachObject(SceneObject *obj);

    virtual SceneObject *DetachObject(uint32_t index);

    const std::vector<SceneObject*>& GetAllAttachedObjects() const;
    
    int GetComponentCount() const  { return (int)mComponents.size(); }
    Component* GetComponentPtrAtIndex(int i) const;
    
    // 根据组件的类型进行查询组件
    template<class T>
    T* QueryComponentT() const
    {
        ComponentType typeID = GetComponentTypeID<T>();
        auto it = mComponentMap.find(typeID);
        if (it != mComponentMap.end())
        {
            return (T*)it->second;
        }
        
        return nullptr;
    }
    
    // 增加组件
    template<typename T, typename... Args>
    T* AddComponent(Args&&... args)
    {
        static_assert(std::is_base_of<Component, T>::value, "T must derive from Component");

        ComponentType typeID = GetComponentTypeID<T>();

        // 检查组件是否存在
        auto it = mComponentMap.find(typeID);
        if (it != mComponentMap.end())
        {
            return (T*)it->second;
        }

        // Create new component
        auto component = std::make_unique<T>(std::forward<Args>(args)...);
        component->SetSceneNode(this);
        T* componentPtr = component.get();
        mComponentMap[typeID] = componentPtr;
        mComponents.push_back(std::move(component));
        return componentPtr;
    }

    // 移除组件（不删除，只是从列表中移除）
    template<typename T>
    bool RemoveComponent(Component* component)
    {
        ComponentType typeID = GetComponentTypeID<T>();
        auto it = mComponentMap.find(typeID);
        if (it != mComponentMap.end())
        {
            Component* componentPtr = it->second;
            mComponentMap.erase(it);

            for (auto compIt = mComponents.begin(); compIt != mComponents.end(); ++compIt)
            {
                if (compIt->get() == componentPtr) 
                {
                    mComponents.erase(compIt);
                    return true;
                }
            }
        }
        return false;
    }

    virtual void Update(float deltaTime);
    
    // 获得所有的子节点列表
    const std::vector<SceneNode*>& GetAllNodes() const;

    // 标记世界变换需要重新计算
    void MarkWorldTransformDirty();

    // 获取世界变换（带缓存）
    mathutil::Matrix4x4f GetWorldTransform() const;

    // Preserve an imported affine transform without decomposing it into TRS.
    void SetLocalTransformMatrix(const mathutil::Matrix4x4f& matrix);

    // 获取缓存的模型 UBO（如果不存在则创建）
    UniformBufferPtr GetOrCreateModelUBO(RenderDevicePtr renderDevice);

    // 标记模型 UBO 需要更新
    void MarkModelUBODirty();

private:
    std::string mName;                      //节点名称
    std::vector<SceneNode*> mChildNodes;    //孩子节点
    SceneNode* mParentNode = nullptr;       //父亲节点
    std::vector<SceneObject*> mAttachedObjects;   //该节点关联的物体

    bool mIsVisible = true;           //节点可见性
    bool mIsActive = true;            //节点是否激活
    std::optional<mathutil::Matrix4x4f> mLocalTransformMatrix;
    mutable bool mWorldTransformDirty = true;  //世界变换是否需要重新计算
    mutable mathutil::Matrix4x4f mCachedWorldMatrix;  //缓存的世界变换矩阵

    mutable UniformBufferPtr mCachedModelUBO;    //缓存的模型 UniformBuffer
    mutable bool mModelUBODirty = true;         //模型 UBO 是否需要更新

    std::vector<std::unique_ptr<Component>> mComponents;              //组件列表
    std::unordered_map<ComponentType, Component*> mComponentMap;  //组件类型 → 组件指针
};


NS_RENDERSYSTEM_END

#endif /* GNX_ENGINE_SCENE_NODE_INCLUDE_H */
