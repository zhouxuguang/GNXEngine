#pragma once

#include "Runtime/RenderSystem/include/meshlet/MeshLetFile.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"
#include <string>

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

    // The same conservative radius is used for projection, culling and the overlay.
    Vector4f WorldSphere(const Vector4f& sphere) const;
};

enum class ViewMode : uint32_t { Level, Cluster, Group, Error, BVH };
enum class Capture : uint32_t { Off, Counts, Selection };

enum TaskFlags : uint32_t { UseBVH = 1, GuardEmpty = 2 };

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
    uint32_t inspectedInstance = 0; // Relative to firstInstance, like the feedback mask.
    uint32_t highlightFirst = 0;
    uint32_t highlightCount = 0;
    uint32_t taskFlags = 0;
    uint32_t batchBase = 0;

    size_t FeedbackWords(Capture type) const;
};
static_assert(sizeof(ClusterLinks) == 8 && sizeof(Group) == 32 && sizeof(Instance) == 80);
static_assert(sizeof(RenderSystem::MeshletGroupPart) == 20);
static_assert(sizeof(Params) == 64 && offsetof(Params, highlightFirst) == 48 && offsetof(Params, batchBase) == 60);

// Commands cover consecutive ranges, with only the very last row allowed to have padding.
struct TaskGrid
{
    uint32_t width, batchSize;
    bool guardEmpty = false; // Single-row Metal grids that must explicitly retire an empty batch.
    uint32_t Batches(uint32_t capacity) const;
    uint32_t Tasks(uint32_t count, uint32_t batch) const;
    uint32_t Rows(uint32_t tasks) const;
};
TaskGrid MakeTaskGrid(uint32_t maxX, uint32_t maxY, uint32_t maxTotal);

struct CandidatePart
{
    uint32_t instanceIndex, groupPartIndex;
    auto operator<=>(const CandidatePart&) const = default;
};
static_assert(sizeof(CandidatePart) == 8);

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

// All variable inputs to traversal for a resident asset with fixed transforms.
struct CullView
{
    Camera camera{};
    uint32_t first = 0, count = 0, frustumCull = 0;
    float threshold = 0;

    CullView() = default;
    CullView(const Camera& c, const Params& p)
        : camera(c), first(p.firstInstance), count(p.instanceCount), frustumCull(p.frustumCull), threshold(p.threshold) {}
    bool operator==(const CullView& other) const;
};

double ProjectError(const Vector4f& viewSphere, float error, double focalPixels, double nearZ);
bool PassesCut(double own, double parent, double threshold);
std::vector<uint32_t> Reference(const MeshletFileData& data, const Params& params,
                                std::span<const Instance> instances, const Camera& camera);

// The file stores forward links only. Build the reverse links and depth lists once
// for inspection. A depth in the combined tree is independent of geometric LOD.
struct BVHLayout
{
    struct Entry
    {
        uint32_t parent = RenderSystem::MeshletHierarchyNode::kInvalidIndex;
        uint32_t lod = RenderSystem::MeshletHierarchyNode::kInvalidIndex;
        uint32_t depth = 0;
        double spherePadding = 0;
    };
    std::vector<Entry> nodes;
    std::vector<std::vector<uint32_t>> layers;
};

enum class VisitState { Skipped, Expanded, Leaf, ErrorCulled, FrustumCulled };
struct Visit
{
    VisitState state = VisitState::Skipped;
    uint32_t selected = 0; // Selected clusters in this subtree.
    double pixels = 0;
};

// Counts across all instances, including leaves that passed the coarse tests
// but whose individual clusters did not pass the final LOD cut.
struct TraversalStats
{
    uint64_t visitedNodes = 0;
    uint64_t errorCulled = 0;
    uint64_t frustumCulled = 0;
    uint64_t visitedLeaves = 0;
    uint64_t testedClusters = 0;
};

BVHLayout MakeBVHLayout(const MeshletFileData& data);
// Same counters, histogram and ID mask as Reference. Optional trace describes
// just the inspected instance and never alters which clusters are selected.
std::vector<uint32_t> TraverseBVH(const MeshletFileData& data, const BVHLayout& layout,
                                  const Params& params, std::span<const Instance> instances,
                                  const Camera& camera, std::vector<Visit>* trace = nullptr,
                                  TraversalStats* stats = nullptr, std::vector<CandidatePart>* candidates = nullptr);
// Empty on an exact match. Report IDs before counters so an incorrect cut
// can be located even when it also changes the number of selected clusters.
std::string SelectionDifference(const Params& params, std::span<const uint32_t> reference,
                                std::span<const uint32_t> actual);
bool HasExactCoverage(const MeshletFileData& data, std::span<const uint32_t> mask);
} // namespace MeshletLOD
