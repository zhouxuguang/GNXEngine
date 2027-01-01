#pragma once

#include "Runtime/RenderSystem/include/meshlet/MeshLetFile.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"

namespace MeshletLOD
{
using mathutil::Matrix4x4f;
using mathutil::Vector4f;
using RenderSystem::MeshletFileData;

// Shared layouts with MeshletDemo.shader. A replacement has exactly one source group
// even when its parent clusters are subsequently partitioned into different groups.
struct ClusterLinks
{
    uint32_t member;
    uint32_t generator;
};

struct Group
{
    Vector4f sphere;
    float error;
    uint32_t padding[3]{};
};

struct Instance
{
    Matrix4x4f world;
    float scale;
    float padding[3]{};
};

enum class ViewMode : uint32_t { Level, Cluster, Group, Error };
enum class Capture : uint32_t { Off, Counts, Selection };

struct Params
{
    uint32_t instanceCount = 1;
    uint32_t firstInstance = 0;
    uint32_t taskCount = 0; // one task per group part
    uint32_t maskWords = 0;
    ViewMode mode = ViewMode::Cluster;
    uint32_t frustumCull = 1;
    Capture capture = Capture::Off;
    uint32_t shaded = 1;
    float threshold = 1.0f;
    uint32_t groupsX = 0;
    uint32_t levelCount = 0;
    uint32_t padding = 0;

    uint32_t DispatchZ() const;
    size_t FeedbackWords(Capture type) const;
};
static_assert(sizeof(ClusterLinks) == 8 && sizeof(Group) == 32 && sizeof(Instance) == 80);
static_assert(sizeof(RenderSystem::MeshletGroupPart) == 20);
static_assert(sizeof(Params) == 48);

// Two counters per instance (clusters and triangles), then a global LOD histogram.
// Optional bitsets follow all counters, indexed by GLOBAL cluster ID.
struct Totals
{
    uint64_t clusters = 0;
    uint64_t triangles = 0;
    std::vector<uint32_t> levels;
};

Params MakeParams(const MeshletFileData& data);
Instance MakeInstance(const Matrix4x4f& world);

struct Camera
{
    Matrix4x4f view;
    Matrix4x4f projection;
    float width;
    float nearZ;
};

double ProjectError(const Vector4f& viewSphere, float error, double focalPixels, double nearZ);
bool PassesCut(double own, double parent, double threshold);
std::vector<uint32_t> Reference(const MeshletFileData& data, const Params& params,
                                std::span<const Instance> instances, const Camera& camera);
bool HasExactCoverage(const MeshletFileData& data, std::span<const uint32_t> mask);
} // namespace MeshletLOD
