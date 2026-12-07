"""Blender (headless) part of the Red Hare swap: dumps the DW3R mesh (positions, normals, tangents,
UVs, triangles, the 4 strongest bone weights by bone name) and both skeletons' rest positions to
an .npz for redhare_build.py.

  blender -b --factory-startup --python tools/redhare_extract.py -- <dw3r.glb> <dw8.gltf> <out.npz>
"""
import sys

import bpy
import numpy as np

argv = sys.argv[sys.argv.index('--') + 1:]
dw3r_path, dw8_path, out = argv[:3]

bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.import_scene.gltf(filepath=dw8_path)
arm8 = [o for o in bpy.data.objects if o.type == 'ARMATURE'][0]
dw8_bones = {b.name: list(arm8.matrix_world @ b.head_local) for b in arm8.data.bones}

bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.import_scene.gltf(filepath=dw3r_path)
arm = [o for o in bpy.data.objects if o.type == 'ARMATURE'][0]
mesh_obj = max((o for o in bpy.data.objects if o.type == 'MESH'), key=lambda o: len(o.data.vertices))
dw3r_bones = {b.name: list(arm.matrix_world @ b.head_local) for b in arm.data.bones}
dw3r_parent = {b.name: (b.parent.name if b.parent else '') for b in arm.data.bones}

# Optional decimation (argument 4: ratio): DW8's 16-bit index / offset fields cap a model at
# roughly 32k indices in its shared buffer (DW3R's 46.9k triangles broke in game).
if len(argv) > 3 and float(argv[3]) < 1.0:
    for m in list(mesh_obj.modifiers):
        mesh_obj.modifiers.remove(m)
    bpy.context.view_layer.objects.active = mesh_obj
    dec = mesh_obj.modifiers.new('decimate', 'DECIMATE')
    dec.ratio = float(argv[3])
    dec.use_collapse_triangulate = True
    bpy.ops.object.modifier_apply(modifier=dec.name)
    print('decimated to', len(mesh_obj.data.polygons), 'faces')
me = mesh_obj.data
me.calc_tangents()
mw = mesh_obj.matrix_world
nm = mw.to_3x3().inverted().transposed()
names = [g.name for g in mesh_obj.vertex_groups]
nv = len(me.vertices)
pos = np.array([list(mw @ v.co) for v in me.vertices], np.float32)
weights = np.zeros((nv, 4), np.float32)
bones = np.full((nv, 4), -1, np.int32)
for v in me.vertices:
    gs = sorted(((g.weight, g.group) for g in v.groups if g.weight > 0), reverse=True)[:4]
    s = sum(w for w, _ in gs) or 1.0
    for k, (w, gi) in enumerate(gs):
        weights[v.index, k] = w / s
        bones[v.index, k] = gi
# Corners: per-loop normal / tangent / uv, then split into unique vertices (glTF style).
uvl = me.uv_layers.active.data
corner = {}
out_pos, out_nrm, out_tan, out_uv, out_src = [], [], [], [], []
tris = []
for poly in me.polygons:
    ids = []
    for li in poly.loop_indices:
        loop = me.loops[li]
        n = (nm @ loop.normal).normalized()
        t = (mw.to_3x3() @ loop.tangent).normalized()
        uv = uvl[li].uv
        key = (loop.vertex_index, round(n.x, 4), round(n.y, 4), round(n.z, 4), round(uv.x, 5), round(uv.y, 5))
        idx = corner.get(key)
        if idx is None:
            idx = len(out_pos)
            corner[key] = idx
            out_pos.append(pos[loop.vertex_index])
            out_nrm.append(list(n))
            out_tan.append(list(t) + [loop.bitangent_sign])
            out_uv.append([uv.x, 1.0 - uv.y])  # back to the top-left origin of glTF / D3D
            out_src.append(loop.vertex_index)
        ids.append(idx)
    for k in range(1, len(ids) - 1):
        tris.append((ids[0], ids[k], ids[k + 1]))
src = np.array(out_src)
np.savez(out, pos=np.array(out_pos, np.float32), nrm=np.array(out_nrm, np.float32),
         tan=np.array(out_tan, np.float32), uv=np.array(out_uv, np.float32),
         tris=np.array(tris, np.int32), weights=weights[src], bones=bones[src],
         group_names=np.array(names), dw3r_bone_names=np.array(list(dw3r_bones)),
         dw3r_bone_pos=np.array(list(dw3r_bones.values()), np.float32),
         dw3r_bone_parent=np.array([dw3r_parent[n] for n in dw3r_bones]),
         dw8_bone_names=np.array(list(dw8_bones)), dw8_bone_pos=np.array(list(dw8_bones.values()), np.float32))
print('extracted', len(out_pos), 'vertices', len(tris), 'triangles', len(names), 'groups')
