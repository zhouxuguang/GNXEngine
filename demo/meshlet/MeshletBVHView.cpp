#include "MeshletFrameWork.h"
#include "Runtime/RenderSystem/include/SceneManager.h"
#include <imgui.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace
{
using Node = RenderSystem::MeshletHierarchyNode;
using MeshletLOD::VisitState;
using mathutil::Vector4f;
using mathutil::Matrix4x4f;
constexpr uint32_t Invalid = Node::kInvalidIndex;
// Keep the background draw list below the 16-bit ImDrawIdx limit even with
// anti-aliased edges, a second stroke and the selected LOD sphere.
constexpr size_t BoxesPerPage = 24;
constexpr ImU32 Gold = IM_COL32(255, 192, 72, 255);
constexpr ImU32 Cyan = IM_COL32(84, 189, 255, 255);
constexpr ImU32 Mint = IM_COL32(67, 235, 175, 255);
constexpr ImU32 Coral = IM_COL32(255, 108, 103, 255);
constexpr ImU32 Violet = IM_COL32(188, 147, 255, 255);
constexpr ImU32 Muted = IM_COL32(173, 185, 201, 255);

struct Legend
{
    ImU32 color;
    const char* label;
};
constexpr Legend States[] = {{Muted, "未访问"}, {Cyan, "已展开"}, {Mint, "访问叶节点"},
                             {Coral, "误差剔除"}, {Violet, "视锥剔除"}};

// One column per tree depth. Height gives the relative node count, stacked
// colours show how far this frame's traversal reached within that layer.
int DepthChart(const MeshletLOD::BVHLayout& layout, const std::vector<MeshletLOD::Visit>& trace, int current)
{
    const auto origin = ImGui::GetCursorScreenPos();
    const float em = ImGui::GetFontSize();
    const float width = ImGui::GetContentRegionAvail().x;
    const float step = width / float(layout.layers.size());
    const auto& layers = layout.layers;
    const size_t largest = std::max_element(layers.begin(), layers.end(),
        [](const auto& a, const auto& b) { return a.size() < b.size(); })->size();
    const float base = origin.y + em * 2.2f;
    const bool clicked = ImGui::InvisibleButton("##depthChart", {width, em * 3.5f});
    const bool hovered = ImGui::IsItemHovered();
    if (hovered)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    const float mouseX = ImGui::GetIO().MousePos.x;
    auto* draw = ImGui::GetWindowDrawList();
    for (int i = 0; i < int(layers.size()); ++i)
    {
        const float x = origin.x + i * step;
        const bool hover = hovered && mouseX >= x && mouseX < x + step;
        const auto& layer = layers[i];
        if (hover)
        {
            ImGui::SetTooltip("深度 %d    %zu 节点", i, layer.size());
            if (clicked)
                current = i;
        }
        const float inset = std::min(2.f, step * 0.15f);
        draw->AddRectFilled({x + inset, origin.y}, {x + step - inset, base + em * 1.2f},
                            hover || current == i ? IM_COL32(45, 81, 117, 255) : IM_COL32(26, 36, 51, 255), 2);
        std::array<uint32_t, std::size(States)> counts{};
        for (uint32_t id : layer)
            ++counts[int(trace[id].state)];
        const float unit = 2.1f * em / float(largest);
        float y = base;
        for (int k = 0; k < int(counts.size()); ++k)
        {
            if (!counts[k])
                continue;
            const float next = y - std::max(1.f, counts[k] * unit);
            draw->AddRectFilled({x + inset, next}, {x + step - inset, y}, States[k].color);
            y = next;
        }
        char text[12];
        std::snprintf(text, sizeof(text), "%d", i);
        const float tw = ImGui::CalcTextSize(text).x;
        if (tw < step - inset)
            draw->AddText({x + (step - tw) / 2, base + 1}, current == i ? IM_COL32_WHITE : Muted, text);
    }
    return clicked && hovered ? current : -1;
}

struct Edge
{
    ImVec2 a, b;
};

// Clip the segment in homogeneous space before dividing by w. In particular,
// a box crossing the eye or the reverse-Z near plane must not flip on screen.
bool ProjectEdge(const Vector4f& a, const Vector4f& b, ImVec2 screen, Edge& out)
{
    double lo = 0, hi = 1;
    auto clip = [&](double x, double y) {
        if (x < 0 && y < 0)
            return false;
        if (x < 0)
            lo = std::max(lo, x / (x - y));
        else if (y < 0)
            hi = std::min(hi, x / (x - y));
        return lo <= hi;
    };
    if (!clip(a.z, b.z) || !clip(a.w - a.z, b.w - b.z) ||
        !clip(a.w + a.x, b.w + b.x) || !clip(a.w - a.x, b.w - b.x) ||
        !clip(a.w + a.y, b.w + b.y) || !clip(a.w - a.y, b.w - b.y))
        return false;
    auto point = [&](double t, ImVec2& p) {
        const double w = (1 - t) * a.w + t * b.w;
        if (!(w > 0))
            return false;
        p.x = float((1 + ((1 - t) * a.x + t * b.x) / w) * screen.x * 0.5);
        p.y = float((1 - ((1 - t) * a.y + t * b.y) / w) * screen.y * 0.5);
        return std::isfinite(p.x) && std::isfinite(p.y);
    };
    return point(lo, out.a) && point(hi, out.b);
}

struct Box
{
    uint32_t id;
    std::array<Edge, 12> edges;
    int count = 0;
};

Box ProjectBox(const Node& node, uint32_t id, const Matrix4x4f& clip, ImVec2 screen)
{
    Box box{id};
    Vector4f corners[8];
    for (int i = 0; i < 8; ++i)
    {
        const auto& c = node.boundsCenter;
        const auto& e = node.boundsExtent;
        corners[i] = clip * Vector4f(c[0] + (i & 1 ? e[0] : -e[0]),
                                     c[1] + (i & 2 ? e[1] : -e[1]),
                                     c[2] + (i & 4 ? e[2] : -e[2]), 1);
        for (int bit : {1, 2, 4})
            if ((i & bit) && ProjectEdge(corners[i ^ bit], corners[i], screen, box.edges[box.count]))
                ++box.count;
    }
    return box;
}

float DistanceSquared(ImVec2 p, const Edge& line)
{
    const float x = line.b.x - line.a.x, y = line.b.y - line.a.y;
    const float u = p.x - line.a.x, v = p.y - line.a.y;
    const float t = std::clamp((x * u + y * v) / std::max(x * x + y * y, 1.e-8f), 0.f, 1.f);
    return (u - t * x) * (u - t * x) + (v - t * y) * (v - t * y);
}

void DrawSphere(ImDrawList& draw, const Vector4f& sphere, const Matrix4x4f& viewProjection, ImVec2 screen)
{
    for (int axis = 0; axis < 3; ++axis)
    {
        Vector4f previous;
        for (int j = 0; j <= 64; ++j)
        {
            const float angle = j * (6.283185307f / 64.f);
            float p[3] = {sphere.x, sphere.y, sphere.z};
            p[axis] += sphere.w * std::cos(angle);
            p[(axis + 1) % 3] += sphere.w * std::sin(angle);
            const Vector4f next = viewProjection * Vector4f(p[0], p[1], p[2], 1);
            Edge edge;
            if (j && ProjectEdge(previous, next, screen, edge))
                draw.AddLine(edge.a, edge.b, IM_COL32(255, 231, 163, 180), 1.25f);
            previous = next;
        }
    }
}
} // namespace

