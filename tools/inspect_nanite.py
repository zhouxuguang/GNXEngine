"""Read the Mitsuba demo files and replay the four BVH passes. See doc/Nanite.md."""

import argparse
from collections import Counter
from dataclasses import dataclass
import json
from math import isfinite, sqrt
from pathlib import Path
import struct


def check(condition, message):
    if not condition:
        raise ValueError(message)


def uint(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


@dataclass
class Cluster:
    base: int
    index_offset: int
    index_count: int
    sphere: tuple
    error: float
    edge: float


def read_mesh(data):
    """Check the tightly packed page/cluster layout of this sample."""
    count = uint(data, 0)
    check(0 < count <= len(data) // 4 - 1, "invalid page table")
    pages = [uint(data, 4 + 4*p) for p in range(count)] + [len(data)]
    check(pages[0] == 4 + 4*count, "unexpected first page offset")
    clusters = {}
    for p, page in enumerate(pages[:-1]):
        n = uint(data, page)
        payload = page + 4 + 4*n
        check(0 < n <= 255 and payload < pages[p+1], f"invalid page {p}")
        cursor = payload
        for c in range(n):
            base = payload + uint(data, page + 4 + 4*c)
            key = (p, c)
            check(base == cursor, f"unexpected offset at {key}")
            off, size, *sphere, error, edge = struct.unpack_from("<II4f2e", data, base)
            cursor = base + off + size*4
            check(off >= 40 and (off-28) % 12 == 0 and cursor <= pages[p+1],
                  f"invalid vertex range at {key}")
            check(0 < size <= 384 and size % 3 == 0, f"invalid index count at {key}")
            indices = struct.unpack_from(f"<{size}I", data, base + off)
            check(max(indices) < (off-28)//12, f"local vertex out of range at {key}")
            clusters[key] = Cluster(base, off, size, tuple(sphere), error, edge)
        check(cursor == pages[p+1], f"unexpected end of page {p}")
    return clusters


def read_bvh(data, clusters):
    check(data and len(data) % 208 == 0, "expected 208 bytes per BVH node")
    nodes, tags = [], {}
    for base in range(0, len(data), 208):
        slots = []
        for j in range(4):
            sphere = struct.unpack_from("<4f", data, base + 16*j)
            parent_error = struct.unpack_from("<e", data, base + 78 + 16*j)[0]
            ref = uint(data, base + 140 + 16*j)
            bits = uint(data, base + 192 + 4*j)
            if bits == 0:
                continue  # empty slots in this sample contribute zero clusters
            if bits == 0xffffffff:
                check(0 < ref < len(data)//208, f"invalid child node {ref}")
                slots.append((sphere, parent_error, ref, []))
                continue
            keys = [(ref >> 8, (ref & 255) + k) for k in range(bits & 511)]
            for key in keys:
                check(key in clusters and key not in tags, f"invalid/duplicate leaf {key}")
                tags[key] = (bits >> 9) & 31
            slots.append((sphere, parent_error, None, keys))
        nodes.append(slots)
    check(clusters.keys() == tags.keys(), "BVH and mesh cover different clusters")
    # This sample is a tree. Check the depth before applying the four-pass limit.
    seen, frontier = set(), [0]
    for _ in range(4):
        children = []
        for i in frontier:
            check(i not in seen, f"node {i} visited twice")
            seen.add(i)
            children.extend(child for _, _, child, _ in nodes[i] if child is not None)
        frontier = children
    check(not frontier and len(seen) == len(nodes), "unreachable nodes or depth > 4")
    return nodes, tags


def projection_x(sphere, d):
    # Ry(-90) * Rx(180), eye (d, d, -d), looking at the origin.
    x, y, z, r = sphere
    a, b, c = z-d, -y-d, x+d
    z_view = (-a-b+c) / sqrt(3)
    if z_view + r <= 0.1:
        return 0.0
    q = a*a + b*b + c*c
    check(q > 0, "eye coincides with a sphere center")
    lateral = sqrt(max(0, q - z_view*z_view))
    tangent = sqrt(max(0, q - r*r))
    return max(0.1, z_view-r) * (tangent*z_view - r*lateral) / q


def trace(nodes, clusters, d, width):
    scale = 0.5 * width * sqrt(3)  # vertical FOV 60 degrees
    frontier = [0]  # The first GPU pass writes the root ID at Batches + 8192.
    rounds, candidates, visible = [], [], []
    for _ in range(4):
        children, stats = [], []
        for i in frontier:
            start, kept = len(candidates), len(visible)
            for sphere, parent_error, child, keys in nodes[i]:
                if not (projection_x(sphere, d) <= parent_error * scale):
                    continue
                if child is not None:
                    children.append(child)
                    continue
                candidates.extend(keys)
                # ClusterCull is a separate GPU pass. Filtering a prefix here
                # preserves order and attributes the survivors to the source node.
                for key in keys:
                    info = clusters[key]
                    if projection_x(info.sphere, d) > info.error * scale:
                        visible.append(key)
            stats.append([i, len(candidates)-start, len(visible)-kept])
        rounds.append(stats)
        frontier = children
    check(len(candidates) <= 1024, "candidate list overlaps the node queue")
    return rounds, candidates, visible


def triangles(clusters, keys):
    return sum(clusters[k].index_count for k in keys) // 3


def pixel_hits(mesh, clusters, visible, d, x, y):
    """Unjittered 16:9 camera, fixed 1280x720 viewport. No hardware edge rounding."""
    check(0 <= x < 1280 and 0 <= y < 720, "pixel outside the 1280x720 target")

    def screen(pos):
        # Apply Model, then the right, up and forward axes of Camera::LookAt.
        a, b, c = pos[2]-d, -pos[1]-d, pos[0]+d
        depth = (-a-b+c) / sqrt(3)
        check(depth > 0, "pixel replay requires all vertices in front of the eye")
        scale = 360 * sqrt(3) / depth
        return (640 - scale*(a+c)/sqrt(2), 360 - scale*(-a+2*b+c)/sqrt(6),
                0.1/depth)

    def area(a, b):
        return (a[0]-x-0.5)*(b[1]-y-0.5) - (a[1]-y-0.5)*(b[0]-x-0.5)

    hits = []
    for instance, key in enumerate(visible):
        info = clusters[key]
        start = info.base + info.index_offset
        verts = [screen(pos) for pos in
                 struct.iter_unpack("<3f", mesh[info.base+28:start])]
        indices = struct.iter_unpack("<3I", mesh[start:start+info.index_count*4])
        for triangle, ids in enumerate(indices):
            a, b, c = (verts[k] for k in ids)
            wa, wb, wc = area(b, c), area(c, a), area(a, b)
            total = wa + wb + wc
            if total == 0 or min(wa, wb, wc) < 0 < max(wa, wb, wc):
                continue
            z = (a[2]*wa + b[2]*wb + c[2]*wc) / total
            if 0 < z <= 1:
                hits.append((z, instance, key, triangle, ids, start+12*triangle))
    return sorted(hits, reverse=True)


def samples(nodes, clusters, tags):
    """Emit the offline observations used by doc/figures/nanite-lod.html."""
    for width in (1280, 2560):
        for d in (180, 200, 225, 250, 300, 330, 360, 400, 500, 660, 800, 1000, 1500, 3000):
            rounds, _, visible = trace(nodes, clusters, d, width)
            yield dict(width=width, d=d, rounds=rounds, triangles=triangles(clusters, visible),
                       lod=Counter(tags[k] for k in visible))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dir", type=Path, default=Path(__file__).resolve().parents[1]
                        / "data_asset" / "Nanite", help="directory containing mitsuba.*")
    parser.add_argument("--d", type=float, default=330, help="eye = (d, d, -d)")
    parser.add_argument("--width", type=int, default=1280, help="width passed to Resize")
    parser.add_argument("--cluster", nargs=2, type=int, metavar=("PAGE", "LOCAL"))
    parser.add_argument("--pixel", nargs=2, type=int, metavar=("X", "Y"),
                        help="estimate covering triangles, nearest first (16:9, no jitter)")
    parser.add_argument("--samples", action="store_true", help="emit the 28 figure samples as JSON")
    args = parser.parse_args()
    if args.d <= 0 or not isfinite(args.d) or args.width <= 0:
        parser.error("expected positive, finite d and width")
    try:
        mesh = (args.dir / "mitsuba.nanitemesh").read_bytes()
        clusters = read_mesh(mesh)
        nodes, tags = read_bvh((args.dir / "mitsuba.bvh").read_bytes(), clusters)
        if args.samples:
            print("[\n" + ",\n".join(json.dumps(row, separators=(",", ":"))
                                      for row in samples(nodes, clusters, tags)) + "\n]")
            return
        rounds, candidates, visible = trace(nodes, clusters, args.d, args.width)
        print(f"nodes={len(nodes)} pages={uint(mesh, 0)} clusters={len(clusters)} "
              f"triangles(all levels)={triangles(clusters, clusters)}")
        print("clusters by NumPages:", dict(sorted(Counter(tags.values()).items())))
        print(f"d={args.d:g} width={args.width} lodScale={args.width*sqrt(3)/2:.6f}")
        start = total = 0
        for level, stats in enumerate(rounds):
            added = sum(row[1] for row in stats)
            total += added
            print(f"pass {level}: start={start} nodes={[row[0] for row in stats]} "
                  f"added={added} candidates={total}")
            start += len(stats)
        print(f"draw=(384, {len(visible)}, 0, 0) triangles={triangles(clusters, visible)}")
        print("selected by NumPages:", dict(sorted(Counter(tags[k] for k in visible).items())))
        if args.cluster:
            key = tuple(args.cluster)
            check(key in clusters, f"unknown cluster {key}")
            info = clusters[key]
            print(key, info)
            print(f"projection.x={projection_x(info.sphere, args.d):.6f} "
                  f"threshold={info.error*args.width*sqrt(3)/2:.6f}")
            print("candidate:", candidates.index(key) if key in candidates else "-",
                  "instance:", visible.index(key) if key in visible else "-",
                  "packed ID:", hex(((key[0]+1) << 8) | (key[1]+1)))
        if args.pixel:
            hits = pixel_hits(mesh, clusters, visible, args.d, *args.pixel)
            print(f"pixel {tuple(args.pixel)}: {len(hits)} triangle(s), nearest first")
            for z, instance, key, triangle, indices, address in hits:
                print(f"  z={z:.11f} instance={instance} cluster={key} "
                      f"triangle={triangle} indices={indices} address={address}")
    except (OSError, ValueError, struct.error) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
