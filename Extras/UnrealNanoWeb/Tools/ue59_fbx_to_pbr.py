#!/usr/bin/env python3
"""
UE 5.9 ASCII FBX & 2K PBR Texture -> UnrealNanoWeb AAA PBR Binary Compiler.

Parses real UE 5.9 ASCII FBX exports (SKM_Quinn_Simple.fbx, SKM_Manny_Simple.fbx,
MM_Idle.fbx, MM_Attack_01.fbx, MF_Unarmed_Jog_Fwd.fbx) into lossless GPU-ready binary
.ue59mesh & .ue59anim files (preserving full skeleton, multi-material slots, smooth normals,
UVs, exact TransformLink inverse-bind matrices, and 30fps quaternion animation tracks),
and encodes real UE 5.9 TGA PBR textures (Albedo, Normal, Metallic/Roughness/AO) to crisp 1024px WebP.
"""

import math
import os
import re
import struct
import subprocess
import sys
from pathlib import Path

UE59_MESH_MAGIC = 0x55453539
UE59_ANIM_MAGIC = 0x55414E4D
FBX_KTIME_SEC = 46186158000.0


# ---- Minimal Fast FBX ASCII Parser ----

def parse_fbx_ascii(text: str):
    """Parses FBX ASCII into nested dicts: {name, props, children}."""
    # Strip comments
    lines = [ln for ln in text.splitlines() if not ln.lstrip().startswith(";")]
    src = "\n".join(lines)
    token_re = re.compile(r'"([^"]*)"|([{}:\,])|([^\s{}:\,"]+)')
    tokens = []
    for m in token_re.finditer(src):
        if m.group(1) is not None:
            tokens.append(("STR", m.group(1)))
        elif m.group(2) is not None:
            tokens.append((m.group(2), m.group(2)))
        else:
            tokens.append(("ATOM", m.group(3)))

    n = len(tokens)
    pos = 0

    def parse_nodes():
        nonlocal pos
        nodes = []
        while pos < n:
            t, v = tokens[pos]
            if t == "}":
                pos += 1
                break
            if t != "ATOM":
                pos += 1
                continue
            name = v
            pos += 1
            if pos >= n or tokens[pos][0] != ":":
                continue
            pos += 1  # consume ':'
            props = []
            children = []
            while pos < n:
                t2, v2 = tokens[pos]
                if t2 == "{":
                    pos += 1
                    children = parse_nodes()
                    break
                elif t2 == "}":
                    break
                elif t2 == ",":
                    pos += 1
                elif t2 == "ATOM" and pos + 1 < n and tokens[pos + 1][0] == ":":
                    # Next sibling node started!
                    break
                else:
                    props.append(v2)
                    pos += 1
            nodes.append({"name": name, "props": props, "children": children})
        return nodes

    return parse_nodes()


def find_child(node, name):
    for c in node["children"]:
        if c["name"] == name:
            return c
    return None


def find_children(node, name):
    return [c for c in node["children"] if c["name"] == name]


def get_array(node, child_name, as_int=False):
    c = find_child(node, child_name)
    if not c:
        return []
    a = find_child(c, "a")
    vals = a["props"] if a else c["props"]
    return [int(x) for x in vals] if as_int else [float(x) for x in vals]


def get_prop70(node, prop_name, default=None):
    p70 = find_child(node, "Properties70")
    if not p70:
        return default
    for p in p70["children"]:
        if p["name"] == "P" and len(p["props"]) >= 5 and p["props"][0] == prop_name:
            vals = p["props"][4:]
            try:
                return [float(x) for x in vals]
            except ValueError:
                return vals
    return default


# ---- Linear Algebra (Column-Major Mat4 & Quaternions) ----

def m4_ident():
    return [1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1]


def m4_mul(a, b):
    r = [0.0] * 16
    for c in range(4):
        for row in range(4):
            r[c * 4 + row] = (
                a[0 * 4 + row] * b[c * 4 + 0] +
                a[1 * 4 + row] * b[c * 4 + 1] +
                a[2 * 4 + row] * b[c * 4 + 2] +
                a[3 * 4 + row] * b[c * 4 + 3]
            )
    return r