MeshletLOD::Camera MeshletFrameWork::CurrentCamera() const
{
    const auto camera = RenderSystem::SceneManager::GetInstance()->GetCamera("MainCamera");
    return {camera->GetViewMatrix(), camera->GetUnjitteredProjectionMatrix(),
            float(camera->GetViewSize().x), camera->GetNearZ()};
}

const MeshletLOD::BVHLayout& MeshletFrameWork::GetBVHLayout()
{
    if (mBVH.layout.nodes.empty())
        mBVH.layout = MeshletLOD::MakeBVHLayout(mData);
    return mBVH.layout;
}

void MeshletFrameWork::DrawBVHBoxes(std::span<const uint32_t> indices, const Matrix4x4f& viewProjection,
                                    const MeshletLOD::Instance& instance)
{
    auto& v = mBVH;
    const auto& nodes = mData.hierarchy.nodes;
    const auto clip = viewProjection * instance.world;
    const auto& io = ImGui::GetIO();
    auto& draw = *ImGui::GetBackgroundDrawList();
    const bool picking = !mOptions.validate && !io.WantCaptureMouse &&
                         !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow);
    uint32_t hover = Invalid;
    float best = 36; // Six logical pixels around an edge.
    std::vector<Box> boxes;
    boxes.reserve(indices.size());
    for (uint32_t id : indices)
    {
        if (v.onlySelected && v.selected != Invalid && id != v.selected)
            continue;
        auto box = ProjectBox(nodes[id], id, clip, io.DisplaySize);
        if (!box.count)
            continue;
        boxes.push_back(box);
        if (picking)
            for (int j = 0; j < box.count; ++j)
            {
                const float d = DistanceSquared(io.MousePos, box.edges[j]);
                if (d < best)
                {
                    hover = id;
                    best = d;
                }
            }
    }
    v.drawnBoxes = uint32_t(boxes.size());
    if (hover != Invalid)
    {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::SetTooltip("节点 #%u   %s    %u 簇", hover, States[int(v.trace[hover].state)].label,
                          v.trace[hover].selected);
        if (ImGui::IsMouseReleased(0) && !io.MouseDownOwned[0] && io.MouseDragMaxDistanceSqr[0] < 25)
            v.selected = hover;
    }
    if (v.showSphere && v.selected != Invalid)
        DrawSphere(draw, instance.WorldSphere(Vector4f(nodes[v.selected].lodSphereBounds)), viewProjection, io.DisplaySize);

    const bool allSkipped = std::all_of(boxes.begin(), boxes.end(), [&](const Box& box) {
        return v.trace[box.id].state == VisitState::Skipped;
    });
    // Draw the focus last and give its edges a dark keyline on bright geometry.
    for (int pass = 0; pass < 2; ++pass)
        for (const Box& box : boxes)
        {
            const bool selected = box.id == v.selected;
            if (selected != (pass == 1))
                continue;
            const auto state = v.trace[box.id].state;
            const bool hot = box.id == hover;
            const int alpha = v.selected != Invalid ? 95 : allSkipped ? 180 :
                              state == VisitState::Skipped ? 75 : boxes.size() > 16 ? 135 : 205;
            const auto color = selected ? Gold : hot ? IM_COL32_WHITE :
                (States[int(state)].color & ~IM_COL32_A_MASK) | (ImU32(alpha) << IM_COL32_A_SHIFT);
            auto anchor = box.edges[0].a;
            for (int i = 0; i < box.count; ++i)
            {
                const auto& edge = box.edges[i];
                if (selected || hot)
                    draw.AddLine(edge.a, edge.b, IM_COL32(9, 15, 24, 215), 4.0f);
                draw.AddLine(edge.a, edge.b, color, selected || hot ? 2.6f : 1.55f);
                for (auto p : {edge.a, edge.b})
                    if (p.y < anchor.y)
                        anchor = p;
            }
            if (selected)
            {
                char label[32];
                std::snprintf(label, sizeof(label), "#%u", box.id);
                const auto size = ImGui::CalcTextSize(label);
                const float x = std::clamp(anchor.x - size.x / 2, 6.f, std::max(6.f, io.DisplaySize.x - size.x - 6));
                const float y = std::max(5.f, anchor.y - size.y - 7);
                draw.AddRectFilled({x - 5, y - 3}, {x + size.x + 5, y + size.y + 3}, Gold, 3);
                draw.AddText({x, y}, IM_COL32(19, 23, 32, 255), label);
            }
        }
}

