//
//  GNXEngineVariables.hlsl
//  GNXEngine
//
//  Created by zhouxuguang on 2022/7/31.
//

#ifndef GNX_ENGINE_VARIABLES_SGMDSFG
#define GNX_ENGINE_VARIABLES_SGMDSFG

//每一帧的结构
// cbuffer cbPerFrame : register(b0)
// {
    
// }

// 每一个相机的参数
cbuffer cbPerCamera
{
    float4x4 MATRIX_P;           //投影矩阵
    float4x4 MATRIX_INV_P;       //投影矩阵的逆矩阵
    float4x4 MATRIX_V;           //视图矩阵
    float4x4 MATRIX_INV_V;       //视图矩阵的逆矩阵
    float4x4 MATRIX_VP;          //视图投影矩阵
    float4x4 MATRIX_INV_VP;
    float4x4 MATRIX_PrevVP;      //上一帧的视图投影矩阵（用于Motion Vector）
    float4x4 MATRIX_PrevInvVP;   //上一帧的逆视图投影矩阵（用于重投影）

    // 相机世界坐标位置
    float3 _WorldSpaceCameraPos;

    // x = 1 or -1 (-1 if projection is flipped)
    // y = near plane
    // z = far plane
    // w = 1/far plane
    float4 _ProjectionParams;

    // x = width
    // y = height
    // z = 1 + 1.0/width
    // w = 1 + 1.0/height
    float4 _ScreenParams;

    // Values used to linearize the Z buffer (http://www.humus.name/temp/Linearize%20depth.txt)
    // x = 1-far/near
    // y = far/near
    // z = x/far
    // w = y/far
    // or in case of a reversed depth buffer (UNITY_REVERSED_Z is 1)
    // x = -1+far/near
    // y = 1
    // z = x/far
    // w = 1/far
    float4 _ZBufferParams;

    // 视锥体的6个平面
    float4 frustumPlanes[6];

    // 不包含 TAA 子像素抖动的视图投影矩阵（重投影/运动矢量必须剔除抖动，
    // 否则静态画面会跟随抖动序列漂移/抖动；追加在末尾以保持既有 cbuffer 偏移不变）
    float4x4 MATRIX_NoJitterVP;      // 当前帧未抖动 VP
    float4x4 MATRIX_PrevNoJitterVP;  // 上一帧未抖动 VP
    float4x4 MATRIX_NoJitterP;       // 当前帧未抖动投影矩阵（VT feedback 页面选择用）
}

//每一个物体的结构
cbuffer cbPerObject
{
    float4x4 MATRIX_M;
    float4x4 MATRIX_M_INV;
    float4x4 MATRIX_Normal;
}

//灯光的信息
cbuffer cbLighting
{
    float4 _WorldSpaceLightPos;     //方向光: (world space direction, _WorldSpaceLightPos0.w = 0). Other lights: (world space position, _WorldSpaceLightPos0.w = 1).
    float4 _Strength;                // 光的强度 (xyz=strength, w=unused)
    float4 _LightColor;             // 光的颜色
    float _FalloffStart; // point/spot light only
    float _FalloffEnd;   // point/spot light only
    float _SpotPower;    // spot light only
}

cbuffer cbSkinned
{
    float4x4 pose[120];
    //float4x4 invBindPose[40];
};

#endif

