"""
TWFC -> TFOC Map Builder (MP & Escalation).
Builds native TFOC Ver 846/181 _BASE_m.xxx + _ART_m.xxx packages with:
- Complete removal of donor BSP Model, ModelComponents, and baked Havok/PhysX caches
- Full-res TWFC Texture2D + TextureSet (Color_NormX + Masks_NormY) materials
- Native RB_BodySetup + kDOPTree + BSP UModel + BlockingVolume collision
- Exact TWFC CameraActor, team spawns (Team 0/1), objectives, pickups, and KillZ
"""
import os
import sys
import math
import struct
import hashlib
from typing import Dict, List, Optional, Tuple

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from upk_io import UPKPackage
from convert_assets import (
    TFCIndex,
    AssetConverter,
    find_props_start,
    parse_props,
    props_to_dict,
    write_prop_bool,
    write_prop_float,
    write_prop_int,
    write_prop_name,
    write_prop_obj,
    write_prop_struct,
    write_prop_array,
    write_prop_none,
    read_fvec,
    read_frot,
)


def _identity_fmatrix() -> bytes:
    return struct.pack(
        '<16f',
        1.0, 0.0, 0.0, 0.0,
        0.0, 1.0, 0.0, 0.0,
        0.0, 0.0, 1.0, 0.0,
        0.0, 0.0, 0.0, 1.0,
    )


