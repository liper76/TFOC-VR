bl_info = {
    "name": "TFOC-VR Multiplayer Modding SDK",
    "author": "TFOC-VR Team",
    "version": (1, 0, 0),
    "blender": (3, 0, 0),
    "location": "View3D > Sidebar > TFOC-VR SDK",
    "description": "Create and export custom maps, jump pads, colliders, and 3D character attachments for Transformers: Fall of Cybertron VR Multiplayer",
    "category": "Import-Export",
}

import bpy
import bmesh
import os
import math
import shutil
import zlib
from mathutils import Vector

UU_PER_METER = 200.0  # Exact TFOC-VR world scale: 1 Blender meter = 200 Unreal Units

def fnv1a_bytes(data: bytes, seed: int = 2166136261) -> int:
    h = seed
    for b in data:
        h ^= b
        h = (h * 16777619) & 0xFFFFFFFF
    return h

def blender_to_ue3(v: Vector, scale_uu: float = UU_PER_METER):
    # Blender RH Z-up (meters) -> UE3 LH Z-up (UU): flip Y and multiply by scale_uu
    return (v.x * scale_uu, -v.y * scale_uu, v.z * scale_uu)

class TFOC_Props(bpy.types.PropertyGroup):
    mod_id: bpy.props.StringProperty(name="Mod ID", default="my_cybertron_map")
    mod_name_ru: bpy.props.StringProperty(name="Name (RU)", default="Моя Арена Кибертрона")
    mod_name_en: bpy.props.StringProperty(name="Name (EN)", default="My Cybertron Arena")
    author: bpy.props.StringProperty(name="Author", default="Modder")
    mod_type: bpy.props.EnumProperty(
        name="Mod Type",
        items=[("map", "Custom Map", "Playable 3D Arena Map"), ("character", "Character Attachment", "3D Bone Attachment")],
        default="map"
    )
    base_pkg: bpy.props.StringProperty(name="Base UE3 Map", default="MP_Tempest_BASE_m")
    arena_offset: bpy.props.FloatVectorProperty(name="Arena Offset (UU)", default=(16000.0, 31800.0, 2600.0), size=3)
    scale_uu: bpy.props.FloatProperty(name="UU per Meter", default=200.0, min=10.0, max=2000.0)
    attach_bone: bpy.props.EnumProperty(
        name="Target Bone",
        items=[
            ("C_Head_XB", "Head (C_Head_XB)", ""),
            ("C_Spine02_XB", "Back / Torso (C_Spine02_XB)", ""),
            ("C_Spine03_XB", "Upper Chest (C_Spine03_XB)", ""),
            ("R_Arm04_Hand_XB", "Right Hand (R_Arm04_Hand_XB)", ""),
            ("L_Arm04_Hand_XB", "Left Hand (L_Arm04_Hand_XB)", ""),
        ],
        default="C_Head_XB"
    )
    export_dir: bpy.props.StringProperty(
        name="Mods Folder",
        subtype='DIR_PATH',
        default=r"C:\Program Files (x86)\Steam\steamapps\common\Transformers Fall of Cybertron\BinariesVR\Mods"
    )

class TFOC_OT_SetupScene(bpy.types.Operator):
    bl_idname = "tfoc.setup_scene"
    bl_label = "Setup TFOC Scale & References"
    def execute(self, context):
        sc = context.scene
        sc.unit_settings.system = 'METRIC'
        sc.unit_settings.scale_length = 1.0
        # Create 1:1 Hunter (1.8m) and Bruticus (5.6m) wireframe reference boxes
        for name, dim, loc in [
            ("REF_Hunter_1.8m", (0.9, 0.9, 1.8), (-3.0, 0.0, 0.9)),
            ("REF_Bruticus_5.6m", (2.6, 2.6, 5.6), (4.0, 0.0, 2.8)),
        ]:
            if name not in bpy.data.objects:
                bpy.ops.mesh.primitive_cube_add(size=1.0, location=loc)
                obj = context.active_object
                obj.name = name
                obj.scale = dim
                obj.display_type = 'WIRE'
        self.report({'INFO'}, "TFOC-VR scale (1m = 200 UU) & Hunter/Bruticus references added.")
        return {'FINISHED'}

class TFOC_OT_AddMarker(bpy.types.Operator):
    bl_idname = "tfoc.add_marker"
    bl_label = "Add TFOC Marker"
    prefix: bpy.props.StringProperty(default="SPAWN_")
    def execute(self, context):
        idx = 1
        while f"{self.prefix}{idx:02d}" in bpy.data.objects:
            idx += 1
        name = f"{self.prefix}{idx:02d}"
        bpy.ops.object.empty_add(type='ARROWS', location=context.scene.cursor.location)
        obj = context.active_object
        obj.name = name
        self.report({'INFO'}, f"Added {name}")
        return {'FINISHED'}