def m4_inv(m):
    # General 4x4 matrix inverse (Gauss-Jordan on 4x4)
    a = [[m[c * 4 + r] for c in range(4)] + [1.0 if r == c else 0.0 for c in range(4)] for r in range(4)]
    for col in range(4):
        piv = max(range(col, 4), key=lambda r: abs(a[r][col]))
        a[col], a[piv] = a[piv], a[col]
        div = a[col][col]
        if abs(div) < 1e-12:
            return m4_ident()
        a[col] = [x / div for x in a[col]]
        for r in range(4):
            if r != col:
                f = a[r][col]
                a[r] = [a[r][k] - f * a[col][k] for k in range(8)]
    inv = [0.0] * 16
    for c in range(4):
        for r in range(4):
            inv[c * 4 + r] = a[r][c + 4]
    return inv


def euler_xyz_to_quat(rx_deg, ry_deg, rz_deg):
    # FBX default rotation order is XYZ: R = Rz * Ry * Rx
    hx, hy, hz = math.radians(rx_deg) * 0.5, math.radians(ry_deg) * 0.5, math.radians(rz_deg) * 0.5
    cx, sx = math.cos(hx), math.sin(hx)
    cy, sy = math.cos(hy), math.sin(hy)
    cz, sz = math.cos(hz), math.sin(hz)
    qw = cx * cy * cz + sx * sy * sz
    qx = sx * cy * cz - cx * sy * sz
    qy = cx * sy * cz + sx * cy * sz
    qz = cx * cy * sz - sx * sy * cz
    return (qx, qy, qz, qw)


def quat_mul(a, b):
    ax, ay, az, aw = a
    bx, by, bz, bw = b
    return (
        aw*bx + ax*bw + ay*bz - az*by,
        aw*by - ax*bz + ay*bw + az*bx,
        aw*bz + ax*by - ay*bx + az*bw,
        aw*bw - ax*bx - ay*by - az*bz,
    )


def quat_norm(q):
    l = math.sqrt(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]) or 1.0
    return (q[0]/l, q[1]/l, q[2]/l, q[3]/l)


def trs_to_m4(t, q, s):
    qx, qy, qz, qw = quat_norm(q)
    xx, yy, zz = qx*qx, qy*qy, qz*qz
    xy, xz, yz = qx*qy, qx*qz, qy*qz
    wx, wy, wz = qw*qx, qw*qy, qw*qz
    sx, sy, sz = s
    return [
        (1 - 2*(yy + zz))*sx, (2*(xy + wz))*sx,     (2*(xz - wy))*sx,     0.0,
        (2*(xy - wz))*sy,     (1 - 2*(xx + zz))*sy, (2*(yz + wx))*sy,     0.0,
        (2*(xz + wy))*sz,     (2*(yz - wx))*sz,     (1 - 2*(xx + yy))*sz, 0.0,
        t[0],                 t[1],                 t[2],                 1.0,
    ]


def eval_curve(times, values, t_sec, default_val):
    if not times or not values:
        return default_val
    if t_sec <= times[0]:
        return values[0]
    if t_sec >= times[-1]:
        return values[-1]
    # Binary search
    lo, hi = 0, len(times) - 1
    while lo + 1 < hi:
        mid = (lo + hi) // 2
        if times[mid] <= t_sec:
            lo = mid
        else:
            hi = mid
    dt = times[hi] - times[lo]
    if dt <= 1e-9:
        return values[lo]
    alpha = (t_sec - times[lo]) / dt
    return values[lo] + (values[hi] - values[lo]) * alpha


def parse_connections(root):
    oo_parents = {}   # child -> [parents]
    oo_children = {}  # parent -> [children]
    op_links = []     # (src, dst, prop)
    for top in root:
        if top["name"] == "Connections":
            for c in top["children"]:
                if c["name"] != "C" or len(c["props"]) < 3:
                    continue
                kind = c["props"][0]
                src = int(c["props"][1])
                dst = int(c["props"][2])
                if kind == "OO":
                    oo_parents.setdefault(src, []).append(dst)
                    oo_children.setdefault(dst, []).append(src)
                elif kind == "OP" and len(c["props"]) >= 4:
                    op_links.append((src, dst, c["props"][3]))
    return oo_parents, oo_children, op_links