def _ue3_rot_loc_fmatrix(
    loc: Tuple[float, float, float],
    rot: Tuple[int, int, int],
) -> bytes:
    """Build UE3 row-major FMatrix (det=+1 orthonormal rotation + translation)."""
    u2r = (2.0 * math.pi) / 65536.0
    p = rot[0] * u2r
    y = rot[1] * u2r
    r = rot[2] * u2r
    sp, cp = math.sin(p), math.cos(p)
    sy, cy = math.sin(y), math.cos(y)
    sr, cr = math.sin(r), math.cos(r)
    return struct.pack(
        '<16f',
        cp * cy, cp * sy, sp, 0.0,
        sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp, 0.0,
        -(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp, 0.0,
        loc[0], loc[1], loc[2], 1.0,
    )


def _resolve_prop_chain(
    pkg: UPKPackage, start_ref: int, max_hops: int = 5
) -> Dict[str, tuple]:
    """Read properties from an export and inherit unset defaults along its Archetype chain."""
    merged: Dict[str, tuple] = {}
    cur = start_ref
    for _ in range(max_hops):
        if cur <= 0 or cur > len(pkg.exports):
            break
        exp = pkg.exports[cur - 1]
        st = find_props_start(pkg, exp.data)
        _, props = parse_props(pkg, exp.data, st)
        for k, v in props_to_dict(props).items():
            merged.setdefault(k, v)
        cur = exp.archetype_index
    return merged


def _emit_twfc_smc_from_spd(
    src_art: UPKPackage,
    conv: AssetConverter,
    dst_art: UPKPackage,
    smca_ref: int,
    cls_smc: int,
    arch_smc: int,
    spd: Dict[str, tuple],
    smc_name: str,
    actor_scale: float = 1.0,
    actor_s3d: Tuple[float, float, float] = (1.0, 1.0, 1.0),
    actor_hid: bool = False,
    actor_collide: bool = True,
    actor_block: bool = True,
) -> int:
    """Convert one TWFC StaticMeshComponent property dict into a TFOC StaticMeshComponent export."""
    if 'StaticMesh' not in spd:
        return 0
    be = src_art.big_endian
    en = '>' if be else '<'
    sm_src_ref = struct.unpack_from(en + 'i', spd['StaticMesh'][3], 0)[0]
    sm_src_name = src_art.obj_name(sm_src_ref) if sm_src_ref > 0 else ''
    sm_low = sm_src_name.lower()
    # Skip volumetric fog envelopes that render as opaque cards/cylinders
    if any(k in sm_low for k in ('fogplane', 'fogvolume', 'fogsheet')):
        return 0

    mrefs = None
    has_hidden_fx_mat = False
    if 'Materials' in spd:
        mraw = spd['Materials'][3]
        mcnt = struct.unpack_from(en + 'I', mraw, 0)[0]
        src_mrefs = list(struct.unpack_from(en + f'{mcnt}i', mraw, 4))
        # UE3 convention: 0 ('None') means keep the StaticMesh's default material for this slot
        mrefs = [conv.convert_material(r) if r > 0 else 0 for r in src_mrefs]
        if all(r == 0 for r in mrefs):
            mrefs = None
        if (
            src_mrefs
            and any(r > 0 and r in conv.hidden_mats for r in src_mrefs)
            and all((r <= 0 or r in conv.hidden_mats) for r in src_mrefs)
        ):
            has_hidden_fx_mat = True

    sm_dst_ref = conv.convert_static_mesh(sm_src_ref)
    if not sm_dst_ref:
        return 0

    collide = (bool(spd['CollideActors'][3]) if 'CollideActors' in spd else True) and actor_collide
    block = (bool(spd['BlockActors'][3]) if 'BlockActors' in spd else True) and actor_block
    bz = bool(spd['BlockZeroExtent'][3]) if 'BlockZeroExtent' in spd else True
    bnz = bool(spd['BlockNonZeroExtent'][3]) if 'BlockNonZeroExtent' in spd else True
    brb = bool(spd['BlockRigidBody'][3]) if 'BlockRigidBody' in spd else True
    if not actor_collide:
        bz = False
        bnz = False
        brb = False
    hid = (bool(spd['HiddenGame'][3]) if 'HiddenGame' in spd else False) or actor_hid
    if has_hidden_fx_mat:
        if not collide:
            return 0
        hid = True

    scale_f = struct.unpack_from(en + 'f', spd['Scale'][3], 0)[0] if 'Scale' in spd else 1.0
    s3d = read_fvec(spd['Scale3D'][3], be) if 'Scale3D' in spd else (1.0, 1.0, 1.0)
    scale3d = (
        s3d[0] * scale_f * actor_s3d[0] * actor_scale,
        s3d[1] * scale_f * actor_s3d[1] * actor_scale,
        s3d[2] * scale_f * actor_s3d[2] * actor_scale,
    )
    cast_shadow = bool(spd['CastShadow'][3]) if 'CastShadow' in spd else True
    return _emit_tfoc_smc(
        dst_art, smca_ref, cls_smc, arch_smc, smc_name,
        sm_dst_ref, mrefs, hidden_game=hid,
        collide=collide, block=block, block_zero=bz, block_non_zero=bnz, block_rb=brb,
        scale3d=scale3d, cast_shadow=cast_shadow,
    )


def _inject_standalone_smas(
    src_art: UPKPackage,
    conv: AssetConverter,
    dst_art: UPKPackage,
    pl_ref: int,
    cls_smca: int,
    arch_smca: int,
    cls_smc: int,
    arch_smc: int,
    art_idx: int,
    stats: Dict[str, int],
) -> List[int]:
    """Convert standalone PersistentLevel StaticMeshActors into TFOC SMCA batches."""
    src_pl = next(
        (i + 1 for i in range(len(src_art.exports)) if src_art.obj_name(i + 1) == 'PersistentLevel'),
        0,
    )
    if src_pl == 0:
        return []

    be = src_art.big_endian
    en = '>' if be else '<'
    items = []
    for idx, e in enumerate(src_art.exports):
        if src_art.export_class_name(e) != 'StaticMeshActor' or e.outer_index != src_pl:
            continue
        pd = _resolve_prop_chain(src_art, idx + 1)
        if 'StaticMeshComponent' not in pd:
            continue
        smc_ref = struct.unpack_from(en + 'i', pd['StaticMeshComponent'][3], 0)[0]
        if smc_ref <= 0:
            continue
        spd = _resolve_prop_chain(src_art, smc_ref)
        loc = read_fvec(pd['Location'][3], be) if 'Location' in pd else (0.0, 0.0, 0.0)
        rot = read_frot(pd['Rotation'][3], be) if 'Rotation' in pd else (0, 0, 0)
        a_scale = struct.unpack_from(en + 'f', pd['DrawScale'][3], 0)[0] if 'DrawScale' in pd else 1.0
        a_s3d = read_fvec(pd['DrawScale3D'][3], be) if 'DrawScale3D' in pd else (1.0, 1.0, 1.0)
        a_hid = bool(pd['bHidden'][3]) if 'bHidden' in pd else False
        a_col = bool(pd['bCollideActors'][3]) if 'bCollideActors' in pd else True
        a_blk = bool(pd['bBlockActors'][3]) if 'bBlockActors' in pd else True
        items.append((spd, _ue3_rot_loc_fmatrix(loc, rot), a_scale, a_s3d, a_hid, a_col, a_blk))

    created: List[int] = []
    batch_sz = 16
    for start in range(0, len(items), batch_sz):
        chunk = items[start:start + batch_sz]
        smca_ref = dst_art.add_export(
            class_index=cls_smca,
            super_index=0,
            outer_index=pl_ref,
            obj_name=f'TWFC_SMCA_SMA_{art_idx}_{stats["smcas"]}',
            archetype_index=arch_smca,
            object_flags=0x0007000100000000,
            data=b'',
        )
        dst_smc_refs: List[int] = []
        dst_matrices = bytearray()
        for spd, mat_bytes, a_scale, a_s3d, a_hid, a_col, a_blk in chunk:
            dst_smc_ref = _emit_twfc_smc_from_spd(
                src_art, conv, dst_art, smca_ref, cls_smc, arch_smc,
                spd, f'TWFC_SMC_SMA_{art_idx}_{stats["smcs"]}',
                actor_scale=a_scale, actor_s3d=a_s3d,
                actor_hid=a_hid, actor_collide=a_col, actor_block=a_blk,
            )
            if not dst_smc_ref:
                continue
            dst_smc_refs.append(dst_smc_ref)
            dst_matrices.extend(mat_bytes)
            stats['smcs'] += 1
            stats['smas'] += 1
        if not dst_smc_refs:
            continue
        abuf = bytearray(struct.pack('<i', 0))
        abuf.extend(write_prop_array(
            dst_art,
            'StaticMeshComponents',
            struct.pack(f'<I{len(dst_smc_refs)}i', len(dst_smc_refs), *dst_smc_refs),
        ))
        abuf.extend(write_prop_none(dst_art))
        abuf.extend(dst_matrices)
        dst_art.exports[smca_ref - 1].data = bytes(abuf)
        created.append(smca_ref)
        stats['smcas'] += 1
    return created


def get_level_actors(pkg: UPKPackage, level_ref: int) -> List[int]:
    exp = pkg.exports[level_ref - 1]
    d = exp.data
    p, _ = parse_props(pkg, d, 4)
    _, cnt = struct.unpack_from('<iI', d, p)
    return list(struct.unpack_from(f'<{cnt}i', d, p + 8))


def patch_level_actors(pkg: UPKPackage, level_ref: int, new_actors: List[int]) -> None:
    """Replace PersistentLevel's TTransArray<AActor*> Actors array in-place."""
    exp = pkg.exports[level_ref - 1]
    d = exp.data
    p, _ = parse_props(pkg, d, 4)
    owner, old_cnt = struct.unpack_from('<iI', d, p)
    after_actors = p + 8 + old_cnt * 4
    new_data = bytearray(d[:p])
    new_data.extend(struct.pack('<iI', owner, len(new_actors)))
    if new_actors:
        new_data.extend(struct.pack(f'<{len(new_actors)}i', *new_actors))
    new_data.extend(d[after_actors:])
    exp.data = bytes(new_data)


def wipe_donor_level_geometry(pkg: UPKPackage) -> None:
    """
    Completely remove donor TFOC BSP geometry and baked Havok/PhysX world caches from PersistentLevel:
    1. Replace PersistentLevel.Model with a valid empty 136-byte TFOC UModel.
    2. Set ModelComponents.Num = 0 and CachedPhysBSPData / CachedPhysSMDataMap / CachedPhysSMDataStore = 0,0,0.
    """
    pl_ref = pkg.find_export('PersistentLevel', 'Level')
    if pl_ref is None:
        return
    m_ref = pkg.find_export('Model', 'Model', outer=pl_ref)
    if m_ref is None:
        return

    # 1. Replace PersistentLevel.Model with empty 136-byte TFOC Model cloned from a donor BRUSH Model
    empty_template = None
    for e in pkg.exports:
        if pkg.export_class_name(e) == 'Model' and 100 <= len(e.data) <= 200:
            empty_template = e.data
            break
    pl_model = pkg.exports[m_ref - 1]
    if empty_template is not None:
        # Preserve original 4-byte NetIndex from PersistentLevel.Model
        pl_model.data = pl_model.data[:4] + empty_template[4:]

    # 2. Zero out ModelComponents and baked PhysSections 1/2/3 in PersistentLevel binary tail
    pl_exp = pkg.exports[pl_ref - 1]
    d = pl_exp.data
    p, _ = parse_props(pkg, d, 4)
    _, acnt = struct.unpack_from('<iI', d, p)
    after_actors = p + 8 + acnt * 4
    moff = d.find(struct.pack('<i', m_ref), after_actors, min(len(d), after_actors + 512))
    if moff < 0:
        return

    mc_cnt = struct.unpack_from('<I', d, moff + 4)[0]
    after_mc = moff + 8 + mc_cnt * 4
    pos = after_mc

    # Preserve GameSequences (TArray<USequence*>, e.g. [1, Main_Sequence])
    gs_cnt = struct.unpack_from('<I', d, pos)[0]
    after_gs = pos + 4 + gs_cnt * 4
    pos = after_gs

    # Skip Section 1 (CachedPhysBSPData: uint32 elem_size=1, uint32 byte_count, bytes)
    bsp_es, bsp_cnt = struct.unpack_from('<2I', d, pos)
    pos += 8 + bsp_es * bsp_cnt

    # Skip Section 2 (CachedPhysSMDataMap) + Section 3 (CachedPhysSMDataStore)
    after_sec3 = pos
    if pos + 8 <= len(d):
        cand_map = struct.unpack_from('<I', d, pos)[0]
        if cand_map <= 5000 and pos + 4 + cand_map * 20 + 4 <= len(d):
            p2 = pos + 4 + cand_map * 20
            cand_st = struct.unpack_from('<I', d, p2)[0]
            if cand_st == cand_map:
                p3 = p2 + 4
                try:
                    for _ in range(cand_st):
                        ic = struct.unpack_from('<I', d, p3)[0]
                        p3 += 4
                        for _ in range(ic):
                            es, nb = struct.unpack_from('<2I', d, p3)
                            p3 += 8 + es * nb
                    if p3 <= len(d):
                        after_sec3 = p3
                except Exception:
                    pass

    new_pl = bytearray(d[:moff + 4])  # keep through Model ref
    new_pl.extend(struct.pack('<I', 0))  # ModelComponents.Num = 0
    new_pl.extend(d[after_mc:after_gs])  # preserve GameSequences
    new_pl.extend(struct.pack('<2I', 1, 0))  # empty CachedPhysBSPData (elem_size=1, count=0)
    new_pl.extend(struct.pack('<2I', 0, 0))  # empty CachedPhysSMDataMap, CachedPhysSMDataStore
    new_pl.extend(d[after_sec3:])
    pl_exp.data = bytes(new_pl)


def extract_actor_loc_rot(pkg: UPKPackage, exp_ref: int) -> Tuple[Tuple[float, float, float], Tuple[int, int, int]]:
    exp = pkg.exports[exp_ref - 1]
    start = find_props_start(pkg, exp.data)
    _, props = parse_props(pkg, exp.data, start)
    pd = props_to_dict(props)
    loc = read_fvec(pd['Location'][3], pkg.big_endian) if 'Location' in pd else (0.0, 0.0, 0.0)
    rot = read_frot(pd['Rotation'][3], pkg.big_endian) if 'Rotation' in pd else (0, 0, 0)
    return loc, rot


def _write_prop_passthrough(pkg: UPKPackage, nm: str, tn: str, sn: Optional[str], ai: int, raw) -> bytes:
    if tn == 'StructProperty':
        return write_prop_struct(pkg, nm, sn, raw, ai)
    if tn == 'ArrayProperty':
        return write_prop_array(pkg, nm, raw, ai)
    if tn == 'ObjectProperty':
        return write_prop_obj(pkg, nm, struct.unpack_from('<i', raw, 0)[0], ai)
    if tn == 'BoolProperty':
        return write_prop_bool(pkg, nm, bool(raw), ai)
    if tn == 'FloatProperty':
        return write_prop_float(pkg, nm, struct.unpack_from('<f', raw, 0)[0], ai)
    if tn == 'IntProperty':
        return write_prop_int(pkg, nm, struct.unpack_from('<i', raw, 0)[0], ai)
    if tn == 'NameProperty':
        ni, nnum = struct.unpack_from('<ii', raw, 0)
        return write_prop_name(pkg, nm, pkg.names[ni][0], nnum, ai)
    return struct.pack('<6i', pkg.add_name(nm), 0, pkg.add_name(tn), 0, len(raw), ai) + raw


def patch_actor_loc_rot(
    pkg: UPKPackage,
    exp_ref: int,
    loc: Tuple[float, float, float],
    rot: Optional[Tuple[int, int, int]] = None,
    hidden: Optional[bool] = None,
    extra_center_point: bool = False,
) -> None:
    """Patch Location (and optionally Rotation, bHidden, _CenterPoint) on an existing TFOC actor export."""
    exp = pkg.exports[exp_ref - 1]
    start = find_props_start(pkg, exp.data)
    tail_pos, props = parse_props(pkg, exp.data, start)
    tail = exp.data[tail_pos:]
    buf = bytearray(exp.data[:start])
    has_loc = False
    has_rot = False
    has_hid = False
    has_cp = False
    for nm, tn, sn, ai, raw in props:
        if nm == 'Location' and tn == 'StructProperty':
            buf.extend(write_prop_struct(pkg, 'Location', 'Vector', struct.pack('<3f', *loc), ai))
            has_loc = True
        elif nm == 'Rotation' and tn == 'StructProperty' and rot is not None:
            buf.extend(write_prop_struct(pkg, 'Rotation', 'Rotator', struct.pack('<3i', *rot), ai))
            has_rot = True
        elif nm == 'bHidden' and tn == 'BoolProperty' and hidden is not None:
            buf.extend(write_prop_bool(pkg, 'bHidden', hidden, ai))
            has_hid = True
        elif nm == '_CenterPoint' and tn == 'StructProperty' and extra_center_point:
            buf.extend(write_prop_struct(pkg, '_CenterPoint', 'Vector', struct.pack('<3f', *loc), ai))
            has_cp = True
        else:
            buf.extend(_write_prop_passthrough(pkg, nm, tn, sn, ai, raw))
    if not has_loc:
        buf.extend(write_prop_struct(pkg, 'Location', 'Vector', struct.pack('<3f', *loc)))
    if rot is not None and not has_rot:
        buf.extend(write_prop_struct(pkg, 'Rotation', 'Rotator', struct.pack('<3i', *rot)))
    if hidden is not None and not has_hid:
        buf.extend(write_prop_bool(pkg, 'bHidden', hidden))
    if extra_center_point and not has_cp:
        buf.extend(write_prop_struct(pkg, '_CenterPoint', 'Vector', struct.pack('<3f', *loc)))
    buf.extend(write_prop_none(pkg))
    buf.extend(tail)
    exp.data = bytes(buf)


def _rotator_from_dir_matrix(mat16: Tuple[float, ...]) -> Tuple[int, int, int]:
    """Convert UE3 LightComponent WorldMatrix X-axis (light forward direction) to UE3 Rotator."""
    fx, fy, fz = mat16[0], mat16[1], mat16[2]
    n = math.sqrt(fx * fx + fy * fy + fz * fz)
    if n < 1e-6:
        return (-8192, 0, 0)
    fx, fy, fz = fx / n, fy / n, fz / n
    yaw = int(round(math.atan2(fy, fx) * 32768.0 / math.pi))
    horiz = math.sqrt(fx * fx + fy * fy)
    pitch = int(round(math.atan2(fz, horiz) * 32768.0 / math.pi))
    return (pitch, yaw, 0)


def _port_twfc_lighting(src_pkgs: List[UPKPackage], dst_art: UPKPackage) -> Tuple[int, Optional[int]]:
    """
    Extract TWFC PointLightComponent/SpotLightComponent, DirectionalLightComponent,
    and HeightFogComponent across src_pkgs and write them cleanly into dst_art.
    Returns (num_lights_ported, slca_actor_ref_to_keep).
    """
    twfc_lights = []  # (mat16, radius, brightness, color4)
    best_dir = None   # (br, mat16, color4)
    best_fog = None   # (dens, height, color4)

    for src in src_pkgs:
        en = '>' if src.big_endian else '<'
        slca_map = {}  # lc_ref -> mat16
        for e in src.exports:
            if src.export_class_name(e) != 'StaticLightCollectionActor':
                continue
            ep, pr = parse_props(src, e.data, find_props_start(src, e.data))
            pd = props_to_dict(pr)
            if 'LightComponents' not in pd:
                continue
            arr = pd['LightComponents'][3]
            cnt = struct.unpack_from(en + 'I', arr, 0)[0]
            refs = struct.unpack_from(en + f'{cnt}i', arr, 4)
            for idx_l, r in enumerate(refs):
                if r > 0 and ep + (idx_l + 1) * 64 <= len(e.data):
                    slca_map[r] = struct.unpack_from(en + '16f', e.data, ep + idx_l * 64)

        for i, e in enumerate(src.exports):
            cn = src.export_class_name(e)
            if cn in ('PointLightComponent', 'SpotLightComponent'):
                _, pr = parse_props(src, e.data, find_props_start(src, e.data))
                pd = props_to_dict(pr)
                mat16 = slca_map.get(i + 1)
                if mat16 is None and 'CachedParentToWorld' in pd and len(pd['CachedParentToWorld'][3]) == 64:
                    mat16 = struct.unpack_from(en + '16f', pd['CachedParentToWorld'][3], 0)
                if mat16 is None:
                    continue
                rad = struct.unpack_from(en + 'f', pd['Radius'][3], 0)[0] if 'Radius' in pd else 1024.0
                br = struct.unpack_from(en + 'f', pd['Brightness'][3], 0)[0] if 'Brightness' in pd else 1.0
                if not (rad > 16.0 and br > 0.01):
                    continue
                col4 = pd['LightColor'][3][:4] if ('LightColor' in pd and isinstance(pd['LightColor'][3], bytes) and len(pd['LightColor'][3]) >= 4) else b'\xff\xff\xff\x00'
                twfc_lights.append((mat16, min(float(rad), 24000.0), min(float(br) * 1.25, 25.0), col4))
            elif cn == 'DirectionalLightComponent':
                _, pr = parse_props(src, e.data, find_props_start(src, e.data))
                pd = props_to_dict(pr)
                br = struct.unpack_from(en + 'f', pd['Brightness'][3], 0)[0] if 'Brightness' in pd else 1.0
                mat16 = slca_map.get(i + 1)
                if mat16 is None and 'CachedParentToWorld' in pd and len(pd['CachedParentToWorld'][3]) == 64:
                    mat16 = struct.unpack_from(en + '16f', pd['CachedParentToWorld'][3], 0)
                col4 = pd['LightColor'][3][:4] if ('LightColor' in pd and isinstance(pd['LightColor'][3], bytes) and len(pd['LightColor'][3]) >= 4) else b'\xd0\xdf\xea\x00'
                if best_dir is None or br > best_dir[0]:
                    best_dir = (float(br), mat16, col4)
            elif cn == 'HeightFogComponent':
                _, pr = parse_props(src, e.data, find_props_start(src, e.data))
                pd = props_to_dict(pr)
                dens = struct.unpack_from(en + 'f', pd['Density'][3], 0)[0] if 'Density' in pd else 0.00005
                h = struct.unpack_from(en + 'f', pd['Height'][3], 0)[0] if 'Height' in pd else 0.0
                col4 = pd['LightColor'][3][:4] if ('LightColor' in pd and isinstance(pd['LightColor'][3], bytes) and len(pd['LightColor'][3]) >= 4) else b'\xca\x93\x71\x00'
                if best_fog is None or dens > best_fog[0]:
                    best_fog = (float(dens), float(h), col4)

    # 1. Patch DominantDirectionalLight & Component
    if best_dir is not None:
        br, mat16, col4 = best_dir
        dir_rot = _rotator_from_dir_matrix(mat16) if mat16 else None
        for i, e in enumerate(dst_art.exports):
            cn = dst_art.export_class_name(e)
            if cn == 'DominantDirectionalLight' and dir_rot is not None:
                patch_actor_loc_rot(dst_art, i + 1, (0.0, 0.0, 10000.0), dir_rot)
            elif cn == 'DominantDirectionalLightComponent':
                st = find_props_start(dst_art, e.data)
                tp, props = parse_props(dst_art, e.data, st)
                tail = e.data[tp:]
                buf = bytearray(e.data[:st])
                saw_br = saw_col = saw_hm = False
                for nm, tn, sn, ai, raw in props:
                    if nm == 'Brightness' and tn == 'FloatProperty':
                        buf.extend(write_prop_float(dst_art, 'Brightness', max(2.2, min(br * 1.25, 6.0)), ai))
                        saw_br = True
                    elif nm == 'LightColor' and tn == 'StructProperty':
                        buf.extend(write_prop_struct(dst_art, 'LightColor', 'Color', col4, ai))
                        saw_col = True
                    elif nm == 'bHasLightEverBeenBuiltIntoLightMap' and tn == 'BoolProperty':
                        buf.extend(write_prop_bool(dst_art, 'bHasLightEverBeenBuiltIntoLightMap', False, ai))
                        saw_hm = True
                    elif nm == 'CastDynamicShadows' and tn == 'BoolProperty':
                        buf.extend(write_prop_bool(dst_art, 'CastDynamicShadows', True, ai))
                    elif nm == 'LightAffectsClassification':
                        continue
                    else:
                        buf.extend(_write_prop_passthrough(dst_art, nm, tn, sn, ai, raw))
                if not saw_br:
                    buf.extend(write_prop_float(dst_art, 'Brightness', max(1.8, min(br * 1.15, 6.0))))
                if not saw_col:
                    buf.extend(write_prop_struct(dst_art, 'LightColor', 'Color', col4))
                if not saw_hm:
                    buf.extend(write_prop_bool(dst_art, 'bHasLightEverBeenBuiltIntoLightMap', False))
                buf.extend(write_prop_none(dst_art))
                buf.extend(tail)
                e.data = bytes(buf)

    # 2. Patch HeightFog cleanly
    if best_fog is not None:
        dens, fh, col4 = best_fog
        safe_dens = min(0.00014, max(0.00003, dens * 0.9))
        for e in dst_art.exports:
            cn = dst_art.export_class_name(e)
            if cn in ('ExponentialHeightFogComponent', 'HeightFogComponent'):
                st = find_props_start(dst_art, e.data)
                tp, props = parse_props(dst_art, e.data, st)
                tail = e.data[tp:]
                buf = bytearray(e.data[:st])
                for nm, tn, sn, ai, raw in props:
                    if nm in ('FogDensity', 'Density') and tn == 'FloatProperty':
                        buf.extend(write_prop_float(dst_art, nm, safe_dens, ai))
                    elif nm in ('FogHeight', 'Height') and tn == 'FloatProperty':
                        buf.extend(write_prop_float(dst_art, nm, fh, ai))
                    elif nm in ('OppositeLightColor', 'LightInscatteringColor', 'LightColor') and tn == 'StructProperty':
                        buf.extend(write_prop_struct(dst_art, nm, 'Color', col4, ai))
                    else:
                        buf.extend(_write_prop_passthrough(dst_art, nm, tn, sn, ai, raw))
                buf.extend(write_prop_none(dst_art))
                buf.extend(tail)
                e.data = bytes(buf)

    # 3. Repopulate StaticLightCollectionActor with dynamic non-shadow PointLightComponents
    slca_ref = dst_art.find_export('StaticLightCollectionActor', 'StaticLightCollectionActor')
    if slca_ref is None:
        for i, e in enumerate(dst_art.exports):
            if dst_art.export_class_name(e) == 'StaticLightCollectionActor':
                slca_ref = i + 1
                break
    if slca_ref is None or not twfc_lights:
        return 0, slca_ref, []

    plc_cls = dst_art.find_import('PointLightComponent', 'Class')
    plc_arch = dst_art.find_import('PointLightComponent0', 'PointLightComponent') or 0
    if plc_cls is None:
        return 0, None, []
    for e in dst_art.exports:
        if dst_art.export_class_name(e) == 'PointLightComponent' and e.archetype_index != 0:
            plc_arch = e.archetype_index
            break

    # Keep up to 220 most impactful lights (largest radius * brightness) for solid 90fps VR perf
    twfc_lights.sort(key=lambda x: x[1] * x[2], reverse=True)
    twfc_lights = twfc_lights[:220]

    new_lc_refs = []
    lc_mats = bytearray()
    for idx_l, (mat16, rad, br, col4) in enumerate(twfc_lights):
        guid = hashlib.md5(f'TWFC_PLC_{idx_l}_{mat16[12]:.1f}_{mat16[13]:.1f}'.encode()).digest()
        mat_bytes = struct.pack('<16f', *mat16)
        lbuf = bytearray(struct.pack('<2i', 0, 0))
        lbuf.extend(write_prop_float(dst_art, 'Radius', rad))
        lbuf.extend(write_prop_float(dst_art, 'FalloffExponent', 2.0))
        lbuf.extend(write_prop_struct(dst_art, 'CachedParentToWorld', 'Matrix', mat_bytes))
        lbuf.extend(write_prop_struct(dst_art, 'LightGuid', 'Guid', guid))
        lbuf.extend(write_prop_float(dst_art, 'Brightness', br))
        lbuf.extend(write_prop_struct(dst_art, 'LightColor', 'Color', col4))
        lbuf.extend(write_prop_bool(dst_art, 'CastShadows', False))
        lbuf.extend(write_prop_bool(dst_art, 'CastStaticShadows', False))
        lbuf.extend(write_prop_bool(dst_art, 'CastDynamicShadows', False))
        lbuf.extend(write_prop_bool(dst_art, 'bHasLightEverBeenBuiltIntoLightMap', False))
        lbuf.extend(write_prop_bool(dst_art, 'bForceDynamicLight', True))
        lbuf.extend(write_prop_none(dst_art))
        lbuf.extend(b'\x00' * 8)

        lref = dst_art.add_export(
            class_index=plc_cls,
            super_index=0,
            outer_index=slca_ref,
            obj_name=f'TWFC_PLC_{idx_l}',
            archetype_index=plc_arch,
            object_flags=0x0007000100000000,
            data=bytes(lbuf),
        )
        new_lc_refs.append(lref)
        lc_mats.extend(mat_bytes)

    # Add dynamic SkyLightComponent in SLCA (matches TFOC MP_Array_ART_m) so shaded ceilings & overhangs get bounce fill
    eng_imp = dst_art.find_import('Engine', 'Package')
    if eng_imp:
        sky_cls = dst_art.find_import('SkyLightComponent', 'Class')
        if sky_cls is None:
            sky_cls = dst_art.add_import('Core', 'Class', eng_imp, 'SkyLightComponent')
        def_sky = dst_art.find_import('Default__SkyLight', 'SkyLight')
        if def_sky is None:
            def_sky = dst_art.add_import('Engine', 'SkyLight', eng_imp, 'Default__SkyLight')
        sky_arch = dst_art.find_import('SkyLightComponent0', 'SkyLightComponent')
        if sky_arch is None and def_sky:
            sky_arch = dst_art.add_import('Engine', 'SkyLightComponent', def_sky, 'SkyLightComponent0')
        if sky_cls and sky_arch:
            sbuf_l = bytearray(struct.pack('<2i', 0, 0))
            sbuf_l.extend(write_prop_float(dst_art, 'Brightness', 0.70))
            sbuf_l.extend(write_prop_struct(dst_art, 'LightColor', 'Color', b'\xe4\xec\xf8\xff'))
            sbuf_l.extend(write_prop_float(dst_art, 'LowerBrightness', 0.65))
            sbuf_l.extend(write_prop_struct(dst_art, 'LowerColor', 'Color', b'\x98\xa8\xbe\xff'))
            sbuf_l.extend(write_prop_bool(dst_art, 'bEnabled', True))
            sbuf_l.extend(write_prop_none(dst_art))
            sbuf_l.extend(b'\x00' * 8)
            sky_ref = dst_art.add_export(
                class_index=sky_cls,
                super_index=0,
                outer_index=slca_ref,
                obj_name='TWFC_SkyLight_0',
                archetype_index=sky_arch,
                object_flags=0x0007000100000000,
                data=bytes(sbuf_l),
            )
            new_lc_refs.append(sky_ref)
            lc_mats.extend(struct.pack('<16f', 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0))

    slca_exp = dst_art.exports[slca_ref - 1]
    sbuf = bytearray(struct.pack('<i', 0))
    sbuf.extend(write_prop_array(dst_art, 'LightComponents', struct.pack(f'<I{len(new_lc_refs)}i', len(new_lc_refs), *new_lc_refs)))
    sbuf.extend(write_prop_none(dst_art))
    sbuf.extend(lc_mats)
    slca_exp.data = bytes(sbuf)

    # 4. Also spawn standalone SkyLight + spatially distributed PointLight actors in PersistentLevel
    # (StaticLightCollectionActor in UE3 only feeds baked lightmaps; real ALight actors in Level.Actors dynamically light ceilings & shaded rooms!)
    extra_light_actors: List[int] = []
    pl_ref = dst_art.find_export('PersistentLevel', 'Level')
    if pl_ref and eng_imp:
        sky_actor_cls = dst_art.find_import('SkyLight', 'Class')
        if sky_actor_cls is None:
            sky_actor_cls = dst_art.add_import('Core', 'Class', eng_imp, 'SkyLight')
        sky_cls = dst_art.find_import('SkyLightComponent', 'Class')
        def_sky = dst_art.find_import('Default__SkyLight', 'SkyLight')
        sky_arch = dst_art.find_import('SkyLightComponent0', 'SkyLightComponent')
        if sky_actor_cls and sky_cls and sky_arch and def_sky:
            sa_ref = dst_art.add_export(
                class_index=sky_actor_cls, super_index=0, outer_index=pl_ref,
                obj_name='TWFC_DynSkyLight', archetype_index=def_sky,
                object_flags=0x0007000100000000, data=b'',
            )
            sc_buf = bytearray(struct.pack('<2i', 0, 0))
            sc_buf.extend(write_prop_float(dst_art, 'Brightness', 0.65))
            sc_buf.extend(write_prop_struct(dst_art, 'LightColor', 'Color', b'\xe4\xec\xf8\xff'))
            sc_buf.extend(write_prop_float(dst_art, 'LowerBrightness', 0.70))
            sc_buf.extend(write_prop_struct(dst_art, 'LowerColor', 'Color', b'\xa8\xb8\xd0\xff'))
            sc_buf.extend(write_prop_bool(dst_art, 'bEnabled', True))
            sc_buf.extend(write_prop_none(dst_art))
            sc_buf.extend(b'\x00' * 8)
            sc_ref = dst_art.add_export(
                class_index=sky_cls, super_index=0, outer_index=sa_ref,
                obj_name='TWFC_DynSkyLight_LC', archetype_index=sky_arch,
                object_flags=0x0007000100000000, data=bytes(sc_buf),
            )
            sa_buf = bytearray(struct.pack('<i', -1))
            sa_buf.extend(write_prop_obj(dst_art, 'LightComponent', sc_ref))
            sa_buf.extend(write_prop_struct(dst_art, 'Location', 'Vector', struct.pack('<3f', 0.0, 0.0, 500.0)))
            sa_buf.extend(write_prop_none(dst_art))
            dst_art.exports[sa_ref - 1].data = bytes(sa_buf)
            extra_light_actors.append(sa_ref)

        pl_actor_cls = dst_art.find_import('PointLight', 'Class')
        if pl_actor_cls is None:
            pl_actor_cls = dst_art.add_import('Core', 'Class', eng_imp, 'PointLight')
        def_pl = dst_art.find_import('Default__PointLight', 'PointLight')
        if def_pl is None:
            def_pl = dst_art.add_import('Engine', 'PointLight', eng_imp, 'Default__PointLight')
        if pl_actor_cls and plc_cls and plc_arch and def_pl:
            # Pick up to 48 spatially separated PointLights (min ~800uu spacing first, then remaining highest impact)
            chosen_pls = []
            for item in twfc_lights:
                lx, ly, lz = item[0][12], item[0][13], item[0][14]
                if all((lx - c[0][12])**2 + (ly - c[0][13])**2 + (lz - c[0][14])**2 > 850.0**2 for c in chosen_pls):
                    chosen_pls.append(item)
                    if len(chosen_pls) >= 48:
                        break
            for d_idx, (mat16, rad, br, col4) in enumerate(chosen_pls):
                lx, ly, lz = mat16[12], mat16[13], mat16[14]
                pa_ref = dst_art.add_export(
                    class_index=pl_actor_cls, super_index=0, outer_index=pl_ref,
                    obj_name=f'TWFC_DynPointLight_{d_idx}', archetype_index=def_pl,
                    object_flags=0x0007000100000000, data=b'',
                )
                unit_m = struct.pack('<16f', 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, lx, ly, lz, 1.0)
                guid = hashlib.md5(f'TWFC_DPL_{d_idx}_{lx:.1f}_{ly:.1f}'.encode()).digest()
                pc_buf = bytearray(struct.pack('<2i', 0, 0))
                pc_buf.extend(write_prop_float(dst_art, 'Radius', min(max(rad, 600.0), 4500.0)))
                pc_buf.extend(write_prop_float(dst_art, 'FalloffExponent', 2.0))
                pc_buf.extend(write_prop_struct(dst_art, 'CachedParentToWorld', 'Matrix', unit_m))
                pc_buf.extend(write_prop_struct(dst_art, 'LightGuid', 'Guid', guid))
                pc_buf.extend(write_prop_float(dst_art, 'Brightness', min(max(br, 1.5), 5.0)))
                pc_buf.extend(write_prop_struct(dst_art, 'LightColor', 'Color', col4))
                pc_buf.extend(write_prop_bool(dst_art, 'CastShadows', False))
                pc_buf.extend(write_prop_bool(dst_art, 'CastStaticShadows', False))
                pc_buf.extend(write_prop_bool(dst_art, 'CastDynamicShadows', False))
                pc_buf.extend(write_prop_bool(dst_art, 'bHasLightEverBeenBuiltIntoLightMap', False))
                pc_buf.extend(write_prop_bool(dst_art, 'bForceDynamicLight', True))
                pc_buf.extend(write_prop_none(dst_art))
                pc_buf.extend(b'\x00' * 8)
                pc_ref = dst_art.add_export(
                    class_index=plc_cls, super_index=0, outer_index=pa_ref,
                    obj_name=f'TWFC_DynPointLightLC_{d_idx}', archetype_index=plc_arch,
                    object_flags=0x0007000100000000, data=bytes(pc_buf),
                )
                pa_buf = bytearray(struct.pack('<i', -1))
                pa_buf.extend(write_prop_obj(dst_art, 'LightComponent', pc_ref))
                pa_buf.extend(write_prop_struct(dst_art, 'Location', 'Vector', struct.pack('<3f', lx, ly, lz)))
                pa_buf.extend(write_prop_none(dst_art))
                dst_art.exports[pa_ref - 1].data = bytes(pa_buf)
                extra_light_actors.append(pa_ref)

    return len(new_lc_refs), slca_ref, extra_light_actors


def soften_donor_fog(pkg: UPKPackage) -> None:
    """Lower donor ExponentialHeightFog density so TWFC maps keep crisp long-range sightlines."""
    for e in pkg.exports:
        if pkg.export_class_name(e) == 'ExponentialHeightFogComponent':
            start = find_props_start(pkg, e.data)
            tail_pos, props = parse_props(pkg, e.data, start)
            tail = e.data[tail_pos:]
            buf = bytearray(e.data[:start])
            for nm, tn, sn, ai, raw in props:
                if nm == 'FogDensity' and tn == 'FloatProperty':
                    buf.extend(write_prop_float(pkg, 'FogDensity', 0.00012, ai))
                else:
                    buf.extend(_write_prop_passthrough(pkg, nm, tn, sn, ai, raw))
            buf.extend(write_prop_none(pkg))
            buf.extend(tail)
            e.data = bytes(buf)


def patch_world_killz(pkg: UPKPackage, kill_z: float) -> None:
    wi_ref = pkg.find_export('TnWorldInfo', 'TnWorldInfo')
    if wi_ref is None:
        for i, e in enumerate(pkg.exports):
            if pkg.export_class_name(e) == 'TnWorldInfo':
                wi_ref = i + 1
                break
    if wi_ref is None:
        return
    exp = pkg.exports[wi_ref - 1]
    start = find_props_start(pkg, exp.data)
    tail_pos, props = parse_props(pkg, exp.data, start)
    tail = exp.data[tail_pos:]
    buf = bytearray(exp.data[:start])
    wrote = False
    for nm, tn, sn, ai, raw in props:
        if nm == 'KillZ' and tn == 'FloatProperty':
            buf.extend(write_prop_float(pkg, 'KillZ', kill_z, ai))
            wrote = True
        else:
            buf.extend(_write_prop_passthrough(pkg, nm, tn, sn, ai, raw))
    if not wrote:
        buf.extend(write_prop_float(pkg, 'KillZ', kill_z))
    buf.extend(write_prop_none(pkg))
    buf.extend(tail)
    exp.data = bytes(buf)


def _emit_tfoc_smc(
    dst_art: UPKPackage,
    outer_smca: int,
    cls_smc: int,
    arch_smc: int,
    name: str,
    sm_dst_ref: int,
    mat_override_refs: Optional[List[int]] = None,
    hidden_game: bool = False,
    collide: bool = True,
    block: bool = True,
    block_zero: bool = True,
    block_non_zero: bool = True,
    block_rb: bool = True,
    scale3d: Optional[Tuple[float, float, float]] = None,
    cast_shadow: bool = True,
) -> int:
    cbuf = bytearray(struct.pack('<2i', 0, 0))
    cbuf.extend(write_prop_obj(dst_art, 'StaticMesh', sm_dst_ref))
    if mat_override_refs:
        mcnt = len(mat_override_refs)
        cbuf.extend(write_prop_array(dst_art, 'Materials', struct.pack(f'<I{mcnt}i', mcnt, *mat_override_refs)))
    if scale3d is not None and (abs(scale3d[0] - 1.0) > 1e-4 or abs(scale3d[1] - 1.0) > 1e-4 or abs(scale3d[2] - 1.0) > 1e-4):
        cbuf.extend(write_prop_struct(dst_art, 'Scale3D', 'Vector', struct.pack('<3f', *scale3d)))
    cbuf.extend(write_prop_bool(dst_art, 'bAcceptsLights', True))
    cbuf.extend(write_prop_bool(dst_art, 'bAcceptsDynamicLights', True))
    cbuf.extend(write_prop_bool(dst_art, 'bForceDirectLightMap', False))
    cbuf.extend(write_prop_bool(dst_art, 'bUsePrecomputedShadows', False))
    if not cast_shadow:
        cbuf.extend(write_prop_bool(dst_art, 'CastShadow', False))
    # Only emit explicit False overrides; default StaticMeshComponent0 has full collision enabled!
    if not collide:
        cbuf.extend(write_prop_bool(dst_art, 'CollideActors', False))
    if not block:
        cbuf.extend(write_prop_bool(dst_art, 'BlockActors', False))
    if not block_zero:
        cbuf.extend(write_prop_bool(dst_art, 'BlockZeroExtent', False))
    if not block_non_zero:
        cbuf.extend(write_prop_bool(dst_art, 'BlockNonZeroExtent', False))
    if not block_rb:
        cbuf.extend(write_prop_bool(dst_art, 'BlockRigidBody', False))
    if hidden_game:
        cbuf.extend(write_prop_bool(dst_art, 'HiddenGame', True))
    cbuf.extend(write_prop_none(dst_art))
    cbuf.extend(struct.pack('<BI', 1, 0) + b'\x00' * 16)

    return dst_art.add_export(
        class_index=cls_smc,
        super_index=0,
        outer_index=outer_smca,
        obj_name=name,
        archetype_index=arch_smc,
        object_flags=0x0007000400000400,
        data=bytes(cbuf),
    )


def inject_twfc_art(
    src_art_paths: List[str],
    dst_art: UPKPackage,
    tfc: TFCIndex,
    src_base: Optional[UPKPackage] = None,
    max_tex_dim: int = 512,
) -> Dict[str, int]:
    """
    Wipe donor BSP/Havok geometry and inject ALL TWFC StaticMeshCollectionActors,
    standalone StaticMeshActors, BSP UModel geometry, and BlockingVolumes.
    """
    wipe_donor_level_geometry(dst_art)
    soften_donor_fog(dst_art)

    pl_ref = dst_art.find_export('PersistentLevel', 'Level')
    if pl_ref is None:
        raise RuntimeError('PersistentLevel not found in donor ART package')

    DROP_ART_CLASSES = {
        'StaticMeshCollectionActor',
        'ModelComponent',
        'BRUSH',
        'Terrain',
    }
    HIDE_ART_CLASSES = {
        'StaticInterpActor',
        'InterpActor',
        'Emitter',
        'LensFlareSource',
        'TnStaticDestructibleActor',
        'StaticMeshActor',
    }
    src_pkgs = [UPKPackage.load(p) for p in src_art_paths]
    num_lights, keep_slca, extra_light_actors = _port_twfc_lighting(src_pkgs, dst_art)

    old_actors = get_level_actors(dst_art, pl_ref)
    new_actors = []
    for aref in old_actors:
        if aref <= 0:
            new_actors.append(aref)
            continue
        cn = dst_art.export_class_name(dst_art.exports[aref - 1])
        if cn == 'StaticLightCollectionActor':
            if aref == keep_slca:
                new_actors.append(aref)
            continue
        if cn in DROP_ART_CLASSES:
            continue
        if cn in HIDE_ART_CLASSES:
            patch_actor_loc_rot(dst_art, aref, (0.0, 0.0, -500000.0), hidden=True)
        new_actors.append(aref)

    cls_smca = dst_art.find_import('StaticMeshCollectionActor', 'Class')
    cls_smc = dst_art.find_import('StaticMeshComponent', 'Class')
    arch_smca = 0
    arch_smc = 0
    for e in dst_art.exports:
        cn = dst_art.export_class_name(e)
        if cn == 'StaticMeshCollectionActor' and arch_smca == 0:
            arch_smca = e.archetype_index
        elif cn == 'StaticMeshComponent' and arch_smc == 0:
            arch_smc = e.archetype_index

    stats = {
        'smcas': 0, 'smcs': 0, 'smas': 0, 'bsp_meshes': 0, 'blk_meshes': 0,
        'tex_ext': 0, 'tex_inl': 0, 'mat_ts': 0, 'mat_tpv': 0, 'mat_fb': 0,
        'bs_conv': 0, 'bs_gen': 0, 'lights': num_lights,
    }

    last_conv = None
    for art_idx, src_art in enumerate(src_pkgs):
        conv = AssetConverter(src_art, dst_art, tfc, max_tex_dim=max_tex_dim)
        last_conv = conv
        be = src_art.big_endian
        en = '>' if be else '<'

        # 1. StaticMeshCollectionActors
        for e in src_art.exports:
            if src_art.export_class_name(e) != 'StaticMeshCollectionActor':
                continue
            p, props = parse_props(src_art, e.data, 4)
            pd = props_to_dict(props)
            if 'StaticMeshComponents' not in pd:
                continue
            arr = pd['StaticMeshComponents'][3]
            smc_cnt = struct.unpack_from(en + 'I', arr, 0)[0]
            if smc_cnt == 0 or len(e.data) - p < smc_cnt * 64:
                continue
            src_smc_refs = list(struct.unpack_from(en + f'{smc_cnt}i', arr, 4))

            smca_ref = dst_art.add_export(
                class_index=cls_smca,
                super_index=0,
                outer_index=pl_ref,
                obj_name=f'TWFC_SMCA_{art_idx}_{stats["smcas"]}',
                archetype_index=arch_smca,
                object_flags=0x0007000100000000,
                data=b'',
            )

            dst_smc_refs = []
            dst_matrices = bytearray()

            for k, smc_ref in enumerate(src_smc_refs):
                if smc_ref <= 0:
                    continue
                smc_exp = src_art.exports[smc_ref - 1]
                _, sprops = parse_props(src_art, smc_exp.data, 8)
                spd = props_to_dict(sprops)
                dst_smc_ref = _emit_twfc_smc_from_spd(
                    src_art, conv, dst_art, smca_ref, cls_smc, arch_smc,
                    spd, f'TWFC_SMC_{art_idx}_{stats["smcs"]}',
                )
                if not dst_smc_ref:
                    continue
                dst_smc_refs.append(dst_smc_ref)
                stats['smcs'] += 1

                mat_off = p + k * 64
                if be:
                    vals = struct.unpack_from('>16f', e.data, mat_off)
                    dst_matrices.extend(struct.pack('<16f', *vals))
                else:
                    dst_matrices.extend(e.data[mat_off:mat_off + 64])

            if not dst_smc_refs:
                continue

            abuf = bytearray(struct.pack('<i', 0))
            abuf.extend(write_prop_array(dst_art, 'StaticMeshComponents', struct.pack(f'<I{len(dst_smc_refs)}i', len(dst_smc_refs), *dst_smc_refs)))
            abuf.extend(write_prop_none(dst_art))
            abuf.extend(dst_matrices)
            dst_art.exports[smca_ref - 1].data = bytes(abuf)
            new_actors.append(smca_ref)
            stats['smcas'] += 1

        # 1b. Standalone StaticMeshActors -> SMCA batches
        new_actors.extend(_inject_standalone_smas(
            src_art, conv, dst_art, pl_ref,
            cls_smca, arch_smca, cls_smc, arch_smc, art_idx, stats,
        ))

        # 2. BSP UModel floors/walls/ramps -> textured solid StaticMeshes (DefaultMaterial kept hidden with collision)
        bsp_meshes = conv.convert_bsp_model(f'TWFC_BSP_{art_idx}')
        # 3. BlockingVolumes in src_art -> hidden solid collision StaticMesh
        blk_art = conv.convert_blocking_volumes(src_art, f'TWFC_BLK_ART_{art_idx}')
        extra_meshes = list(bsp_meshes)
        if blk_art:
            extra_meshes.append((blk_art, True))

        if extra_meshes:
            bsp_smca = dst_art.add_export(
                class_index=cls_smca,
                super_index=0,
                outer_index=pl_ref,
                obj_name=f'TWFC_BSP_SMCA_{art_idx}',
                archetype_index=arch_smca,
                object_flags=0x0007000100000000,
                data=b'',
            )
            e_refs = []
            e_mats = bytearray()
            for idx_m, (mref, is_hid) in enumerate(extra_meshes):
                smc_r = _emit_tfoc_smc(
                    dst_art, bsp_smca, cls_smc, arch_smc,
                    f'TWFC_BSMC_{art_idx}_{idx_m}',
                    mref, hidden_game=is_hid,
                )
                e_refs.append(smc_r)
                e_mats.extend(_identity_fmatrix())
            abuf = bytearray(struct.pack('<i', 0))
            abuf.extend(write_prop_array(dst_art, 'StaticMeshComponents', struct.pack(f'<I{len(e_refs)}i', len(e_refs), *e_refs)))
            abuf.extend(write_prop_none(dst_art))
            abuf.extend(e_mats)
            dst_art.exports[bsp_smca - 1].data = bytes(abuf)
            new_actors.append(bsp_smca)
            stats['bsp_meshes'] += len(bsp_meshes)
            if blk_art:
                stats['blk_meshes'] += 1

        stats['tex_ext'] += conv.stat_tex_ext
        stats['tex_inl'] += conv.stat_tex_inline
        stats['mat_ts'] += conv.stat_mat_ts
        stats['mat_tpv'] += conv.stat_mat_tpv
        stats['mat_fb'] += conv.stat_mat_fallback
        stats['bs_conv'] += conv.stat_bs_converted
        stats['bs_gen'] += conv.stat_bs_generated

    # 4. BlockingVolumes from src_base
    if src_base is not None and last_conv is not None:
        blk_base = last_conv.convert_blocking_volumes(src_base, 'TWFC_BLK_BASE')
        if blk_base:
            b_smca = dst_art.add_export(
                class_index=cls_smca,
                super_index=0,
                outer_index=pl_ref,
                obj_name='TWFC_BLK_BASE_SMCA',
                archetype_index=arch_smca,
                object_flags=0x0007000100000000,
                data=b'',
            )
            smc_r = _emit_tfoc_smc(
                dst_art, b_smca, cls_smc, arch_smc,
                'TWFC_BLK_BASE_SMC', blk_base, hidden_game=True,
            )
            abuf = bytearray(struct.pack('<i', 0))
            abuf.extend(write_prop_array(dst_art, 'StaticMeshComponents', struct.pack('<Ii', 1, smc_r)))
            abuf.extend(write_prop_none(dst_art))
            abuf.extend(_identity_fmatrix())
            dst_art.exports[b_smca - 1].data = bytes(abuf)
            new_actors.append(b_smca)
            stats['blk_meshes'] += 1

    new_actors.extend(extra_light_actors)
    patch_level_actors(dst_art, pl_ref, new_actors)
    return stats


def _extract_team_idx(pkg: UPKPackage, exp_ref: int) -> int:
    exp = pkg.exports[exp_ref - 1]
    start = find_props_start(pkg, exp.data)
    _, props = parse_props(pkg, exp.data, start)
    pd = props_to_dict(props)
    if 'Team' in pd and len(pd['Team'][3]) >= 8:
        en = '>' if pkg.big_endian else '<'
        ti = struct.unpack_from(en + 'ii', pd['Team'][3], 0)[0]
        if 0 <= ti < len(pkg.names) and 'Decepticon' in pkg.names[ti][0]:
            return 1
    return 0


def build_mp_map(
    twfc_base_path: str,
    twfc_art_paths: List[str],
    out_prefix: str,
    cooked_pc_dir: str = r'TransGame\CookedPC',
    donor_base_path: str = r'TransGame\CookedPC\MP_Launch_BASE_m.xxx',
    donor_art_path: str = r'TransGame\CookedPC\MP_Launch_ART_m.xxx',
    max_tex_dim: int = 512,
) -> None:
    """Build MP_TWFC_<Name>_BASE_m.xxx and MP_TWFC_<Name>_ART_m.xxx."""
    tfc = TFCIndex()
    src_base = UPKPackage.load(twfc_base_path)

    out_art_name = f'{out_prefix}_ART_m'
    out_base_name = f'{out_prefix}_BASE_m'
    out_art_path = os.path.join(cooked_pc_dir, out_art_name + '.xxx')
    out_base_path = os.path.join(cooked_pc_dir, out_base_name + '.xxx')

    # 1. Build ART package
    print(f'[{out_prefix}] Building ART -> {out_art_path}')
    dst_art = UPKPackage.load(donor_art_path)
    st = inject_twfc_art(twfc_art_paths, dst_art, tfc, src_base=src_base, max_tex_dim=max_tex_dim)
    dst_art.save_tfoc(out_art_path)
    print(
        f'[{out_prefix}] ART saved ({os.path.getsize(out_art_path)/(1024*1024):.1f} MB): '
        f'smca={st["smcas"]} smc={st["smcs"]} bsp={st["bsp_meshes"]} blk={st["blk_meshes"]} lights={st["lights"]} | '
        f'tex_ext={st["tex_ext"]} tex_inl={st["tex_inl"]} mat_ts={st["mat_ts"]} mat_tpv={st["mat_tpv"]} fb={st["mat_fb"]} | '
        f'bs_conv={st["bs_conv"]} bs_gen={st["bs_gen"]}'
    )

    # 2. Build BASE package
    print(f'[{out_prefix}] Building BASE -> {out_base_path}')
    dst_base = UPKPackage.load(donor_base_path)
    wipe_donor_level_geometry(dst_base)

    for idx, (nm, fl) in enumerate(dst_base.names):
        if nm == 'MP_Launch_ART_m':
            dst_base.names[idx] = (out_art_name, fl)
    dst_base.rebuild_name_index()

    twfc_cam = None
    twfc_spawns_t0 = []
    twfc_spawns_t1 = []
    twfc_ffa_spawns = []
    twfc_clusters_t0 = []  # (cluster_loc, cluster_rot, [(sp_loc, sp_rot), ...])
    twfc_clusters_t1 = []
    twfc_dom = []
    twfc_flag = []
    twfc_koth = []
    twfc_health = []
    twfc_ammo = []
    twfc_os = []

    src_en = '>' if src_base.big_endian else '<'
    src_pl = src_base.find_export('PersistentLevel', 'Level')
    for i, e in enumerate(src_base.exports):
        if e.outer_index != src_pl:
            continue
        cn = src_base.export_class_name(e)
        if cn == 'CameraActor' and twfc_cam is None:
            cam_loc, cam_rot = extract_actor_loc_rot(src_base, i + 1)
            twfc_cam = (cam_loc, tuple(((r + 32768) % 65536) - 32768 for r in cam_rot))
        elif cn == 'TnTeamPlayerStart':
            lr = extract_actor_loc_rot(src_base, i + 1)
            if _extract_team_idx(src_base, i + 1) == 1:
                twfc_spawns_t1.append(lr)
            else:
                twfc_spawns_t0.append(lr)
        elif cn in ('TnFreeForAllPlayerStart', 'PlayerStart'):
            twfc_ffa_spawns.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn == 'TnSpawnCluster':
            lr = extract_actor_loc_rot(src_base, i + 1)
            _, cpr = parse_props(src_base, e.data, find_props_start(src_base, e.data))
            cpd = props_to_dict(cpr)
            sp_list = []
            c_team = 0
            if 'SpawnPoints' in cpd:
                sraw = cpd['SpawnPoints'][3]
                scnt = struct.unpack_from(src_en + 'I', sraw, 0)[0]
                for sref in struct.unpack_from(src_en + f'{scnt}i', sraw, 4):
                    if sref > 0:
                        if _extract_team_idx(src_base, sref) == 1:
                            c_team = 1
                        sp_list.append(extract_actor_loc_rot(src_base, sref))
            (twfc_clusters_t1 if c_team == 1 else twfc_clusters_t0).append((lr[0], lr[1], sp_list))
        elif cn == 'TnDominationPoint':
            twfc_dom.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn in ('TnFlagCapturePoint', 'TnGameObjectivePickupFactoryFlag'):
            twfc_flag.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn in ('TnKingOfTheHillZone', 'TnBombPlantPoint'):
            twfc_koth.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn == 'TnHealthPickupFactory':
            twfc_health.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn == 'TnAmmoCratePickupFactory':
            twfc_ammo.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn == 'TnOverShieldPickupFactory':
            twfc_os.append(extract_actor_loc_rot(src_base, i + 1))

    if not twfc_spawns_t0 and twfc_ffa_spawns:
        twfc_spawns_t0 = twfc_ffa_spawns[:max(1, len(twfc_ffa_spawns) // 2)]
    if not twfc_spawns_t1:
        twfc_spawns_t1 = twfc_ffa_spawns[len(twfc_ffa_spawns) // 2:] or twfc_spawns_t0[len(twfc_spawns_t0) // 2:] or twfc_spawns_t0
    if not twfc_spawns_t0:
        twfc_spawns_t0 = twfc_spawns_t1
    all_spawns = twfc_spawns_t0 + twfc_spawns_t1

    # Match donor TnSpawnClusters + their child SpawnPoints coherently by team
    dst_pl = dst_base.find_export('PersistentLevel', 'Level')
    old_actors = get_level_actors(dst_base, dst_pl)
    mapped_ps: Dict[int, Tuple[Tuple[float, float, float], Tuple[int, int, int]]] = {}
    c_ct0 = c_ct1 = 0
    for aref in old_actors:
        if aref <= 0 or dst_base.export_class_name(dst_base.exports[aref - 1]) != 'TnSpawnCluster':
            continue
        ce = dst_base.exports[aref - 1]
        _, cpr = parse_props(dst_base, ce.data, find_props_start(dst_base, ce.data))
        cpd = props_to_dict(cpr)
        d_srefs = []
        d_team = 0
        if 'SpawnPoints' in cpd:
            sraw = cpd['SpawnPoints'][3]
            scnt = struct.unpack_from('<I', sraw, 0)[0]
            d_srefs = list(struct.unpack_from(f'<{scnt}i', sraw, 4))
            for r in d_srefs:
                if r > 0 and _extract_team_idx(dst_base, r) == 1:
                    d_team = 1
                    break
        src_pool = twfc_clusters_t1 if (d_team == 1 and twfc_clusters_t1) else (twfc_clusters_t0 if twfc_clusters_t0 else twfc_clusters_t1)
        if src_pool:
            if d_team == 1:
                cloc, crot, sp_list = src_pool[c_ct1 % len(src_pool)]
                c_ct1 += 1
            else:
                cloc, crot, sp_list = src_pool[c_ct0 % len(src_pool)]
                c_ct0 += 1
            patch_actor_loc_rot(dst_base, aref, (cloc[0], cloc[1], cloc[2] + 45.0), crot, extra_center_point=True)
            if sp_list:
                for k_s, sref in enumerate(d_srefs):
                    if sref > 0 and sref not in mapped_ps:
                        mapped_ps[sref] = sp_list[k_s % len(sp_list)]

    HIDE_BASE_CLASSES = {'BlockingVolume', 'HmPlayerOnlyBlockingVolume', 'TnJumpPad', 'DynamicBlockingVolume'}
    new_actors = []

    c_t0 = c_t1 = c_dom = c_flag = c_hh = c_hp = c_am = c_pf = 0
    for aref in old_actors:
        if aref <= 0:
            new_actors.append(aref)
            continue
        cn = dst_base.export_class_name(dst_base.exports[aref - 1])
        if cn in HIDE_BASE_CLASSES:
            patch_actor_loc_rot(dst_base, aref, (0.0, 0.0, -500000.0), hidden=True)
            new_actors.append(aref)
            continue
        if cn == 'CameraActor' and twfc_cam:
            patch_actor_loc_rot(dst_base, aref, twfc_cam[0], twfc_cam[1])
        elif cn == 'TnTeamPlayerStart' and all_spawns:
            if aref in mapped_ps:
                loc, rot = mapped_ps[aref]
            elif _extract_team_idx(dst_base, aref) == 1:
                loc, rot = twfc_spawns_t1[c_t1 % len(twfc_spawns_t1)]
                c_t1 += 1
            else:
                loc, rot = twfc_spawns_t0[c_t0 % len(twfc_spawns_t0)]
                c_t0 += 1
            patch_actor_loc_rot(dst_base, aref, (loc[0], loc[1], loc[2] + 45.0), rot)
        elif cn == 'TnSpawnCluster':
            pass  # already cluster-mapped above
        elif cn == 'TnDominationPoint' and twfc_dom:
            loc, rot = twfc_dom[c_dom % len(twfc_dom)]
            patch_actor_loc_rot(dst_base, aref, loc, rot)
            c_dom += 1
        elif cn == 'TnFlagPoint' and twfc_flag:
            loc, rot = twfc_flag[c_flag % len(twfc_flag)]
            patch_actor_loc_rot(dst_base, aref, loc, rot)
            c_flag += 1
        elif cn == 'TnHeadHunterReturnPoint' and twfc_koth:
            loc, rot = twfc_koth[c_hh % len(twfc_koth)]
            patch_actor_loc_rot(dst_base, aref, loc, rot)
            c_hh += 1
        elif cn == 'TnHealthPickupFactory' and twfc_health:
            loc, rot = twfc_health[c_hp % len(twfc_health)]
            patch_actor_loc_rot(dst_base, aref, loc, rot)
            c_hp += 1
        elif cn == 'TnAmmoCratePickupFactory' and twfc_ammo:
            loc, rot = twfc_ammo[c_am % len(twfc_ammo)]
            patch_actor_loc_rot(dst_base, aref, loc, rot)
            c_am += 1
        elif cn == 'TnPickupFactory' and twfc_os:
            loc, rot = twfc_os[c_pf % len(twfc_os)]
            patch_actor_loc_rot(dst_base, aref, loc, rot)
            c_pf += 1
        new_actors.append(aref)

    patch_level_actors(dst_base, dst_pl, new_actors)

    if all_spawns:
        min_z = min(loc[2] for loc, _ in all_spawns)
        patch_world_killz(dst_base, min_z - 2500.0)

    dst_base.save_tfoc(out_base_path)
    print(f'[{out_prefix}] BASE saved: t0={c_t0} t1={c_t1} dom={c_dom} flag={c_flag} hp={c_hp} ammo={c_am} size={os.path.getsize(out_base_path) / (1024*1024):.1f} MB')


def build_esc_map(
    twfc_base_path: str,
    twfc_art_paths: List[str],
    out_prefix: str,
    autobot_players: bool = True,
    cooked_pc_dir: str = r'TransGame\CookedPC',
    max_tex_dim: int = 512,
) -> None:
    """
    Build ESC_TWFC_<Name>_BASE_m.xxx and ESC_TWFC_<Name>_ART_m.xxx.
    autobot_players=True  -> clones ESC_Gladiator (Decepticon waves: Leaper jackhammer bots, Guard, Heavy, etc.)
    autobot_players=False -> clones ESC_Iacon (Autobot waves: Titan, Heavy, Rocket, Flyer, etc.)
    """
    tfc = TFCIndex()
    src_base = UPKPackage.load(twfc_base_path)
    donor_prefix = 'ESC_Gladiator' if autobot_players else 'ESC_Iacon'
    donor_base_path = os.path.join(cooked_pc_dir, f'{donor_prefix}_BASE_m.xxx')
    # ESC_Iacon_ART_m carries clean EnergonSigns_CLR_Mat (additive unlit) and
    # RustySurfacePanel_MATINST shaders; ESC_Gladiator_BASE_m has zero ART imports.
    donor_art_path = os.path.join(cooked_pc_dir, 'ESC_Iacon_ART_m.xxx')
    donor_art_name = f'{donor_prefix}_ART_m'

    out_art_name = f'{out_prefix}_ART_m'
    out_base_name = f'{out_prefix}_BASE_m'
    out_art_path = os.path.join(cooked_pc_dir, out_art_name + '.xxx')
    out_base_path = os.path.join(cooked_pc_dir, out_base_name + '.xxx')

    # 1. Build ART package
    print(f'[{out_prefix}] Building ESC ART ({donor_prefix}) -> {out_art_path}')
    dst_art = UPKPackage.load(donor_art_path)
    st = inject_twfc_art(twfc_art_paths, dst_art, tfc, src_base=src_base, max_tex_dim=max_tex_dim)
    dst_art.save_tfoc(out_art_path)
    print(
        f'[{out_prefix}] ESC ART saved ({os.path.getsize(out_art_path)/(1024*1024):.1f} MB): '
        f'smca={st["smcas"]} smc={st["smcs"]} bsp={st["bsp_meshes"]} blk={st["blk_meshes"]} lights={st["lights"]} | '
        f'tex_ext={st["tex_ext"]} tex_inl={st["tex_inl"]} mat_ts={st["mat_ts"]} mat_tpv={st["mat_tpv"]} fb={st["mat_fb"]}'
    )

    # 2. Build BASE package
    print(f'[{out_prefix}] Building ESC BASE ({donor_prefix}) -> {out_base_path}')
    dst_base = UPKPackage.load(donor_base_path)
    wipe_donor_level_geometry(dst_base)

    for idx, (nm, fl) in enumerate(dst_base.names):
        if nm == donor_art_name:
            dst_base.names[idx] = (out_art_name, fl)
    dst_base.rebuild_name_index()

    twfc_cam = None
    twfc_pstarts = []
    twfc_surv_spawns = []
    twfc_air_nodes = []
    twfc_pathnodes = []
    twfc_tac_nodes = []
    twfc_weapons = []
    twfc_ammo_hp = []

    src_pl = src_base.find_export('PersistentLevel', 'Level')
    for i, e in enumerate(src_base.exports):
        if e.outer_index != src_pl:
            continue
        cn = src_base.export_class_name(e)
        if cn == 'CameraActor' and twfc_cam is None:
            twfc_cam = extract_actor_loc_rot(src_base, i + 1)
        elif cn in ('TnTeamPlayerStart', 'PlayerStart'):
            twfc_pstarts.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn == 'TnSurvivalSpawnPoint':
            twfc_surv_spawns.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn in ('AirPathNode', 'TnTacticalAirPathNode'):
            twfc_air_nodes.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn == 'PathNode':
            twfc_pathnodes.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn == 'TnTacticalPathNode':
            twfc_tac_nodes.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn == 'TnWeaponPickupFactory':
            twfc_weapons.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn in ('TnAmmoCratePickupFactory', 'TnHealthPickupFactory'):
            twfc_ammo_hp.append(extract_actor_loc_rot(src_base, i + 1))

    if not twfc_pstarts and twfc_surv_spawns:
        twfc_pstarts = [twfc_surv_spawns[0]]
    all_kiosks = twfc_weapons + twfc_ammo_hp

    med_z = sorted(loc[2] for loc, _ in twfc_pstarts)[len(twfc_pstarts) // 2]
    ground_ssps = [s for s in twfc_surv_spawns if abs(s[0][2] - med_z) <= 1800.0]
    if len(ground_ssps) < 4 and twfc_surv_spawns:
        ground_ssps = sorted(twfc_surv_spawns, key=lambda s: abs(s[0][2] - med_z))
    high_ssps = [s for s in twfc_surv_spawns if abs(s[0][2] - med_z) > 1800.0]

    dst_pl = dst_base.find_export('PersistentLevel', 'Level')
    old_actors = get_level_actors(dst_base, dst_pl)

    # Identify player-start survival cluster (sid=None closest to donor TnTeamPlayerStart)
    # and air clusters (sid=3) so players never spawn on edge/rooftop AI drop points.
    donor_ps_loc = (0.0, 0.0, 0.0)
    for aref in old_actors:
        if aref > 0 and dst_base.export_class_name(dst_base.exports[aref - 1]) == 'TnTeamPlayerStart':
            lr = extract_actor_loc_rot(dst_base, aref)
            if lr:
                donor_ps_loc = lr[0]
                break
    cluster_pts: Dict[int, List[int]] = {}
    air_ssp_refs: Set[int] = set()
    player_cand_clusters: List[Tuple[float, List[int]]] = []
    for aref in old_actors:
        if aref <= 0 or dst_base.export_class_name(dst_base.exports[aref - 1]) != 'TnSpawnClusterSurvival':
            continue
        ps_start = find_props_start(dst_base, dst_base.exports[aref - 1].data)
        _, pr = parse_props(dst_base, dst_base.exports[aref - 1].data, ps_start)
        d = props_to_dict(pr)
        sid = struct.unpack_from('<i', d['SpawnIdentifier'][3], 0)[0] if 'SpawnIdentifier' in d else None
        pts: List[int] = []
        if 'SpawnPoints' in d and len(d['SpawnPoints'][3]) >= 4:
            raw_sp = d['SpawnPoints'][3]
            cnt_sp = struct.unpack_from('<i', raw_sp, 0)[0]
            pts = [struct.unpack_from('<i', raw_sp, 4 + 4 * j)[0] for j in range(cnt_sp)]
        cluster_pts[aref] = pts
        if sid == 3:
            air_ssp_refs.update(pts)
        elif sid is None and pts:
            lr = extract_actor_loc_rot(dst_base, aref)
            if lr:
                dx = lr[0][0] - donor_ps_loc[0]
                dy = lr[0][1] - donor_ps_loc[1]
                player_cand_clusters.append((dx * dx + dy * dy, pts))

    player_ssp_refs: Set[int] = set()
    if player_cand_clusters:
        player_cand_clusters.sort(key=lambda x: x[0])
        player_ssp_refs.update(player_cand_clusters[0][1])

    HIDE_ESC_CLASSES = {
        'BlockingVolume',
        'HmPlayerOnlyBlockingVolume',
        'DynamicBlockingVolume',
        'StaticInterpActor',
        'InterpActor',
        'TnTransformingWorldActor',
        'SkeletalMeshActor',
        'TnStaticDestructibleActor',
        'Emitter',
        'PointLightToggleable',
        'TnInteractCurrencyReceptacle',
        'TnInteractCurrencyReceptacleMultiUse',
    }
    new_actors = []
    placed_loc_by_ref: Dict[int, Tuple[float, float, float]] = {}
    cluster_refs: List[int] = []

    c_ps = c_psp = c_sc = c_sp = c_asp = c_pn = c_tac = c_kiosk = c_loot = 0
    for aref in old_actors:
        if aref <= 0:
            continue
        cn = dst_base.export_class_name(dst_base.exports[aref - 1])
        if cn in HIDE_ESC_CLASSES:
            patch_actor_loc_rot(dst_base, aref, (0.0, 0.0, -500000.0), hidden=True)
            new_actors.append(aref)
            continue
        if cn == 'CameraActor' and twfc_cam:
            patch_actor_loc_rot(dst_base, aref, twfc_cam[0], twfc_cam[1])
        elif cn == 'TnTeamPlayerStart' and twfc_pstarts:
            loc, rot = twfc_pstarts[c_ps % len(twfc_pstarts)]
            patch_actor_loc_rot(dst_base, aref, (loc[0], loc[1], loc[2] + 45.0), rot)
            c_ps += 1
        elif cn == 'TnSpawnClusterSurvival':
            cluster_refs.append(aref)
        elif cn == 'TnSurvivalSpawnPoint' and twfc_surv_spawns:
            if aref in player_ssp_refs and twfc_pstarts:
                loc, rot = twfc_pstarts[c_psp % len(twfc_pstarts)]
                c_psp += 1
            elif aref in air_ssp_refs and (twfc_air_nodes or high_ssps):
                src_air = twfc_air_nodes if twfc_air_nodes else high_ssps
                loc, rot = src_air[c_asp % len(src_air)]
                c_asp += 1
            else:
                loc, rot = ground_ssps[c_sp % len(ground_ssps)]
                c_sp += 1
            nloc = (loc[0], loc[1], loc[2] + 45.0)
            patch_actor_loc_rot(dst_base, aref, nloc, rot)
            placed_loc_by_ref[aref] = nloc
        elif cn == 'TnSurvivalAirSpawnPoint' and (twfc_air_nodes or high_ssps or twfc_surv_spawns):
            src_list = twfc_air_nodes if twfc_air_nodes else (high_ssps if high_ssps else twfc_surv_spawns)
            loc, rot = src_list[c_asp % len(src_list)]
            patch_actor_loc_rot(dst_base, aref, (loc[0], loc[1], loc[2] + 150.0), rot)
            c_asp += 1
        elif cn == 'AirPathNode' and twfc_air_nodes:
            loc, rot = twfc_air_nodes[c_asp % len(twfc_air_nodes)]
            patch_actor_loc_rot(dst_base, aref, loc, rot)
            c_asp += 1
        elif cn == 'PathNode' and twfc_pathnodes:
            loc, rot = twfc_pathnodes[c_pn % len(twfc_pathnodes)]
            patch_actor_loc_rot(dst_base, aref, loc, rot)
            c_pn += 1
        elif cn == 'TnTacticalPathNode' and twfc_tac_nodes:
            loc, rot = twfc_tac_nodes[c_tac % len(twfc_tac_nodes)]
            patch_actor_loc_rot(dst_base, aref, loc, rot)
            c_tac += 1
        elif cn == 'TnPickupFactoryPurchasable' and all_kiosks:
            loc, rot = all_kiosks[c_kiosk % len(all_kiosks)]
            patch_actor_loc_rot(dst_base, aref, loc, rot)
            c_kiosk += 1
        elif cn == 'TnInteractSurvivalWeaponUpgradeConsole' and twfc_pstarts:
            loc, rot = twfc_pstarts[0]
            patch_actor_loc_rot(dst_base, aref, (loc[0] + 120.0, loc[1], loc[2]), rot)
        elif cn == 'TnInteractLootBox' and twfc_ammo_hp:
            loc, rot = twfc_ammo_hp[c_loot % len(twfc_ammo_hp)]
            patch_actor_loc_rot(dst_base, aref, loc, rot)
            c_loot += 1
        new_actors.append(aref)

    # Place each TnSpawnClusterSurvival at the centroid of its own SpawnPoints (not all stacked on player!)
    for aref in cluster_refs:
        pts_locs = [placed_loc_by_ref[r] for r in cluster_pts.get(aref, []) if r in placed_loc_by_ref]
        if pts_locs:
            cloc = (
                sum(p[0] for p in pts_locs) / len(pts_locs),
                sum(p[1] for p in pts_locs) / len(pts_locs),
                sum(p[2] for p in pts_locs) / len(pts_locs),
            )
            patch_actor_loc_rot(dst_base, aref, cloc, (0, 0, 0), extra_center_point=True)
            c_sc += 1
        elif ground_ssps:
            loc, rot = ground_ssps[c_sc % len(ground_ssps)]
            patch_actor_loc_rot(dst_base, aref, (loc[0], loc[1], loc[2] + 45.0), rot, extra_center_point=True)
            c_sc += 1

    patch_level_actors(dst_base, dst_pl, new_actors)
    if twfc_pstarts:
        min_z = min(loc[2] for loc, _ in (twfc_pstarts + ground_ssps))
        patch_world_killz(dst_base, min_z - 2500.0)

    dst_base.save_tfoc(out_base_path)
    print(f'[{out_prefix}] ESC BASE saved: pstarts={c_ps}, player_ssp={c_psp}, clusters={c_sc}, surv_spawns={c_sp}, kiosks={c_kiosk}, size={os.path.getsize(out_base_path) / (1024*1024):.1f} MB')


if __name__ == '__main__':
    build_mp_map(
        twfc_base_path=r'C:\Games\Transformers - War for Cybertron\TransGame\CookedPC\MP_UND_Gorge_BASE_m.xxx',
        twfc_art_paths=[r'C:\Games\Transformers - War for Cybertron\TransGame\CookedPC\MP_UND_Gorge_ART_m.xxx'],
        out_prefix='MP_TWFC_Gorge',
    )