class TFOC_OT_ExportMod(bpy.types.Operator):
    bl_idname = "tfoc.export_mod"
    bl_label = "Export TFOC-VR Mod"
    def execute(self, context):
        p = context.scene.tfoc_sdk
        out_dir = os.path.join(bpy.path.abspath(p.export_dir), p.mod_id)
        os.makedirs(out_dir, exist_ok=True)
        mesh_file = "arena.obj" if p.mod_type == "map" else "attach.obj"
        obj_path = os.path.join(out_dir, mesh_file)

        spawns, boss_spawns, jump_pads, pickups, colliders = [], [], [], [], []
        lines = [f"# TFOC-VR SDK Export: {p.mod_id} (LH Z-up, units=meters, runtime ScaleUU={p.scale_uu})\n"]
        v_off = 1
        vt_off = 1
        exported_meshes = 0
        detected_tex = ""
        depsgraph = context.evaluated_depsgraph_get()

        for obj in context.scene.objects:
            n = obj.name.upper()
            if n.startswith("REF_"):
                continue
            if n.startswith("SPAWN_"):
                spawns.append(blender_to_ue3(obj.matrix_world.translation, p.scale_uu))
                continue
            if n.startswith("BOSS_"):
                boss_spawns.append(blender_to_ue3(obj.matrix_world.translation, p.scale_uu))
                continue
            if n.startswith("JUMPPAD_"):
                jump_pads.append(blender_to_ue3(obj.matrix_world.translation, p.scale_uu))
                continue
            if n.startswith("PICKUP_"):
                pickups.append((blender_to_ue3(obj.matrix_world.translation, p.scale_uu), "ammo" if "AMMO" in n else "health"))
                continue
            if obj.type != 'MESH':
                continue

            eval_obj = obj.evaluated_get(depsgraph)
            mesh = eval_obj.to_mesh()
            mesh.calc_loop_triangles()
            mw = obj.matrix_world

            # Compute world AABB in UE3 UU for collider
            xs, ys, zs = [], [], []
            for v in mesh.vertices:
                w = mw @ v.co
                ux, uy, uz = blender_to_ue3(w, p.scale_uu)
                xs.append(ux); ys.append(uy); zs.append(uz)
            if xs and (n.startswith("COLLIDER_") or p.mod_type == "map"):
                colliders.append(((min(xs), min(ys), min(zs)), (max(xs), max(ys), max(zs))))

            if not n.startswith("COLLIDER_"):
                exported_meshes += 1
                if not detected_tex and obj.data.materials:
                    for mat in obj.data.materials:
                        if mat and mat.use_nodes and mat.node_tree:
                            for node in mat.node_tree.nodes:
                                if node.type == 'TEX_IMAGE' and node.image and node.image.filepath:
                                    img_path = bpy.path.abspath(node.image.filepath)
                                    if os.path.isfile(img_path) and img_path.lower().endswith((".png", ".bmp")):
                                        tex_bn = os.path.basename(img_path)
                                        shutil.copy2(img_path, os.path.join(out_dir, tex_bn))
                                        detected_tex = tex_bn
                                        break
                        if detected_tex:
                            break
                lines.append(f"o {obj.name}\n")
                for v in mesh.vertices:
                    w = mw @ v.co
                    lines.append(f"v {w.x:.4f} {-w.y:.4f} {w.z:.4f}\n")
                uv_layer = mesh.uv_layers.active.data if mesh.uv_layers.active else None
                for tri in mesh.loop_triangles:
                    i0, i1, i2 = tri.vertices[0] + v_off, tri.vertices[1] + v_off, tri.vertices[2] + v_off
                    if uv_layer is not None:
                        u0, v0 = uv_layer[tri.loops[0]].uv
                        u1, v1 = uv_layer[tri.loops[1]].uv
                        u2, v2 = uv_layer[tri.loops[2]].uv
                        lines.append(f"vt {u0:.5f} {v0:.5f}\n")
                        lines.append(f"vt {u1:.5f} {v1:.5f}\n")
                        lines.append(f"vt {u2:.5f} {v2:.5f}\n")
                        t0, t1, t2 = vt_off, vt_off + 1, vt_off + 2
                        vt_off += 3
                        # Flip winding for RH -> LH
                        lines.append(f"f {i0}/{t0} {i2}/{t2} {i1}/{t1}\n")
                    else:
                        # Flip winding for RH -> LH
                        lines.append(f"f {i0} {i2} {i1}\n")
                v_off += len(mesh.vertices)
            eval_obj.to_mesh_clear()

        if exported_meshes == 0:
            self.report({'WARNING'}, "No visible MESH objects found to export!")

        with open(obj_path, "w", encoding="utf-8") as f:
            f.writelines(lines)

        ini_path = os.path.join(out_dir, "mod.ini")
        ini = [
            "[Mod]",
            f"Id={p.mod_id}",
            f"Type={p.mod_type}",
            f"NameRu={p.mod_name_ru}",
            f"NameEn={p.mod_name_en}",
            f"Author={p.author}",
            "Version=1.0",
            "",
        ]
        if p.mod_type == "map":
            ini += [
                "[Map]",
                f"BasePkg={p.base_pkg}",
                f"Mesh={mesh_file}",
            ]
            if detected_tex:
                ini.append(f"Texture={detected_tex}")
            ini += [
                f"ArenaOffset={p.arena_offset[0]:.1f} {p.arena_offset[1]:.1f} {p.arena_offset[2]:.1f}",
                f"ScaleUU={p.scale_uu:.1f}",
                "GravityZ=-2940",
                "KillZ=-1800",
                "",
            ]
            for i, s in enumerate(spawns or [(0.0, 0.0, 200.0)]):
                ini += [f"[Spawn.{i}]", f"Pos={s[0]:.1f} {s[1]:.1f} {s[2]:.1f}", ""]
            for i, s in enumerate(boss_spawns):
                ini += [f"[BossSpawn.{i}]", f"Pos={s[0]:.1f} {s[1]:.1f} {s[2]:.1f}", ""]
            for i, jp in enumerate(jump_pads):
                ini += [f"[JumpPad.{i}]", f"Pos={jp[0]:.1f} {jp[1]:.1f} {jp[2]:.1f}", "Radius=160", "Vel=0 0 1400", ""]
            for i, (pk, kind) in enumerate(pickups):
                ini += [f"[Pickup.{i}]", f"Pos={pk[0]:.1f} {pk[1]:.1f} {pk[2]:.1f}", f"Kind={kind}", "RespawnSec=15", ""]
            for i, (mn, mx) in enumerate(colliders[:32]):
                ini += [f"[Collider.{i}]", f"Min={mn[0]:.1f} {mn[1]:.1f} {mn[2]:.1f}", f"Max={mx[0]:.1f} {mx[1]:.1f} {mx[2]:.1f}", ""]
        else:
            ini += [
                "[Character]",
                "Scale=1.0",
                "",
                "[Attach.0]",
                f"Mesh={mesh_file}",
            ] + ([f"Texture={detected_tex}"] if detected_tex else []) + [
                f"Bone={p.attach_bone}",
                "Offset=0 0 0",
                "Scale=200.0",
                "",
            ]
        with open(ini_path, "w", encoding="utf-8") as f:
            f.write("\n".join(ini))
        self.report({'INFO'}, f"Exported TFOC-VR mod to {out_dir}")
        return {'FINISHED'}