void MeshletFrameWork::DrawBVHView()
{
    auto& v = mBVH;
    const auto& tree = mData.hierarchy;
    const auto& layout = GetBVHLayout();
    const int last = int(layout.layers.size()) - 1;
    v.depth = std::min(v.depth, last);
    auto focus = [&](uint32_t id) {
        v.selected = id;
        v.filter = BVHView::Depth;
        v.depth = int(layout.nodes[id].depth);
        const auto& layer = layout.layers[v.depth];
        v.page = int((std::find(layer.begin(), layer.end(), id) - layer.begin()) / BoxesPerPage);
    };

    const float em = ImGui::GetFontSize();
    const auto screen = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos({screen.x - em, em}, ImGuiCond_FirstUseEver, {1, 0});
    ImGui::SetNextWindowSize({20 * em, 0}, ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints({0, 0}, {screen.x, std::max(4 * em, screen.y - 2 * em)});
    ImGui::SetNextWindowBgAlpha(0.95f);
    auto flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings;
    if (mOptions.validate)
        flags |= ImGuiWindowFlags_NoInputs;
    const bool open = ImGui::Begin("BVH  /  层级检查", nullptr, flags);
    if (open)
    {
        ImGui::Text("%zu 节点    %zu 叶节点    %d 层", tree.nodes.size(), mData.groupParts.size(), last + 1);
        if (!mSingle)
            ImGui::SliderInt("检查实例", &v.instance, 0, int(GridInstances - 1), "%d", ImGuiSliderFlags_AlwaysClamp);
        const auto previous = v.filter;
        if (ImGui::RadioButton("按深度", v.filter == BVHView::Depth))
            v.filter = BVHView::Depth;
        ImGui::SameLine();
        if (ImGui::RadioButton("遍历终点", v.filter == BVHView::Frontier))
            v.filter = BVHView::Frontier;
        ImGui::SameLine();
        if (ImGui::RadioButton("命中叶节点", v.filter == BVHView::Hits))
            v.filter = BVHView::Hits;
        ImGui::BeginDisabled(v.filter != BVHView::Depth || !last);
        const bool changed = ImGui::SliderInt("树深度", &v.depth, 0, last, "%d", ImGuiSliderFlags_AlwaysClamp);
        ImGui::EndDisabled();
        if (changed || previous != v.filter)
        {
            v.selected = Invalid;
            v.page = 0;
            v.onlySelected = false;
        }
    }

    // Collect a single instance every interactive frame. An explicit validation
    // separately compares all instances against both independent selection paths.
    const auto camera = CurrentCamera();
    mParams.inspectedInstance = mSingle ? 0 : uint32_t(v.instance);
    auto p = mParams;
    p.firstInstance += p.inspectedInstance;
    p.instanceCount = 1;
    p.inspectedInstance = 0;
    MeshletLOD::TraverseBVH(mData, layout, p, mInstances, camera, &v.trace);
    std::array<uint32_t, std::size(States)> counts{};
    v.filtered.clear();
    uint32_t bestLeaf = Invalid;
    for (uint32_t i = 0; i < v.trace.size(); ++i)
    {
        const auto state = v.trace[i].state;
        ++counts[int(state)];
        if ((v.filter == BVHView::Frontier && state != VisitState::Skipped && state != VisitState::Expanded) ||
            (v.filter == BVHView::Hits && state == VisitState::Leaf && v.trace[i].selected))
            v.filtered.push_back(i);
        if (v.selectVisibleLeaf && state == VisitState::Leaf && v.trace[i].selected &&
            (bestLeaf == Invalid || v.trace[i].selected > v.trace[bestLeaf].selected))
            bestLeaf = i;
    }
    if (v.selectVisibleLeaf && bestLeaf != Invalid)
        focus(bestLeaf);
    v.selectVisibleLeaf = false;
    if (open)
    {
        const int clicked = DepthChart(layout, v.trace, v.filter == BVHView::Depth ? v.depth : -1);
        if (clicked >= 0)
        {
            v.depth = clicked;
            v.filter = BVHView::Depth;
            v.page = 0;
            v.selected = Invalid;
            v.onlySelected = false;
        }
        ImGui::SeparatorText("CPU 遍历");
        for (auto state : {VisitState::Expanded, VisitState::Leaf, VisitState::ErrorCulled,
                           VisitState::FrustumCulled, VisitState::Skipped})
        {
            const auto& item = States[int(state)];
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(item.color), "%s  %u", item.label, counts[int(state)]);
            if (state != VisitState::Leaf && state != VisitState::FrustumCulled)
                ImGui::SameLine(10 * em);
        }
        ImGui::Text("选中簇  %u", v.trace[tree.rootIndex].selected);
        ImGui::SeparatorText("节点定位");
        if (ImGui::Button("总根"))
            focus(tree.rootIndex);
        ImGui::SameLine();
        ImGui::BeginDisabled(v.selected == Invalid || v.selected == tree.rootIndex);
        if (ImGui::Button("父节点"))
            focus(layout.nodes[v.selected].parent);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##lodRoot", "跳到 LOD 根"))
        {
            for (uint32_t lod = 0; lod < tree.lodRoots.size(); ++lod)
            {
                char label[48];
                std::snprintf(label, sizeof(label), "LOD %u   #%u", lod, tree.lodRoots[lod]);
                if (ImGui::Selectable(label, v.selected == tree.lodRoots[lod]))
                    focus(tree.lodRoots[lod]);
            }
            ImGui::EndCombo();
        }
        if (v.selected != Invalid && !tree.nodes[v.selected].IsLeaf())
        {
            ImGui::TextDisabled("子节点");
            for (uint32_t child : tree.nodes[v.selected].childNodeIndices)
            {
                if (child == Invalid)
                    break;
                ImGui::SameLine();
                char label[20];
                std::snprintf(label, sizeof(label), "#%u", child);
                if (ImGui::SmallButton(label))
                    focus(child);
            }
        }
    }

    const auto& visible = v.filter == BVHView::Depth ? layout.layers[v.depth] : v.filtered;
    const int lastPage = visible.empty() ? 0 : int((visible.size() - 1) / BoxesPerPage);
    v.page = std::min(v.page, lastPage);
    if (open && lastPage)
    {
        int page = v.page + 1;
        char format[32];
        std::snprintf(format, sizeof(format), "%%d / %d", lastPage + 1);
        if (ImGui::SliderInt("显示批次", &page, 1, lastPage + 1, format, ImGuiSliderFlags_AlwaysClamp))
            v.page = page - 1;
    }
    const auto batch = std::span(visible).subspan(size_t(v.page) * BoxesPerPage);
    const auto ids = batch.first(std::min(BoxesPerPage, batch.size()));
    if (v.selected != Invalid && std::find(ids.begin(), ids.end(), v.selected) == ids.end())
    {
        v.selected = Invalid;
        v.onlySelected = false;
    }
    if (open)
    {
        char label[80];
        if (v.selected == Invalid)
            std::snprintf(label, sizeof(label), "点击框线或选择节点  (%zu)", visible.size());
        else
            std::snprintf(label, sizeof(label), "#%u    深度 %u    %s", v.selected, layout.nodes[v.selected].depth,
                          tree.nodes[v.selected].IsLeaf() ? "叶节点" : "内部节点");
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##node", label))
        {
            if (ImGui::Selectable("全部显示", v.selected == Invalid))
            {
                v.selected = Invalid;
                v.onlySelected = false;
            }
            for (uint32_t id : ids)
            {
                std::snprintf(label, sizeof(label), "#%u    %s    %u 簇", id,
                              States[int(v.trace[id].state)].label, v.trace[id].selected);
                if (ImGui::Selectable(label, v.selected == id))
                    v.selected = id;
            }
            ImGui::EndCombo();
        }
        ImGui::BeginDisabled(v.selected == Invalid);
        ImGui::Checkbox("仅看选中", &v.onlySelected);
        ImGui::SameLine();
        ImGui::Checkbox("LOD 球", &v.showSphere);
        ImGui::EndDisabled();
    }
    const auto& instance = mInstances[p.firstInstance];
    DrawBVHBoxes(ids, camera.projection * camera.view, instance);
    mParams.highlightCount = 0;
    if (open)
        ImGui::TextDisabled("屏幕内 %u 框    本批 %zu / %zu", v.drawnBoxes, ids.size(), visible.size());
    if (v.selected != Invalid)
    {
        const auto& node = tree.nodes[v.selected];
        const auto& visit = v.trace[v.selected];
        if (open)
        {
            ImGui::Separator();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(Gold), "#%u", v.selected);
            ImGui::SameLine();
            const auto& state = States[int(visit.state)];
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(state.color), "%s", state.label);
            ImGui::SameLine();
            ImGui::Text("选中 %u 簇", visit.selected);
            if (visit.state != VisitState::Skipped)
                ImGui::Text("投影误差  %.3g px", visit.pixels);
            ImGui::Text("最大父级误差  %.4g", node.maxParentLodError);
            ImGui::Text("LOD 球半径  %.4g", node.lodSphereBounds[3] * instance.scale);
        }
        if (node.IsLeaf())
        {
            const auto& part = mData.groupParts[node.groupPartIndex];
            mParams.highlightFirst = part.firstMeshlet;
            mParams.highlightCount = part.meshletCount;
            if (open)
            {
                ImGui::Text("LOD %u    组 %u    切片 %u", part.lodLevel, part.groupIndex, node.groupPartIndex);
                ImGui::Text("逻辑页 %u    页内偏移 %u", part.pageIndex, node.pageClusterOffset);
                ImGui::Text("请求页 [%u, %u]", node.requestPageBegin, node.requestPageBegin + node.requestPageCount - 1);
                ImGui::Text("簇 [%u, %u]    共 %u 个", part.firstMeshlet, part.firstMeshlet + part.meshletCount - 1,
                            part.meshletCount);
            }
        }
        else if (open && layout.nodes[v.selected].lod != Invalid)
            ImGui::Text("所属层级  LOD %u", layout.nodes[v.selected].lod);
    }
    ImGui::End();
}