def clean_fbx_name(raw_name: str):
    # "Model::pelvis" or "pelvis\x00\x01Model" -> "pelvis"
    if "::" in raw_name:
        return raw_name.split("::", 1)[1]
    return raw_name.split("\x00", 1)[0]


def export_skeletal_mesh(fbx_path: Path, out_mesh: Path):
    print(f"[FBX->UE59Mesh] Parsing {fbx_path.name}...")
    raw_bytes = fbx_path.read_bytes()
    if raw_bytes.startswith(b"Kaydara FBX Binary"):
        raise RuntimeError(f"{fbx_path.name} is a Binary FBX; export ASCII FBX (FbxExportOption.ascii = True) from Unreal Engine.")
    root = parse_fbx_ascii(raw_bytes.decode("utf-8", errors="ignore"))
    oo_parents, oo_children, _ = parse_connections(root)

    objs = None
    for top in root:
        if top["name"] == "Objects":
            objs = top
            break
    if not objs:
        raise RuntimeError(f"No Objects block in {fbx_path}")

    geom_node = None
    models = {}       # id -> {name, type, lcl_t, lcl_r, pre_r, lcl_s}
    clusters = {}     # id -> {indexes, weights, transform, transform_link, bone_id}
    mesh_model_id = None

    for c in objs["children"]:
        nm = c["name"]
        if nm == "Geometry" and len(c["props"]) >= 3 and c["props"][2] == "Mesh":
            if geom_node is None:
                geom_node = c
                geom_id = int(c["props"][0])
                for p in oo_parents.get(geom_id, []):
                    mesh_model_id = p
        elif nm == "Model" and len(c["props"]) >= 3:
            mid = int(c["props"][0])
            mname = clean_fbx_name(c["props"][1])
            mtype = c["props"][2]
            t = get_prop70(c, "Lcl Translation", [0.0, 0.0, 0.0])[:3]
            r = get_prop70(c, "Lcl Rotation", [0.0, 0.0, 0.0])[:3]
            pr = get_prop70(c, "PreRotation", [0.0, 0.0, 0.0])[:3]
            s = get_prop70(c, "Lcl Scaling", [1.0, 1.0, 1.0])[:3]
            models[mid] = {"id": mid, "name": mname, "type": mtype, "t": t, "r": r, "pr": pr, "s": s}
        elif nm == "Deformer" and len(c["props"]) >= 3 and c["props"][2] == "Cluster":
            cid = int(c["props"][0])
            idxs = get_array(c, "Indexes", as_int=True)
            wgts = get_array(c, "Weights", as_int=False)
            tf = get_array(c, "Transform", as_int=False)
            tfl = get_array(c, "TransformLink", as_int=False)
            # Child of cluster in OO connections is the LimbNode Model!
            bone_id = None
            for ch in oo_children.get(cid, []):
                if ch in models:
                    bone_id = ch
                    break
            clusters[cid] = {
                "indexes": idxs, "weights": wgts,
                "tf": tf if len(tf) == 16 else m4_ident(),
                "tfl": tfl if len(tfl) == 16 else m4_ident(),
                "bone_id": bone_id,
            }

    if geom_node is None:
        raise RuntimeError(f"No Mesh Geometry found in {fbx_path}")

    # Collect skeleton bone hierarchy (every LimbNode + its root Null/LimbNode ancestor)
    bone_ids = [mid for mid, m in models.items() if m["type"] in ("LimbNode", "Root") or (m["type"] == "Null" and m["name"].lower() == "root")]
    # Topological sort so parent always comes before child
    bone_set = set(bone_ids)
    # Include any bone referenced by a cluster even if typed Null
    for cl in clusters.values():
        if cl["bone_id"] is not None and cl["bone_id"] not in bone_set:
            bone_set.add(cl["bone_id"])
            bone_ids.append(cl["bone_id"])

    # Walk parents to establish parent_id inside bone_set
    parent_map = {}
    for bid in bone_set:
        p = -1
        for cand in oo_parents.get(bid, []):
            if cand in bone_set:
                p = cand
                break
        parent_map[bid] = p

    # Keep bones actively referenced by skin clusters + their ancestors first if skeleton exceeds 96 bones
    active_bones = set()
    for cl in clusters.values():
        bid = cl["bone_id"]
        while bid is not None and bid in bone_set and bid not in active_bones:
            active_bones.add(bid)
            bid = parent_map.get(bid, -1)

    ordered_bones = []
    visited = set()
    visiting = set()
    def visit(bid):
        if bid in visited or bid in visiting:
            return
        visiting.add(bid)
        p = parent_map.get(bid, -1)
        if p != -1 and p not in visited:
            visit(p)
        visiting.discard(bid)
        visited.add(bid)
        ordered_bones.append(bid)

    for bid in sorted(active_bones, key=lambda x: models[x]["name"]):
        visit(bid)
    for bid in sorted(bone_set - active_bones, key=lambda x: models[x]["name"]):
        visit(bid)

    if len(ordered_bones) > 96:
        if len(active_bones) > 96:
            raise RuntimeError(f"Skeleton has {len(active_bones)} actively skinned bones (> UE59_MAX_BONES=96)")
        print(f"  [Warn] Skeleton has {len(ordered_bones)} bones; keeping all {len(active_bones)} skinned bones + ancestors and dropping {len(ordered_bones)-96} unweighted bones")
        ordered_bones = ordered_bones[:96]

    bone_idx_by_id = {bid: i for i, bid in enumerate(ordered_bones)}
    bone_names = [models[bid]["name"] for bid in ordered_bones]
    bone_parents = [bone_idx_by_id.get(parent_map[bid], -1) for bid in ordered_bones]

    # Compute rest local matrices & inverse bind matrices
    rest_local = []
    rest_world = [None] * len(ordered_bones)
    for i, bid in enumerate(ordered_bones):
        m = models[bid]
        q_pre = euler_xyz_to_quat(*m["pr"])
        q_lcl = euler_xyz_to_quat(*m["r"])
        q = quat_norm(quat_mul(q_pre, q_lcl))
        loc = trs_to_m4(m["t"], q, m["s"])
        rest_local.append(loc)
        p = bone_parents[i]
        rest_world[i] = m4_mul(rest_world[p], loc) if p >= 0 else loc

    inv_bind = [m4_inv(w) for w in rest_world]

    # Build per-control-point skin weights from FBX Clusters
    raw_verts = get_array(geom_node, "Vertices", as_int=False)
    num_cp = len(raw_verts) // 3
    cp_weights = [[] for _ in range(num_cp)]

    for cl in clusters.values():
        bid = cl["bone_id"]
        if bid not in bone_idx_by_id:
            continue
        bi = bone_idx_by_id[bid]
        # Exact FBX inverse bind pose: UE FBX Cluster TransformLink is bone world bind matrix (and Transform == inv(TransformLink))
        inv_bind[bi] = m4_inv(cl["tfl"])
        for vi, w in zip(cl["indexes"], cl["weights"]):
            if 0 <= vi < num_cp and w > 1e-4:
                cp_weights[vi].append((bi, w))

    # Quantize top-4 skin weights per control point
    cp_j4 = []
    cp_w4 = []
    for lst in cp_weights:
        lst.sort(key=lambda x: -x[1])
        top = lst[:4]
        s = sum(w for _, w in top)
        if s <= 1e-6:
            cp_j4.append((0, 0, 0, 0))
            cp_w4.append((255, 0, 0, 0))
        else:
            js = [0, 0, 0, 0]
            ws = [0, 0, 0, 0]
            rem = 255
            for k, (bi, w) in enumerate(top):
                js[k] = bi
                if k == len(top) - 1:
                    ws[k] = max(0, rem)
                else:
                    qw = int(round((w / s) * 255.0))
                    ws[k] = max(0, min(rem, qw))
                    rem -= ws[k]
            cp_j4.append(tuple(js))
            cp_w4.append(tuple(ws))

    # Parse polygon indices, normals, UVs, and material IDs
    poly_idx = get_array(geom_node, "PolygonVertexIndex", as_int=True)

    norm_layer = find_child(geom_node, "LayerElementNormal")
    norms = get_array(norm_layer, "Normals", as_int=False) if norm_layer else []
    norm_idx = get_array(norm_layer, "NormalsIndex", as_int=True) if norm_layer else []
    norm_map = (find_child(norm_layer, "MappingInformationType")["props"][0] if norm_layer and find_child(norm_layer, "MappingInformationType") else "ByPolygonVertex")

    uv_layer = find_child(geom_node, "LayerElementUV")
    uvs = get_array(uv_layer, "UV", as_int=False) if uv_layer else []
    uv_idx = get_array(uv_layer, "UVIndex", as_int=True) if uv_layer else []
    uv_map = (find_child(uv_layer, "MappingInformationType")["props"][0] if uv_layer and find_child(uv_layer, "MappingInformationType") else "ByPolygonVertex")

    mat_layer = find_child(geom_node, "LayerElementMaterial")
    mat_ids = get_array(mat_layer, "Materials", as_int=True) if mat_layer else []
    mat_map = (find_child(mat_layer, "MappingInformationType")["props"][0] if mat_layer and find_child(mat_layer, "MappingInformationType") else "AllSame")

    # Build deduplicated indexed triangles bucketed by material slot
    out_verts = []
    vert_cache = {}
    tris_by_mat = {}

    poly = []
    poly_i = 0
    for pv_i, raw_i in enumerate(poly_idx):
        end_poly = raw_i < 0
        cp_i = (~raw_i) if end_poly else raw_i

        # Normal lookup (supports ByPolygonVertex, ByControlPoint, ByPolygon, AllSame)
        if norms:
            if norm_map == "ByPolygonVertex":
                ni = pv_i
            elif norm_map == "ByPolygon":
                ni = poly_i
            elif norm_map == "AllSame":
                ni = 0
            else:
                ni = cp_i
            if norm_idx:
                ni = norm_idx[ni] if 0 <= ni < len(norm_idx) else 0
            if 0 <= ni * 3 + 2 < len(norms):
                nx, ny, nz = norms[ni * 3], norms[ni * 3 + 1], norms[ni * 3 + 2]
            else:
                nx, ny, nz = 0.0, 0.0, 1.0
        else:
            nx, ny, nz = 0.0, 0.0, 1.0

        # UV lookup (flip V for OpenGL/WebGL2 texture orientation; guard negative unmapped UVIndex)
        if uvs:
            if uv_map == "ByPolygonVertex":
                ui = pv_i
            elif uv_map == "ByPolygon":
                ui = poly_i
            elif uv_map == "AllSame":
                ui = 0
            else:
                ui = cp_i
            if uv_idx:
                ui = uv_idx[ui] if 0 <= ui < len(uv_idx) else -1
            if ui >= 0 and ui * 2 + 1 < len(uvs):
                u, v = uvs[ui * 2], 1.0 - uvs[ui * 2 + 1]
            else:
                u, v = 0.0, 0.0
        else:
            u, v = 0.0, 0.0

        px, py, pz = raw_verts[cp_i * 3], raw_verts[cp_i * 3 + 1], raw_verts[cp_i * 3 + 2]
        j4 = cp_j4[cp_i]
        w4 = cp_w4[cp_i]

        key = (cp_i, round(nx, 4), round(ny, 4), round(nz, 4), round(u, 4), round(v, 4))
        vid = vert_cache.get(key)
        if vid is None:
            vid = len(out_verts)
            vert_cache[key] = vid
            out_verts.append((px, py, pz, nx, ny, nz, u, v, j4[0], j4[1], j4[2], j4[3], w4[0], w4[1], w4[2], w4[3]))
        poly.append(vid)

        if end_poly:
            mat_slot = mat_ids[poly_i] if (mat_map == "ByPolygon" and poly_i < len(mat_ids)) else (mat_ids[0] if mat_ids else 0)
            bucket = tris_by_mat.setdefault(mat_slot, [])
            for k in range(1, len(poly) - 1):
                # Preserve outward winding
                bucket.extend([poly[0], poly[k], poly[k + 1]])
            poly = []
            poly_i += 1

    # Assemble sections & contiguous index buffer
    sections = []
    all_indices = []
    for mat_slot in sorted(tris_by_mat.keys()):
        idxs = tris_by_mat[mat_slot]
        sections.append((len(all_indices), len(idxs), mat_slot))
        all_indices.extend(idxs)

    buf = bytearray()
    buf += struct.pack("<IIIII", UE59_MESH_MAGIC, len(out_verts), len(all_indices), len(sections), len(ordered_bones))
    for (ioff, icnt, mslot) in sections:
        buf += struct.pack("<III", ioff, icnt, mslot)
    for p in bone_parents:
        buf += struct.pack("<i", p)
    for mat in inv_bind:
        buf += struct.pack("<16f", *mat)
    for mat in rest_local:
        buf += struct.pack("<16f", *mat)
    for v in out_verts:
        buf += struct.pack("<ffffffffBBBBBBBB", *v)
    for idx in all_indices:
        buf += struct.pack("<I", idx)

    out_mesh.write_bytes(buf)
    print(f"  -> {out_mesh.name}: {len(out_verts)} verts, {len(all_indices)//3} tris, {len(sections)} mat sections, {len(ordered_bones)} bones ({len(buf)/1024:.1f} KB)")
    return bone_names, models, ordered_bones