class TFOC_PT_Panel(bpy.types.Panel):
    bl_label = "TFOC-VR SDK"
    bl_idname = "TFOC_PT_Panel"
    bl_space_type = 'VIEW_3D'
    bl_region_type = 'UI'
    bl_category = 'TFOC-VR SDK'

    def draw(self, context):
        layout = self.layout
        p = context.scene.tfoc_sdk
        layout.operator("tfoc.setup_scene", icon='ORIENTATION_GLOBAL')
        layout.separator()
        layout.prop(p, "mod_id")
        layout.prop(p, "mod_type")
        layout.prop(p, "mod_name_ru")
        layout.prop(p, "mod_name_en")
        layout.prop(p, "author")
        if p.mod_type == "map":
            layout.prop(p, "base_pkg")
            layout.prop(p, "arena_offset")
            layout.prop(p, "scale_uu")
            row = layout.row(align=True)
            row.operator("tfoc.add_marker", text="+ Spawn").prefix = "SPAWN_"
            row.operator("tfoc.add_marker", text="+ Boss").prefix = "BOSS_"
            row2 = layout.row(align=True)
            row2.operator("tfoc.add_marker", text="+ JumpPad").prefix = "JUMPPAD_"
            row2.operator("tfoc.add_marker", text="+ Health").prefix = "PICKUP_HEALTH_"
            row2.operator("tfoc.add_marker", text="+ Ammo").prefix = "PICKUP_AMMO_"
        else:
            layout.prop(p, "attach_bone")
        layout.prop(p, "export_dir")
        layout.operator("tfoc.export_mod", icon='EXPORT')

classes = (TFOC_Props, TFOC_OT_SetupScene, TFOC_OT_AddMarker, TFOC_OT_ExportMod, TFOC_PT_Panel)

def register():
    for c in classes:
        bpy.utils.register_class(c)
    bpy.types.Scene.tfoc_sdk = bpy.props.PointerProperty(type=TFOC_Props)

def unregister():
    del bpy.types.Scene.tfoc_sdk
    for c in reversed(classes):
        bpy.utils.unregister_class(c)

if __name__ == "__main__":
    register()