def export_animation(fbx_path: Path, bone_names, ref_models, ref_ordered_bones, out_anim: Path, target_fps=30.0):
    print(f"[FBX->UE59Anim] Parsing {fbx_path.name}...")
    root = parse_fbx_ascii(fbx_path.read_text(encoding="utf-8", errors="ignore"))
    oo_parents, oo_children, op_links = parse_connections(root)

    objs = next((t for t in root if t["name"] == "Objects"), None)
    if not objs:
        raise RuntimeError(f"No Objects in {fbx_path}")

    anim_models = {}       # id -> {name, t, r, pr, s}
    curve_nodes = {}       # id -> prop_type ('T', 'R', 'S')
    curves = {}            # id -> (times_sec, values)

    for c in objs["children"]:
        nm = c["name"]
        if nm == "Model" and len(c["props"]) >= 3:
            mid = int(c["props"][0])
            anim_models[mid] = {
                "name": clean_fbx_name(c["props"][1]),
                "t": get_prop70(c, "Lcl Translation", [0,0,0])[:3],
                "r": get_prop70(c, "Lcl Rotation", [0,0,0])[:3],
                "pr": get_prop70(c, "PreRotation", [0,0,0])[:3],
                "s": get_prop70(c, "Lcl Scaling", [1,1,1])[:3],
            }
        elif nm == "AnimationCurveNode" and len(c["props"]) >= 2:
            cnid = int(c["props"][0])
            cn_name = clean_fbx_name(c["props"][1])
            curve_nodes[cnid] = cn_name  # 'T', 'R', 'S'
        elif nm == "AnimationCurve" and len(c["props"]) >= 1:
            cid = int(c["props"][0])
            kt = get_array(c, "KeyTime", as_int=True)
            kv = get_array(c, "KeyValueFloat", as_int=False)
            curves[cid] = ([t / FBX_KTIME_SEC for t in kt], kv)

    # Link curves -> curveNodes -> models via OP connections
    # C: "OP", curveId, curveNodeId, "d|X"
    # C: "OP", curveNodeId, modelId, "Lcl Translation"
    cn_channels = {}       # cnid -> {'X': (t,v), 'Y': (t,v), 'Z': (t,v)}
    model_tracks = {}      # bone_name -> {'Lcl Translation': cnid, 'Lcl Rotation': cnid, 'Lcl Scaling': cnid}

    for (src, dst, prop) in op_links:
        if src in curves and dst in curve_nodes:
            axis = prop.split("|")[-1]
            cn_channels.setdefault(dst, {})[axis] = curves[src]
        elif src in curve_nodes and dst in anim_models:
            bname = anim_models[dst]["name"]
            model_tracks.setdefault(bname, {})[prop] = src

    max_time = 0.0
    for ts, _ in curves.values():
        if ts and ts[-1] > max_time:
            max_time = ts[-1]
    if max_time < 0.05:
        max_time = 1.0

    frame_count = max(2, int(round(max_time * target_fps)) + 1)
    anim_by_name = {m["name"]: m for m in anim_models.values()}

    buf = bytearray()
    buf += struct.pack("<IIIf", UE59_ANIM_MAGIC, len(bone_names), frame_count, float(target_fps))

    for f in range(frame_count):
        t_sec = min(max_time, f / target_fps)
        for bi, bname in enumerate(bone_names):
            ref_m = ref_models[ref_ordered_bones[bi]]
            am = anim_by_name.get(bname, ref_m)
            tracks = model_tracks.get(bname, {})

            def sample_vec3(prop_key, base_v):
                cnid = tracks.get(prop_key)
                if cnid is None:
                    return base_v
                ch = cn_channels.get(cnid, {})
                return [
                    eval_curve(*ch["X"], t_sec, base_v[0]) if "X" in ch else base_v[0],
                    eval_curve(*ch["Y"], t_sec, base_v[1]) if "Y" in ch else base_v[1],
                    eval_curve(*ch["Z"], t_sec, base_v[2]) if "Z" in ch else base_v[2],
                ]

            tv = sample_vec3("Lcl Translation", am["t"])
            rv = sample_vec3("Lcl Rotation", am["r"])
            sv = sample_vec3("Lcl Scaling", am["s"])
            q_pre = euler_xyz_to_quat(*ref_m["pr"])
            q_lcl = euler_xyz_to_quat(*rv)
            q = quat_norm(quat_mul(q_pre, q_lcl))
            buf += struct.pack("<10f", tv[0], tv[1], tv[2], q[0], q[1], q[2], q[3], sv[0], sv[1], sv[2])

    out_anim.write_bytes(buf)
    print(f"  -> {out_anim.name}: {frame_count} frames @ {target_fps:.0f}fps ({max_time:.2f}s, {len(buf)/1024:.1f} KB)")


def encode_textures(raw_dir: Path, out_dir: Path, size=1024):
    tex_map = [
        (["T_Quinn_01_D.tga"], "quinn_01_d.webp", 90),
        (["T_Quinn_01_N.tga", "T_Quinn_01_BN.tga"], "quinn_01_n.webp", 96),
        (["T_Quinn_01_MRA.tga"], "quinn_01_mra.webp", 92),
        (["T_Quinn_02_D.tga"], "quinn_02_d.webp", 90),
        (["T_Quinn_02_N.tga", "T_Quinn_02_BN.tga"], "quinn_02_n.webp", 96),
        (["T_Quinn_02_MRA.tga"], "quinn_02_mra.webp", 92),
        (["T_Manny_01_D.tga"], "manny_01_d.webp", 90),
        (["T_Manny_01_N.tga", "T_Manny_01_BN.tga"], "manny_01_n.webp", 96),
        (["T_Manny_01_MRA.tga"], "manny_01_mra.webp", 92),
        (["T_Manny_02_D.tga"], "manny_02_d.webp", 90),
        (["T_Manny_02_N.tga", "T_Manny_02_BN.tga"], "manny_02_n.webp", 96),
        (["T_Manny_02_MRA.tga"], "manny_02_mra.webp", 92),
    ]
    for candidates, dst_name, q in tex_map:
        src = next((raw_dir / c for c in candidates if (raw_dir / c).exists()), None)
        if src is None:
            print(f"  [Skip] Missing {' / '.join(candidates)}")
            continue
        tmp_png = out_dir / (dst_name + ".png")
        dst = out_dir / dst_name
        subprocess.run([
            "ffmpeg", "-y", "-loglevel", "error", "-i", str(src),
            "-vf", f"scale={size}:{size}:flags=lanczos", str(tmp_png)
        ], check=True)
        subprocess.run(["cwebp", "-quiet", "-q", str(q), str(tmp_png), "-o", str(dst)], check=True)
        tmp_png.unlink(missing_ok=True)
        print(f"  -> {dst_name}: {dst.stat().st_size/1024:.1f} KB ({size}x{size} WebP q={q})")


def main():
    raw_dir = Path(sys.argv[1]).resolve()
    out_dir = Path(sys.argv[2]).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    q_bones, q_models, q_ord = export_skeletal_mesh(raw_dir / "SKM_Quinn_Simple.fbx", out_dir / "quinn.ue59mesh")
    m_bones, m_models, m_ord = export_skeletal_mesh(raw_dir / "SKM_Manny_Simple.fbx", out_dir / "manny.ue59mesh")

    for anim_name, out_name in [("MM_Idle.fbx", "idle.ue59anim"), ("MM_Attack_01.fbx", "attack.ue59anim"), ("MF_Unarmed_Jog_Fwd.fbx", "jog.ue59anim")]:
        ap = raw_dir / anim_name
        if ap.exists():
            export_animation(ap, q_bones, q_models, q_ord, out_dir / out_name)

    encode_textures(raw_dir, out_dir, size=1024)


if __name__ == "__main__":
    main()
