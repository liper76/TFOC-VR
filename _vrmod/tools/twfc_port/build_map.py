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
from typing import Any, Dict, List, Optional, Set, Tuple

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
    convert_twfc_lightmaps_for_pkg,
)


def _write_lighting_channels(
    pkg: UPKPackage, static: bool, dynamic: bool, bsp: bool
) -> bytes:
    """Serialize UE3 FLightingChannelContainer StructProperty."""
    sbuf = bytearray()
    sbuf.extend(write_prop_bool(pkg, 'bInitialized', True))
    if static:
        sbuf.extend(write_prop_bool(pkg, 'Static', True))
    if dynamic:
        sbuf.extend(write_prop_bool(pkg, 'Dynamic', True))
    if bsp:
        sbuf.extend(write_prop_bool(pkg, 'BSP', True))
    sbuf.extend(write_prop_none(pkg))
    return write_prop_struct(pkg, 'LightingChannels', 'LightingChannelContainer', bytes(sbuf))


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
    lm_info: Optional[Dict[str, Any]] = None,
) -> int:
    """Convert one TWFC StaticMeshComponent property dict into a TFOC StaticMeshComponent export."""
    if 'StaticMesh' not in spd:
        return 0
    be = src_art.big_endian
    en = '>' if be else '<'
    sm_src_ref = struct.unpack_from(en + 'i', spd['StaticMesh'][3], 0)[0]
    if sm_src_ref == 0:
        return 0
    sm_src_name = src_art.obj_name(sm_src_ref) or ''
    sm_low = sm_src_name.lower()
    # Skip volumetric fog envelopes and invisible Beast area-light emitter quads
    if any(k in sm_low for k in ('fogplane', 'fogvolume', 'fogsheet', 'squarelightplane')):
        return 0

    mrefs = None
    has_hidden_fx_mat = False
    if 'Materials' in spd:
        mraw = spd['Materials'][3]
        mcnt = struct.unpack_from(en + 'I', mraw, 0)[0]
        src_mrefs = list(struct.unpack_from(en + f'{mcnt}i', mraw, 4))
        # UE3 convention: 0 ('None') means keep the StaticMesh's default material for this slot
        mrefs = [conv.convert_material(r) if r != 0 else 0 for r in src_mrefs]
        if all(r == 0 for r in mrefs):
            mrefs = None
        if (
            src_mrefs
            and any(r != 0 and r in conv.hidden_mats for r in src_mrefs)
            and all((r == 0 or r in conv.hidden_mats) for r in src_mrefs)
        ):
            has_hidden_fx_mat = True

    if sm_src_ref > 0:
        sm_dst_ref = conv.convert_static_mesh(sm_src_ref)
    else:
        from convert_assets import root_outer_pkg_name
        sm_dst_ref = conv.convert_external_static_mesh(sm_src_name, root_outer_pkg_name(src_art, sm_src_ref) or '')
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
        lm_info=lm_info,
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
    lm_map: Optional[Dict[int, Dict[str, Any]]] = None,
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
        if src_art.export_class_name(e) not in ('StaticMeshActor', 'StaticInterpActor', 'InterpActor') or e.outer_index != src_pl:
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
        items.append((smc_ref, spd, _ue3_rot_loc_fmatrix(loc, rot), a_scale, a_s3d, a_hid, a_col, a_blk))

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
        for smc_ref, spd, mat_bytes, a_scale, a_s3d, a_hid, a_col, a_blk in chunk:
            lm_info = lm_map.get(smc_ref) if lm_map else None
            dst_smc_ref = _emit_twfc_smc_from_spd(
                src_art, conv, dst_art, smca_ref, cls_smc, arch_smc,
                spd, f'TWFC_SMC_SMA_{art_idx}_{stats["smcs"]}',
                actor_scale=a_scale, actor_s3d=a_s3d,
                actor_hid=a_hid, actor_collide=a_col, actor_block=a_blk,
                lm_info=lm_info,
            )
            if not dst_smc_ref:
                continue
            dst_smc_refs.append(dst_smc_ref)
            dst_matrices.extend(mat_bytes)
            stats['smcs'] += 1
            stats['smas'] += 1
            if lm_info:
                stats['lm_smcs'] += 1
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


def _inject_destructible_actors(
    src_pkg: UPKPackage,
    conv: AssetConverter,
    dst_art: UPKPackage,
    pl_ref: int,
    cls_smca: int,
    arch_smca: int,
    cls_smc: int,
    arch_smc: int,
    art_idx: int,
    stats: Dict[str, Any],
) -> List[int]:
    """Emit intact StaticMeshes of PersistentLevel TnStaticDestructibleActors as SMCA batches."""
    src_pl = src_pkg.find_export('PersistentLevel', 'Level')
    if src_pl is None:
        return []
    be = src_pkg.big_endian
    en = '>' if be else '<'
    from convert_assets import root_outer_pkg_name

    bp_mesh_cache: Dict[int, List[int]] = {}

    def _get_bp_intact_meshes(bp_ref: int) -> List[int]:
        if bp_ref in bp_mesh_cache:
            return bp_mesh_cache[bp_ref]
        out: List[int] = []
        if bp_ref <= 0 or bp_ref > len(src_pkg.exports):
            bp_mesh_cache[bp_ref] = out
            return out
        try:
            _, bpr = parse_props(src_pkg, src_pkg.exports[bp_ref - 1].data, find_props_start(src_pkg, src_pkg.exports[bp_ref - 1].data))
            bpd = props_to_dict(bpr)
            if 'PieceBlueprints' not in bpd:
                bp_mesh_cache[bp_ref] = out
                return out
            praw = bpd['PieceBlueprints'][3]
            pcnt = struct.unpack_from(en + 'I', praw, 0)[0]
            for pref in struct.unpack_from(en + f'{pcnt}i', praw, 4):
                if pref <= 0 or pref > len(src_pkg.exports):
                    continue
                _, ppr = parse_props(src_pkg, src_pkg.exports[pref - 1].data, find_props_start(src_pkg, src_pkg.exports[pref - 1].data))
                ppd = props_to_dict(ppr)
                if 'StateBlueprints' not in ppd:
                    continue
                sraw = ppd['StateBlueprints'][3]
                scnt = struct.unpack_from(en + 'I', sraw, 0)[0]
                if scnt == 0:
                    continue
                s0 = struct.unpack_from(en + 'i', sraw, 4)[0]
                if s0 <= 0 or s0 > len(src_pkg.exports):
                    continue
                _, spr = parse_props(src_pkg, src_pkg.exports[s0 - 1].data, find_props_start(src_pkg, src_pkg.exports[s0 - 1].data))
                spd = props_to_dict(spr)
                if 'EffectFactories' not in spd:
                    continue
                fraw = spd['EffectFactories'][3]
                fcnt = struct.unpack_from(en + 'I', fraw, 0)[0]
                for fref in struct.unpack_from(en + f'{fcnt}i', fraw, 4):
                    if fref <= 0 or fref > len(src_pkg.exports):
                        continue
                    if src_pkg.export_class_name(src_pkg.exports[fref - 1]) != 'HmStaticMeshDestructionEffectFactory':
                        continue
                    _, fpr = parse_props(src_pkg, src_pkg.exports[fref - 1].data, find_props_start(src_pkg, src_pkg.exports[fref - 1].data))
                    fpd = props_to_dict(fpr)
                    if 'Mesh' in fpd and len(fpd['Mesh'][3]) >= 4:
                        mref = struct.unpack_from(en + 'i', fpd['Mesh'][3], 0)[0]
                        if mref != 0:
                            out.append(mref)
        except Exception:
            pass
        bp_mesh_cache[bp_ref] = out
        return out

    items = []
    for idx, e in enumerate(src_pkg.exports):
        if e.outer_index != src_pl or src_pkg.export_class_name(e) != 'TnStaticDestructibleActor':
            continue
        pd = _resolve_prop_chain(src_pkg, idx + 1)
        if 'bHidden' in pd and bool(pd['bHidden'][3]):
            continue
        dc_ref = struct.unpack_from(en + 'i', pd['DestructibleComponent'][3], 0)[0] if 'DestructibleComponent' in pd else 0
        if dc_ref <= 0:
            continue
        dpd = _resolve_prop_chain(src_pkg, dc_ref)
        bp_ref = struct.unpack_from(en + 'i', dpd['Blueprint'][3], 0)[0] if 'Blueprint' in dpd else 0
        if bp_ref <= 0:
            continue
        meshes = _get_bp_intact_meshes(bp_ref)
        if not meshes:
            continue
        loc = read_fvec(pd['Location'][3], be) if 'Location' in pd else (0.0, 0.0, 0.0)
        rot = read_frot(pd['Rotation'][3], be) if 'Rotation' in pd else (0, 0, 0)
        a_scale = struct.unpack_from(en + 'f', pd['DrawScale'][3], 0)[0] if 'DrawScale' in pd else 1.0
        a_s3d = read_fvec(pd['DrawScale3D'][3], be) if 'DrawScale3D' in pd else (1.0, 1.0, 1.0)
        s3d = (a_s3d[0] * a_scale, a_s3d[1] * a_scale, a_s3d[2] * a_scale)
        mat_bytes = _ue3_rot_loc_fmatrix(loc, rot)
        for mref in meshes:
            items.append((mref, mat_bytes, s3d))

    created: List[int] = []
    batch_sz = 16
    for start in range(0, len(items), batch_sz):
        chunk = items[start:start + batch_sz]
        smca_ref = dst_art.add_export(
            class_index=cls_smca, super_index=0, outer_index=pl_ref,
            obj_name=f'TWFC_SMCA_DES_{art_idx}_{stats["smcas"]}',
            archetype_index=arch_smca, object_flags=0x0007000100000000, data=b'',
        )
        dst_smc_refs: List[int] = []
        dst_matrices = bytearray()
        for mref, mat_bytes, s3d in chunk:
            if mref > 0:
                sm_dst = conv.convert_static_mesh(mref)
            else:
                sm_dst = conv.convert_external_static_mesh(src_pkg.obj_name(mref), root_outer_pkg_name(src_pkg, mref) or '')
            if not sm_dst:
                continue
            smc_r = _emit_tfoc_smc(
                dst_art, smca_ref, cls_smc, arch_smc,
                f'TWFC_SMC_DES_{art_idx}_{stats["smcs"]}',
                sm_dst, scale3d=s3d,
            )
            dst_smc_refs.append(smc_r)
            dst_matrices.extend(mat_bytes)
            stats['smcs'] += 1
            stats['smas'] += 1
        if not dst_smc_refs:
            continue
        abuf = bytearray(struct.pack('<i', 0))
        abuf.extend(write_prop_array(dst_art, 'StaticMeshComponents', struct.pack(f'<I{len(dst_smc_refs)}i', len(dst_smc_refs), *dst_smc_refs)))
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
        if nm in ('Base', 'NavConnections'):
            continue
        elif nm == 'Location' and tn == 'StructProperty':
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


def _desat_bgra(col4: bytes, factor: float = 0.65, scale: float = 1.0) -> bytes:
    b, g, r = col4[0], col4[1], col4[2]
    lum = 0.30 * r + 0.59 * g + 0.11 * b
    nb = min(255, max(0, int((lum * factor + b * (1.0 - factor)) * scale)))
    ng = min(255, max(0, int((lum * factor + g * (1.0 - factor)) * scale)))
    nr = min(255, max(0, int((lum * factor + r * (1.0 - factor)) * scale)))
    return bytes([nb, ng, nr, 255])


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


def _disable_donor_lights_in_pkg(pkg: UPKPackage, keep_dominant_dir: bool = False) -> None:
    """Disable all donor light components (bEnabled=False, Brightness=0.0) so leftover TFOC lights never flood the map."""
    target_cls = {'PointLightComponent', 'SpotLightComponent', 'DirectionalLightComponent', 'SkyLightComponent'}
    if not keep_dominant_dir:
        target_cls.add('DominantDirectionalLightComponent')
    for e in pkg.exports:
        cn = pkg.export_class_name(e)
        if cn not in target_cls:
            continue
        try:
            st = find_props_start(pkg, e.data)
            tp, props = parse_props(pkg, e.data, st)
            tail = e.data[tp:]
            buf = bytearray(e.data[:st])
            saw_en = saw_br = False
            for nm, tn, sn, ai, raw in props:
                if nm == 'bEnabled' and tn == 'BoolProperty':
                    buf.extend(write_prop_bool(pkg, 'bEnabled', False, ai))
                    saw_en = True
                elif nm == 'Brightness' and tn == 'FloatProperty':
                    buf.extend(write_prop_float(pkg, 'Brightness', 0.0, ai))
                    saw_br = True
                else:
                    buf.extend(_write_prop_passthrough(pkg, nm, tn, sn, ai, raw))
            if not saw_en:
                buf.extend(write_prop_bool(pkg, 'bEnabled', False))
            if not saw_br:
                buf.extend(write_prop_float(pkg, 'Brightness', 0.0))
            buf.extend(write_prop_none(pkg))
            buf.extend(tail)
            e.data = bytes(buf)
        except Exception:
            pass


def _patch_post_process_volumes(pkg: UPKPackage, twfc_pp: Dict[str, Any]) -> None:
    """Patch donor PostProcessVolume.Settings with TWFC Bloom_Scale / Scene_* color grading."""
    if not twfc_pp:
        return
    for e in pkg.exports:
        if pkg.export_class_name(e) != 'PostProcessVolume':
            continue
        try:
            st = find_props_start(pkg, e.data)
            tp, props = parse_props(pkg, e.data, st)
            tail = e.data[tp:]
            buf = bytearray(e.data[:st])
            changed = False
            for nm, tn, sn, ai, raw in props:
                if nm == 'Settings' and tn == 'StructProperty' and isinstance(raw, bytes):
                    _, sprops = parse_props(pkg, raw, 0)
                    sbuf = bytearray()
                    seen = set()
                    for snm, stn, ssn, sai, sraw in sprops:
                        if snm in twfc_pp:
                            seen.add(snm)
                            v = twfc_pp[snm]
                            if stn == 'FloatProperty':
                                sbuf.extend(write_prop_float(pkg, snm, float(v), sai))
                            elif stn == 'StructProperty' and ssn == 'Vector':
                                sbuf.extend(write_prop_struct(pkg, snm, 'Vector', struct.pack('<3f', *v), sai))
                            else:
                                sbuf.extend(_write_prop_passthrough(pkg, snm, stn, ssn, sai, sraw))
                        else:
                            sbuf.extend(_write_prop_passthrough(pkg, snm, stn, ssn, sai, sraw))
                    for k, v in twfc_pp.items():
                        if k not in seen:
                            if isinstance(v, tuple):
                                sbuf.extend(write_prop_struct(pkg, k, 'Vector', struct.pack('<3f', *v)))
                            else:
                                sbuf.extend(write_prop_float(pkg, k, float(v)))
                    sbuf.extend(write_prop_none(pkg))
                    buf.extend(write_prop_struct(pkg, nm, sn, bytes(sbuf), ai))
                    changed = True
                else:
                    buf.extend(_write_prop_passthrough(pkg, nm, tn, sn, ai, raw))
            if changed:
                buf.extend(write_prop_none(pkg))
                buf.extend(tail)
                e.data = bytes(buf)
        except Exception:
            pass


def _port_twfc_lighting(src_pkgs: List[UPKPackage], dst_art: UPKPackage) -> Tuple[int, Optional[int], List[int], Dict[str, Any]]:
    """
    Extract TWFC PointLightComponent/SpotLightComponent, DirectionalLightComponent, SkyLightComponent,
    HeightFogComponent/PostProcessVolumeHeightFogComponent, and PostProcessVolume.Settings across
    src_pkgs and write them cleanly into dst_art with 1:1 WFC mood and zero leftover donor lights.
    """
    # 0. Kill ALL leftover donor lights in dst_art before injecting TWFC lighting
    _disable_donor_lights_in_pkg(dst_art, keep_dominant_dir=True)

    twfc_lights = []  # (mat16, radius, brightness, color4)
    best_dir = None   # (br, mat16, color4)
    best_sky = None   # (br, col4, lower_br, lower_col4)
    best_fog = None   # (dens, height, color4, start_dist)
    twfc_pp: Dict[str, Any] = {}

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
                twfc_lights.append((mat16, min(float(rad), 16000.0), float(br), col4))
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
            elif cn == 'SkyLightComponent':
                _, pr = parse_props(src, e.data, find_props_start(src, e.data))
                pd = props_to_dict(pr)
                br = struct.unpack_from(en + 'f', pd['Brightness'][3], 0)[0] if 'Brightness' in pd else 0.15
                col4 = pd['LightColor'][3][:4] if ('LightColor' in pd and isinstance(pd['LightColor'][3], bytes) and len(pd['LightColor'][3]) >= 4) else b'\xb0\xc0\xd0\xff'
                lbr = struct.unpack_from(en + 'f', pd['LowerBrightness'][3], 0)[0] if 'LowerBrightness' in pd else br * 0.65
                lcol4 = pd['LowerColor'][3][:4] if ('LowerColor' in pd and isinstance(pd['LowerColor'][3], bytes) and len(pd['LowerColor'][3]) >= 4) else bytes([int(col4[0]*0.6), int(col4[1]*0.6), int(col4[2]*0.6), 255])
                if best_sky is None or br > best_sky[0]:
                    best_sky = (float(br), col4, float(lbr), lcol4)
            elif cn in ('HeightFogComponent', 'PostProcessVolumeHeightFogComponent'):
                _, pr = parse_props(src, e.data, find_props_start(src, e.data))
                pd = props_to_dict(pr)
                dens_k = 'Density' if 'Density' in pd else ('FogDensity' if 'FogDensity' in pd else None)
                h_k = 'Height' if 'Height' in pd else ('FogHeight' if 'FogHeight' in pd else None)
                dens = struct.unpack_from(en + 'f', pd[dens_k][3], 0)[0] if dens_k else 0.00004
                h = struct.unpack_from(en + 'f', pd[h_k][3], 0)[0] if h_k else 0.0
                sd = struct.unpack_from(en + 'f', pd['StartDistance'][3], 0)[0] if 'StartDistance' in pd else 0.0
                col4 = b'\x90\x80\x78\x00'
                for ck in ('LightColor', 'OppositeLightColor', 'FogInscatteringColor'):
                    if ck in pd and isinstance(pd[ck][3], bytes) and len(pd[ck][3]) >= 4:
                        col4 = pd[ck][3][:4]
                        break
                if best_fog is None or dens > best_fog[0]:
                    best_fog = (float(dens), float(h), col4, float(sd))
            elif cn == 'PostProcessVolume' and not twfc_pp:
                try:
                    _, pr = parse_props(src, e.data, find_props_start(src, e.data))
                    pd = props_to_dict(pr)
                    if 'Settings' in pd and isinstance(pd['Settings'][3], bytes):
                        _, sprops = parse_props(src, pd['Settings'][3], 0)
                        spd = props_to_dict(sprops)
                        for fk in ('Bloom_Scale', 'Scene_Desaturation'):
                            if fk in spd and len(spd[fk][3]) >= 4:
                                twfc_pp[fk] = struct.unpack_from(en + 'f', spd[fk][3], 0)[0]
                        for vk in ('Scene_HighLights', 'Scene_MidTones', 'Scene_Shadows'):
                            if vk in spd and len(spd[vk][3]) >= 12:
                                twfc_pp[vk] = struct.unpack_from(en + '3f', spd[vk][3], 0)
                except Exception:
                    pass

    # 1. Patch DominantDirectionalLight & Component (or disable if TWFC has no DirectionalLight)
    for i, e in enumerate(dst_art.exports):
        cn = dst_art.export_class_name(e)
        if cn == 'DominantDirectionalLight' and best_dir is not None and best_dir[1] is not None:
            patch_actor_loc_rot(dst_art, i + 1, (0.0, 0.0, 10000.0), _rotator_from_dir_matrix(best_dir[1]))
        elif cn == 'DominantDirectionalLightComponent':
            st = find_props_start(dst_art, e.data)
            tp, props = parse_props(dst_art, e.data, st)
            tail = e.data[tp:]
            buf = bytearray(e.data[:st])
            if best_dir is None:
                saw_en = saw_br = False
                for nm, tn, sn, ai, raw in props:
                    if nm == 'bEnabled' and tn == 'BoolProperty':
                        buf.extend(write_prop_bool(dst_art, 'bEnabled', False, ai))
                        saw_en = True
                    elif nm == 'Brightness' and tn == 'FloatProperty':
                        buf.extend(write_prop_float(dst_art, 'Brightness', 0.0, ai))
                        saw_br = True
                    else:
                        buf.extend(_write_prop_passthrough(dst_art, nm, tn, sn, ai, raw))
                if not saw_en:
                    buf.extend(write_prop_bool(dst_art, 'bEnabled', False))
                if not saw_br:
                    buf.extend(write_prop_float(dst_art, 'Brightness', 0.0))
            else:
                br, _, col4 = best_dir
                cal_br = max(0.35, min(br * 0.9, 2.6))
                saw_br = saw_col = saw_hm = False
                for nm, tn, sn, ai, raw in props:
                    if nm == 'Brightness' and tn == 'FloatProperty':
                        buf.extend(write_prop_float(dst_art, 'Brightness', cal_br, ai))
                        saw_br = True
                    elif nm == 'LightColor' and tn == 'StructProperty':
                        buf.extend(write_prop_struct(dst_art, 'LightColor', 'Color', _desat_bgra(col4, 0.50, 1.0), ai))
                        saw_col = True
                    elif nm == 'bHasLightEverBeenBuiltIntoLightMap' and tn == 'BoolProperty':
                        buf.extend(write_prop_bool(dst_art, 'bHasLightEverBeenBuiltIntoLightMap', False, ai))
                        saw_hm = True
                    elif nm == 'CastDynamicShadows' and tn == 'BoolProperty':
                        buf.extend(write_prop_bool(dst_art, 'CastDynamicShadows', True, ai))
                    elif nm in ('LightAffectsClassification', 'LightingChannels'):
                        continue
                    else:
                        buf.extend(_write_prop_passthrough(dst_art, nm, tn, sn, ai, raw))
                if not saw_br:
                    buf.extend(write_prop_float(dst_art, 'Brightness', cal_br))
                if not saw_col:
                    buf.extend(write_prop_struct(dst_art, 'LightColor', 'Color', _desat_bgra(col4, 0.50, 1.0)))
                if not saw_hm:
                    buf.extend(write_prop_bool(dst_art, 'bHasLightEverBeenBuiltIntoLightMap', False))
                buf.extend(_write_lighting_channels(dst_art, static=False, dynamic=True, bsp=True))
            buf.extend(write_prop_none(dst_art))
            buf.extend(tail)
            e.data = bytes(buf)

    # 2. Patch HeightFog cleanly (clamp density & opacity so skyboxes shine clearly on District/Horizon/Metropolis/Streets)
    exp_dens = min(0.000018, max(0.000006, best_fog[0] * 0.20)) if best_fog is not None else 0.000008
    hf_dens = min(0.0000030, max(0.0000010, best_fog[0] * 0.10)) if best_fog is not None else 0.0000020
    for e in dst_art.exports:
        cn = dst_art.export_class_name(e)
        if cn in ('ExponentialHeightFogComponent', 'HeightFogComponent'):
            st = find_props_start(dst_art, e.data)
            tp, props = parse_props(dst_art, e.data, st)
            tail = e.data[tp:]
            buf = bytearray(e.data[:st])
            saw_maxop = False
            saw_sd = False
            use_dens = exp_dens if cn == 'ExponentialHeightFogComponent' else hf_dens
            for nm, tn, sn, ai, raw in props:
                if nm in ('FogDensity', 'Density') and tn == 'FloatProperty':
                    buf.extend(write_prop_float(dst_art, nm, use_dens, ai))
                elif nm == 'FogMaxOpacity' and tn == 'FloatProperty':
                    buf.extend(write_prop_float(dst_art, nm, 0.30, ai))
                    saw_maxop = True
                elif best_fog is not None and nm in ('FogHeight', 'Height') and tn == 'FloatProperty':
                    buf.extend(write_prop_float(dst_art, nm, best_fog[1], ai))
                elif best_fog is not None and nm in ('OppositeLightColor', 'LightInscatteringColor', 'LightColor') and tn == 'StructProperty':
                    buf.extend(write_prop_struct(dst_art, nm, 'Color', best_fog[2], ai))
                elif nm == 'StartDistance' and tn == 'FloatProperty':
                    sd_val = max(3500.0, best_fog[3]) if (best_fog is not None and cn == 'HeightFogComponent') else (best_fog[3] if best_fog is not None else 3500.0)
                    buf.extend(write_prop_float(dst_art, nm, sd_val, ai))
                    saw_sd = True
                else:
                    buf.extend(_write_prop_passthrough(dst_art, nm, tn, sn, ai, raw))
            if cn == 'ExponentialHeightFogComponent' and not saw_maxop:
                buf.extend(write_prop_float(dst_art, 'FogMaxOpacity', 0.30))
            if cn == 'HeightFogComponent' and not saw_sd:
                buf.extend(write_prop_float(dst_art, 'StartDistance', 3500.0))
            buf.extend(write_prop_none(dst_art))
            buf.extend(tail)
            e.data = bytes(buf)

    # 2b. Patch PostProcessVolume.Settings in dst_art
    _patch_post_process_volumes(dst_art, twfc_pp)

    # 3. Repopulate StaticLightCollectionActor with dynamic non-shadow PointLightComponents
    slca_ref = dst_art.find_export('StaticLightCollectionActor', 'StaticLightCollectionActor')
    if slca_ref is None:
        for i, e in enumerate(dst_art.exports):
            if dst_art.export_class_name(e) == 'StaticLightCollectionActor':
                slca_ref = i + 1
                break
    if slca_ref is None or not twfc_lights:
        return 0, slca_ref, [], twfc_pp

    plc_cls = dst_art.find_import('PointLightComponent', 'Class')
    plc_arch = dst_art.find_import('PointLightComponent0', 'PointLightComponent') or 0
    if plc_cls is None:
        return 0, None, [], twfc_pp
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
        lbuf.extend(write_prop_float(dst_art, 'FalloffExponent', 2.2))
        lbuf.extend(write_prop_struct(dst_art, 'CachedParentToWorld', 'Matrix', mat_bytes))
        lbuf.extend(write_prop_struct(dst_art, 'LightGuid', 'Guid', guid))
        lbuf.extend(write_prop_float(dst_art, 'Brightness', min(br * 0.75, 10.0)))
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

    # Calibrate SkyLight with 65% desaturation + Beast GI bounce approximation
    if best_sky is not None:
        sky_br = max(0.32, min(best_sky[0] * 2.2, 0.52))
        sky_col = _desat_bgra(best_sky[1], 0.65, 1.0)
        sky_lbr = sky_br * 0.85
        sky_lcol = _desat_bgra(best_sky[1], 0.75, 0.80)
    else:
        sky_br = 0.20
        sky_lbr = 0.16
        base_c = best_fog[2] if best_fog is not None else (twfc_lights[0][3] if twfc_lights else b'\x80\x88\x90\xff')
        sky_col = _desat_bgra(base_c, 0.65, 0.90)
        sky_lcol = _desat_bgra(base_c, 0.75, 0.70)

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
            sbuf_l.extend(write_prop_float(dst_art, 'Brightness', sky_br))
            sbuf_l.extend(write_prop_struct(dst_art, 'LightColor', 'Color', sky_col))
            sbuf_l.extend(write_prop_float(dst_art, 'LowerBrightness', sky_lbr))
            sbuf_l.extend(write_prop_struct(dst_art, 'LowerColor', 'Color', sky_lcol))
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

    # 4. Spawn standalone SkyLight + spatially distributed PointLight actors in PersistentLevel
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
            sc_buf.extend(write_prop_float(dst_art, 'Brightness', sky_br))
            sc_buf.extend(write_prop_struct(dst_art, 'LightColor', 'Color', sky_col))
            sc_buf.extend(write_prop_float(dst_art, 'LowerBrightness', sky_lbr))
            sc_buf.extend(write_prop_struct(dst_art, 'LowerColor', 'Color', sky_lcol))
            sc_buf.extend(write_prop_bool(dst_art, 'bEnabled', True))
            sc_buf.extend(_write_lighting_channels(dst_art, static=False, dynamic=True, bsp=True))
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
            chosen_pls = []
            for item in twfc_lights:
                lx, ly, lz = item[0][12], item[0][13], item[0][14]
                if all((lx - c[0][12])**2 + (ly - c[0][13])**2 + (lz - c[0][14])**2 > 650.0**2 for c in chosen_pls):
                    chosen_pls.append(item)
                    if len(chosen_pls) >= 64:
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
                pc_buf.extend(write_prop_float(dst_art, 'Radius', min(max(rad * 0.85, 450.0), 3200.0)))
                pc_buf.extend(write_prop_float(dst_art, 'FalloffExponent', 2.5))
                pc_buf.extend(write_prop_struct(dst_art, 'CachedParentToWorld', 'Matrix', unit_m))
                pc_buf.extend(write_prop_struct(dst_art, 'LightGuid', 'Guid', guid))
                pc_buf.extend(write_prop_float(dst_art, 'Brightness', min(max(br * 0.6, 0.45), 2.6)))
                pc_buf.extend(write_prop_struct(dst_art, 'LightColor', 'Color', col4))
                pc_buf.extend(write_prop_bool(dst_art, 'CastShadows', False))
                pc_buf.extend(write_prop_bool(dst_art, 'CastStaticShadows', False))
                pc_buf.extend(write_prop_bool(dst_art, 'CastDynamicShadows', False))
                pc_buf.extend(write_prop_bool(dst_art, 'bHasLightEverBeenBuiltIntoLightMap', False))
                pc_buf.extend(write_prop_bool(dst_art, 'bForceDynamicLight', True))
                pc_buf.extend(_write_lighting_channels(dst_art, static=False, dynamic=True, bsp=True))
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

    return len(new_lc_refs), slca_ref, extra_light_actors, twfc_pp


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
    lm_info: Optional[Dict[str, Any]] = None,
) -> int:
    cbuf = bytearray(struct.pack('<2i', 0, 0))
    cbuf.extend(write_prop_obj(dst_art, 'StaticMesh', sm_dst_ref))
    if mat_override_refs:
        mcnt = len(mat_override_refs)
        cbuf.extend(write_prop_array(dst_art, 'Materials', struct.pack(f'<I{mcnt}i', mcnt, *mat_override_refs)))
    if scale3d is not None and (abs(scale3d[0] - 1.0) > 1e-4 or abs(scale3d[1] - 1.0) > 1e-4 or abs(scale3d[2] - 1.0) > 1e-4):
        cbuf.extend(write_prop_struct(dst_art, 'Scale3D', 'Vector', struct.pack('<3f', *scale3d)))
    cbuf.extend(write_prop_bool(dst_art, 'bAcceptsLights', True))
    if lm_info is not None:
        cbuf.extend(write_prop_bool(dst_art, 'bAcceptsDynamicLights', True))
        cbuf.extend(write_prop_bool(dst_art, 'bForceDirectLightMap', True))
        cbuf.extend(_write_lighting_channels(dst_art, static=True, dynamic=False, bsp=False))
    else:
        cbuf.extend(write_prop_bool(dst_art, 'bAcceptsDynamicLights', True))
        cbuf.extend(write_prop_bool(dst_art, 'bForceDirectLightMap', False))
        cbuf.extend(write_prop_bool(dst_art, 'bUsePrecomputedShadows', False))
        cbuf.extend(_write_lighting_channels(dst_art, static=False, dynamic=True, bsp=True))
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
    if lm_info is not None:
        # Native TFOC UE3 Ver 846 FStaticMeshComponentLODInfo + FLightMap2D (170 bytes)
        norm_avg_ref, dir_max_ref, scale_dm, cs, cb = lm_info
        cbuf.extend(struct.pack('<B5I', 1, 1, 0, 0, 2, 0))
        cbuf.extend(struct.pack('<i', 0))
        cbuf.extend(struct.pack('<i8f', norm_avg_ref, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0))
        cbuf.extend(struct.pack('<i8f', dir_max_ref, scale_dm[0], scale_dm[1], scale_dm[2], scale_dm[3], 1.0, 1.0, 1.0, 1.0))
        cbuf.extend(struct.pack('<i', 0) + b'\x00' * 32)
        cbuf.extend(struct.pack('<4f', cs[0], cs[1], cb[0], cb[1]))
        cbuf.extend(struct.pack('<IB', 0, 0) + b'\x00' * 16)
    else:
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
    max_tex_dim: int = 1024,
) -> Dict[str, Any]:
    """
    Wipe donor BSP/Havok geometry and inject ALL TWFC StaticMeshCollectionActors,
    standalone StaticMeshActors/StaticInterpActors, BSP UModel geometry, and BlockingVolumes.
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
        'DirectionalLight',
        'PointLight',
        'SpotLight',
        'SkyLight',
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
    num_lights, keep_slca, extra_light_actors, twfc_pp = _port_twfc_lighting(src_pkgs, dst_art)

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
        if cn == 'StaticMeshActor':
            # Completely DROP giant donor skyboxes (rad up to 1.69M uu — moving by -500k still leaves them wrapping the map!)
            try:
                _, ap = parse_props(dst_art, dst_art.exports[aref - 1].data, find_props_start(dst_art, dst_art.exports[aref - 1].data))
                apd = props_to_dict(ap)
                if 'StaticMeshComponent' in apd:
                    sr = struct.unpack_from('<i', apd['StaticMeshComponent'][3], 0)[0]
                    if sr > 0:
                        _, sp = parse_props(dst_art, dst_art.exports[sr - 1].data, 8)
                        spd = props_to_dict(sp)
                        if 'StaticMesh' in spd:
                            sm_nm = (dst_art.obj_name(struct.unpack_from('<i', spd['StaticMesh'][3], 0)[0]) or '').lower()
                            if any(k in sm_nm for k in ('skydome', 'spacedome', 'sky_', 'metrosky')):
                                continue
            except Exception:
                pass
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
        'smcas': 0, 'smcs': 0, 'smas': 0, 'lm_smcs': 0, 'bsp_meshes': 0, 'blk_meshes': 0,
        'tex_ext': 0, 'tex_inl': 0, 'mat_ts': 0, 'mat_tpv': 0, 'mat_fb': 0,
        'bs_conv': 0, 'bs_gen': 0, 'lights': num_lights, 'twfc_pp': twfc_pp,
    }

    last_conv = None
    for art_idx, src_art in enumerate(src_pkgs):
        conv = AssetConverter(src_art, dst_art, tfc, max_tex_dim=max_tex_dim)
        last_conv = conv
        lm_map = convert_twfc_lightmaps_for_pkg(src_art, dst_art, pl_ref, art_idx)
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
                lm_info = lm_map.get(smc_ref)
                dst_smc_ref = _emit_twfc_smc_from_spd(
                    src_art, conv, dst_art, smca_ref, cls_smc, arch_smc,
                    spd, f'TWFC_SMC_{art_idx}_{stats["smcs"]}',
                    lm_info=lm_info,
                )
                if not dst_smc_ref:
                    continue
                dst_smc_refs.append(dst_smc_ref)
                stats['smcs'] += 1
                if lm_info:
                    stats['lm_smcs'] += 1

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

        # 1b. Standalone StaticMeshActors / StaticInterpActors / InterpActors -> SMCA batches
        new_actors.extend(_inject_standalone_smas(
            src_art, conv, dst_art, pl_ref,
            cls_smca, arch_smca, cls_smc, arch_smc, art_idx, stats,
            lm_map=lm_map,
        ))
        # 1c. Intact meshes of TnStaticDestructibleActors -> SMCA batches
        new_actors.extend(_inject_destructible_actors(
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

    # 4. Also inject ALL visual static meshes (SMCAs, SMAs/InterpActors, TnStaticDestructibleActors) + BlockingVolumes from src_base!
    if src_base is not None:
        base_conv = AssetConverter(src_base, dst_art, tfc, max_tex_dim=max_tex_dim)
        b_idx = len(src_pkgs)
        base_lm_map = convert_twfc_lightmaps_for_pkg(src_base, dst_art, pl_ref, b_idx)
        be_b = src_base.big_endian
        en_b = '>' if be_b else '<'
        for e in src_base.exports:
            if src_base.export_class_name(e) != 'StaticMeshCollectionActor':
                continue
            p, props = parse_props(src_base, e.data, 4)
            pd = props_to_dict(props)
            if 'StaticMeshComponents' not in pd:
                continue
            arr = pd['StaticMeshComponents'][3]
            smc_cnt = struct.unpack_from(en_b + 'I', arr, 0)[0]
            if smc_cnt == 0 or len(e.data) - p < smc_cnt * 64:
                continue
            src_smc_refs = list(struct.unpack_from(en_b + f'{smc_cnt}i', arr, 4))
            smca_ref = dst_art.add_export(
                class_index=cls_smca, super_index=0, outer_index=pl_ref,
                obj_name=f'TWFC_SMCA_BASE_{stats["smcas"]}',
                archetype_index=arch_smca, object_flags=0x0007000100000000, data=b'',
            )
            dst_smc_refs = []
            dst_matrices = bytearray()
            for k, smc_ref in enumerate(src_smc_refs):
                if smc_ref <= 0:
                    continue
                smc_exp = src_base.exports[smc_ref - 1]
                _, sprops = parse_props(src_base, smc_exp.data, 8)
                spd = props_to_dict(sprops)
                lm_info = base_lm_map.get(smc_ref)
                dst_smc_ref = _emit_twfc_smc_from_spd(
                    src_base, base_conv, dst_art, smca_ref, cls_smc, arch_smc,
                    spd, f'TWFC_SMC_BASE_{stats["smcs"]}',
                    lm_info=lm_info,
                )
                if not dst_smc_ref:
                    continue
                dst_smc_refs.append(dst_smc_ref)
                if lm_info:
                    stats['lm_smcs'] += 1
                stats['smcs'] += 1
                mat_off = p + k * 64
                if be_b:
                    dst_matrices.extend(struct.pack('<16f', *struct.unpack_from('>16f', e.data, mat_off)))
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

        new_actors.extend(_inject_standalone_smas(
            src_base, base_conv, dst_art, pl_ref,
            cls_smca, arch_smca, cls_smc, arch_smc, b_idx, stats,
        ))
        new_actors.extend(_inject_destructible_actors(
            src_base, base_conv, dst_art, pl_ref,
            cls_smca, arch_smca, cls_smc, arch_smc, b_idx, stats,
        ))
        stats['tex_ext'] += base_conv.stat_tex_ext
        stats['tex_inl'] += base_conv.stat_tex_inline
        stats['mat_ts'] += base_conv.stat_mat_ts
        stats['mat_tpv'] += base_conv.stat_mat_tpv
        stats['mat_fb'] += base_conv.stat_mat_fallback
        stats['bs_conv'] += base_conv.stat_bs_converted
        stats['bs_gen'] += base_conv.stat_bs_generated

        blk_base = base_conv.convert_blocking_volumes(src_base, 'TWFC_BLK_BASE')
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

    # 5. If this map has NO TWFC SkyDome/SpaceDome mesh (e.g. MP_TWFC_Gorge), emit a dark atmospheric dome
    # so looking up through canyon cracks never exposes the uninitialized VR clear-buffer rainbow!
    has_twfc_sky = any(
        dst_art.export_class_name(ex) == 'StaticMesh'
        and (dst_art.obj_name(idx + 1) or '').startswith('TWFC_SM_')
        and any(k in (dst_art.obj_name(idx + 1) or '').lower() for k in ('skydome', 'spacedome', 'sky_dome'))
        for idx, ex in enumerate(dst_art.exports)
    )
    if not has_twfc_sky and last_conv is not None:
        donor_dome = dst_art.find_export('skydome_metro_STAT', 'StaticMesh') or dst_art.find_export('RST_SkydomeTransportLevel_STAT', 'StaticMesh')
        if donor_dome:
            dark_sky_tex = last_conv._create_dxt1_tex_from_mip0('TWFC_DarkSky_Fallback', [(15, 18, 26)] * 64, 8, 8)
            dark_sky_mat = last_conv._clone_skybox_mat('DarkSkyFallback', 999992, dark_sky_tex)
            sky_smca = dst_art.add_export(
                class_index=cls_smca, super_index=0, outer_index=pl_ref,
                obj_name='TWFC_FallbackSky_SMCA', archetype_index=arch_smca,
                object_flags=0x0007000100000000, data=b'',
            )
            sky_smc = _emit_tfoc_smc(
                dst_art, sky_smca, cls_smc, arch_smc, 'TWFC_FallbackSky_SMC',
                donor_dome, mat_override_refs=[dark_sky_mat, dark_sky_mat],
                collide=False, block=False, block_zero=False, block_non_zero=False, block_rb=False,
                scale3d=(15.0, 15.0, 15.0), cast_shadow=False,
            )
            abuf = bytearray(struct.pack('<i', 0))
            abuf.extend(write_prop_array(dst_art, 'StaticMeshComponents', struct.pack('<Ii', 1, sky_smc)))
            abuf.extend(write_prop_none(dst_art))
            abuf.extend(_identity_fmatrix())
            dst_art.exports[sky_smca - 1].data = bytes(abuf)
            new_actors.append(sky_smca)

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


def _rewrite_props_refs_and_overrides(
    pkg: UPKPackage,
    data: bytes,
    ref_map: Dict[int, int],
    strip_names: Set[str],
    loc: Optional[Tuple[float, float, float]] = None,
    rot: Optional[Tuple[int, int, int]] = None,
    hidden: Optional[bool] = None,
    extra_center_point: bool = False,
    extra_props: Optional[Dict[str, Tuple[str, Any]]] = None,
) -> bytes:
    """Rewrite internal ObjectProperty/Components refs via ref_map, strip unwanted props, and apply overrides."""
    start = find_props_start(pkg, data)
    tail_pos, props = parse_props(pkg, data, start)
    tail = data[tail_pos:]
    buf = bytearray(data[:start])
    seen = set()
    for nm, tn, sn, ai, raw in props:
        if nm in strip_names:
            continue
        if nm == 'Location' and tn == 'StructProperty' and loc is not None:
            buf.extend(write_prop_struct(pkg, 'Location', 'Vector', struct.pack('<3f', *loc), ai))
            seen.add('Location')
        elif nm == 'Rotation' and tn == 'StructProperty' and rot is not None:
            buf.extend(write_prop_struct(pkg, 'Rotation', 'Rotator', struct.pack('<3i', *rot), ai))
            seen.add('Rotation')
        elif nm == 'bHidden' and tn == 'BoolProperty' and hidden is not None:
            buf.extend(write_prop_bool(pkg, 'bHidden', hidden, ai))
            seen.add('bHidden')
        elif nm == '_CenterPoint' and tn == 'StructProperty' and extra_center_point and loc is not None:
            buf.extend(write_prop_struct(pkg, '_CenterPoint', 'Vector', struct.pack('<3f', *loc), ai))
            seen.add('_CenterPoint')
        elif extra_props and nm in extra_props:
            etn, eval_v = extra_props[nm]
            if etn == 'ArrayProperty':
                buf.extend(write_prop_array(pkg, nm, eval_v, ai))
            elif etn == 'ByteEnum':
                buf.extend(write_prop_byte_enum(pkg, nm, eval_v, ai))
            elif etn == 'IntProperty':
                buf.extend(write_prop_int(pkg, nm, int(eval_v), ai))
            elif etn == 'BoolProperty':
                buf.extend(write_prop_bool(pkg, nm, bool(eval_v), ai))
            else:
                buf.extend(_write_prop_passthrough(pkg, nm, tn, sn, ai, raw))
            seen.add(nm)
        elif tn == 'ObjectProperty' and isinstance(raw, bytes) and len(raw) >= 4:
            old_r = struct.unpack_from('<i', raw, 0)[0]
            buf.extend(write_prop_obj(pkg, nm, ref_map.get(old_r, old_r), ai))
        elif tn == 'ArrayProperty' and nm == 'Components' and isinstance(raw, bytes) and len(raw) >= 4:
            cnt = struct.unpack_from('<I', raw, 0)[0]
            if len(raw) == 4 + cnt * 4:
                refs = [ref_map.get(r, r) for r in struct.unpack_from(f'<{cnt}i', raw, 4)]
                buf.extend(write_prop_array(pkg, nm, struct.pack(f'<I{cnt}i', cnt, *refs), ai))
            else:
                buf.extend(write_prop_array(pkg, nm, raw, ai))
        else:
            buf.extend(_write_prop_passthrough(pkg, nm, tn, sn, ai, raw))
    if loc is not None and 'Location' not in seen:
        buf.extend(write_prop_struct(pkg, 'Location', 'Vector', struct.pack('<3f', *loc)))
    if rot is not None and 'Rotation' not in seen:
        buf.extend(write_prop_struct(pkg, 'Rotation', 'Rotator', struct.pack('<3i', *rot)))
    if hidden is not None and 'bHidden' not in seen:
        buf.extend(write_prop_bool(pkg, 'bHidden', hidden))
    if extra_center_point and loc is not None and '_CenterPoint' not in seen:
        buf.extend(write_prop_struct(pkg, '_CenterPoint', 'Vector', struct.pack('<3f', *loc)))
    if extra_props:
        for nm, (etn, eval_v) in extra_props.items():
            if nm not in seen:
                if etn == 'ArrayProperty':
                    buf.extend(write_prop_array(pkg, nm, eval_v))
                elif etn == 'ByteEnum':
                    buf.extend(write_prop_byte_enum(pkg, nm, eval_v))
                elif etn == 'IntProperty':
                    buf.extend(write_prop_int(pkg, nm, int(eval_v)))
                elif etn == 'BoolProperty':
                    buf.extend(write_prop_bool(pkg, nm, bool(eval_v)))
    buf.extend(write_prop_none(pkg))
    buf.extend(tail)
    return bytes(buf)


def clone_actor_with_subobjects(
    pkg: UPKPackage,
    src_aref: int,
    new_name: str,
    loc: Tuple[float, float, float],
    rot: Optional[Tuple[int, int, int]] = None,
    extra_props: Optional[Dict[str, Tuple[str, Any]]] = None,
    extra_center_point: bool = False,
) -> int:
    """Clone an actor export and its entire child subobject tree, remapping internal refs cleanly."""
    # BFS all descendants of src_aref
    children_by_outer: Dict[int, List[int]] = {}
    for idx, e in enumerate(pkg.exports):
        children_by_outer.setdefault(e.outer_index, []).append(idx + 1)

    subtree = [src_aref]
    q = [src_aref]
    while q:
        cur = q.pop(0)
        for ch in children_by_outer.get(cur, []):
            subtree.append(ch)
            q.append(ch)

    old_to_new: Dict[int, int] = {}
    for k, old_ref in enumerate(subtree):
        src_e = pkg.exports[old_ref - 1]
        new_outer = src_e.outer_index if old_ref == src_aref else old_to_new[src_e.outer_index]
        nm = new_name if old_ref == src_aref else f'{new_name}_c{k}'
        new_ref = pkg.add_export(
            class_index=src_e.class_index,
            super_index=src_e.super_index,
            outer_index=new_outer,
            obj_name=nm,
            archetype_index=src_e.archetype_index,
            object_flags=src_e.object_flags,
            data=src_e.data,
        )
        old_to_new[old_ref] = new_ref

    # Rewrite actor root and children
    for old_ref in subtree:
        new_ref = old_to_new[old_ref]
        new_e = pkg.exports[new_ref - 1]
        if old_ref == src_aref:
            new_e.data = _rewrite_props_refs_and_overrides(
                pkg, new_e.data, old_to_new,
                strip_names={'Base', 'NavConnections'},
                loc=loc, rot=rot, hidden=False,
                extra_center_point=extra_center_point,
                extra_props=extra_props,
            )
        else:
            try:
                new_e.data = _rewrite_props_refs_and_overrides(
                    pkg, new_e.data, old_to_new, strip_names=set(),
                )
            except Exception:
                pass  # Non-property binary subobjects (e.g. UModel) keep exact bytes
    return old_to_new[src_aref]


def patch_actor_with_extra(
    pkg: UPKPackage,
    exp_ref: int,
    loc: Tuple[float, float, float],
    rot: Optional[Tuple[int, int, int]] = None,
    hidden: Optional[bool] = None,
    extra_center_point: bool = False,
    extra_props: Optional[Dict[str, Tuple[str, Any]]] = None,
) -> None:
    exp = pkg.exports[exp_ref - 1]
    exp.data = _rewrite_props_refs_and_overrides(
        pkg, exp.data, {},
        strip_names={'Base', 'NavConnections'},
        loc=loc, rot=rot, hidden=hidden,
        extra_center_point=extra_center_point,
        extra_props=extra_props,
    )


def _sync_actor_pool(
    dst_base: UPKPackage,
    donor_refs: List[int],
    twfc_items: List[Tuple[Tuple[float, float, float], Tuple[int, int, int]]],
    new_actors: List[int],
    prefix: str,
    z_offset: float = 0.0,
    extra_center_point: bool = False,
    per_item_extra: Optional[List[Optional[Dict[str, Tuple[str, Any]]]]] = None,
) -> List[int]:
    """
    Map donor_refs 1:1 onto twfc_items with zero modulo-stacking:
    - Relocate donor_refs[i] for i < len(donor_refs)
    - Clone donor_refs[0] for i >= len(donor_refs) and append to new_actors
    - Hide unused donor_refs[len(twfc_items):] at -500000 Z
    """
    active_refs: List[int] = []
    if not donor_refs:
        return active_refs
    for i, (loc, rot) in enumerate(twfc_items):
        ploc = (loc[0], loc[1], loc[2] + z_offset)
        ex = per_item_extra[i] if (per_item_extra and i < len(per_item_extra)) else None
        if i < len(donor_refs):
            aref = donor_refs[i]
            patch_actor_with_extra(
                dst_base, aref, ploc, rot, hidden=False,
                extra_center_point=extra_center_point, extra_props=ex,
            )
            active_refs.append(aref)
        else:
            cref = clone_actor_with_subobjects(
                dst_base, donor_refs[0], f'TWFC_{prefix}_{i}',
                ploc, rot, extra_props=ex, extra_center_point=extra_center_point,
            )
            new_actors.append(cref)
            active_refs.append(cref)
    for aref in donor_refs[len(twfc_items):]:
        patch_actor_loc_rot(dst_base, aref, (0.0, 0.0, -500000.0), hidden=True)
    return active_refs


def _extract_inventory_type_name(pkg: UPKPackage, exp_ref: int) -> Optional[str]:
    exp = pkg.exports[exp_ref - 1]
    en = '>' if pkg.big_endian else '<'
    try:
        _, props = parse_props(pkg, exp.data, find_props_start(pkg, exp.data))
        pd = props_to_dict(props)
        for k in ('InventoryType', 'WeaponClass', 'PickupClass', 'DefaultInventoryType'):
            if k in pd and len(pd[k][3]) >= 4:
                return pkg.obj_name(struct.unpack_from(en + 'i', pd[k][3], 0)[0])
    except Exception:
        pass
    return None


def build_mp_map(
    twfc_base_path: str,
    twfc_art_paths: List[str],
    out_prefix: str,
    cooked_pc_dir: str = r'TransGame\CookedPC',
    donor_base_path: str = r'TransGame\CookedPC\MP_Launch_BASE_m.xxx',
    donor_art_path: str = r'TransGame\CookedPC\MP_Launch_ART_m.xxx',
    max_tex_dim: int = 1024,
) -> None:
    """Build MP_TWFC_<Name>_BASE_m.xxx and MP_TWFC_<Name>_ART_m.xxx with 1:1 spawns, pickups, objectives & lighting."""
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
    _disable_donor_lights_in_pkg(dst_base, keep_dominant_dir=False)
    _patch_post_process_volumes(dst_base, st.get('twfc_pp', {}))

    for idx, (nm, fl) in enumerate(dst_base.names):
        if nm == 'MP_Launch_ART_m':
            dst_base.names[idx] = (out_art_name, fl)
    dst_base.rebuild_name_index()

    twfc_cam = None
    twfc_spawns_t0 = []  # (src_ref, loc, rot)
    twfc_spawns_t1 = []
    twfc_ffa_spawns = []
    twfc_clusters_t0 = []  # (cluster_loc, cluster_rot, [src_sp_ref, ...])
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
                twfc_spawns_t1.append((i + 1, lr[0], lr[1]))
            else:
                twfc_spawns_t0.append((i + 1, lr[0], lr[1]))
        elif cn in ('TnFreeForAllPlayerStart', 'PlayerStart'):
            twfc_ffa_spawns.append((i + 1, *extract_actor_loc_rot(src_base, i + 1)))
        elif cn == 'TnSpawnCluster':
            lr = extract_actor_loc_rot(src_base, i + 1)
            _, cpr = parse_props(src_base, e.data, find_props_start(src_base, e.data))
            cpd = props_to_dict(cpr)
            sp_refs = []
            c_team = 0
            if 'SpawnPoints' in cpd:
                sraw = cpd['SpawnPoints'][3]
                scnt = struct.unpack_from(src_en + 'I', sraw, 0)[0]
                for sref in struct.unpack_from(src_en + f'{scnt}i', sraw, 4):
                    if sref > 0:
                        if _extract_team_idx(src_base, sref) == 1:
                            c_team = 1
                        sp_refs.append(sref)
            (twfc_clusters_t1 if c_team == 1 else twfc_clusters_t0).append((lr[0], lr[1], sp_refs))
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

    dst_pl = dst_base.find_export('PersistentLevel', 'Level')
    old_actors = get_level_actors(dst_base, dst_pl)

    HIDE_BASE_CLASSES = {
        'BlockingVolume', 'HmPlayerOnlyBlockingVolume', 'TnJumpPad', 'DynamicBlockingVolume',
        'PointLight', 'SpotLight', 'DirectionalLight', 'SkyLight', 'DominantDirectionalLight',
        'PointLightToggleable', 'StaticLightCollectionActor',
    }
    new_actors: List[int] = []
    donor_ps_t0: List[int] = []
    donor_ps_t1: List[int] = []
    donor_clusters: List[int] = []
    donor_dom: List[int] = []
    donor_flag: List[int] = []
    donor_hh: List[int] = []
    donor_hp: List[int] = []
    donor_am: List[int] = []
    donor_pf: List[int] = []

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
        elif cn == 'TnTeamPlayerStart':
            (donor_ps_t1 if _extract_team_idx(dst_base, aref) == 1 else donor_ps_t0).append(aref)
        elif cn == 'TnSpawnCluster':
            donor_clusters.append(aref)
        elif cn == 'TnDominationPoint':
            donor_dom.append(aref)
        elif cn == 'TnFlagPoint':
            donor_flag.append(aref)
        elif cn == 'TnHeadHunterReturnPoint':
            donor_hh.append(aref)
        elif cn == 'TnHealthPickupFactory':
            donor_hp.append(aref)
        elif cn == 'TnAmmoCratePickupFactory':
            donor_am.append(aref)
        elif cn == 'TnPickupFactory':
            donor_pf.append(aref)
        new_actors.append(aref)

    # Prefer TnEquipmentPickupHealthRegen as first template for OverShield
    donor_pf.sort(key=lambda r: 0 if 'HealthRegen' in (_extract_inventory_type_name(dst_base, r) or '') else 1)

    # 1:1 Team 0 & Team 1 PlayerStarts
    act_t0 = _sync_actor_pool(
        dst_base, donor_ps_t0, [(l, r) for _, l, r in twfc_spawns_t0],
        new_actors, 'PS_T0', z_offset=45.0,
    )
    act_t1 = _sync_actor_pool(
        dst_base, donor_ps_t1, [(l, r) for _, l, r in twfc_spawns_t1],
        new_actors, 'PS_T1', z_offset=45.0,
    )
    src_sp_to_dst: Dict[int, int] = {}
    for (sref, _, _), dref in zip(twfc_spawns_t0, act_t0):
        src_sp_to_dst[sref] = dref
    for (sref, _, _), dref in zip(twfc_spawns_t1, act_t1):
        src_sp_to_dst[sref] = dref

    # 1:1 TnSpawnClusters with exact child SpawnPoints refs
    all_clusters = twfc_clusters_t0 + twfc_clusters_t1
    cluster_extras: List[Optional[Dict[str, Tuple[str, Any]]]] = []
    for _, _, sp_refs in all_clusters:
        mapped = [src_sp_to_dst[r] for r in sp_refs if r in src_sp_to_dst]
        if mapped:
            cluster_extras.append({'SpawnPoints': ('ArrayProperty', struct.pack(f'<I{len(mapped)}i', len(mapped), *mapped))})
        else:
            cluster_extras.append(None)
    _sync_actor_pool(
        dst_base, donor_clusters, [(cl, cr) for cl, cr, _ in all_clusters],
        new_actors, 'Cluster', z_offset=45.0, extra_center_point=True,
        per_item_extra=cluster_extras,
    )

    # 1:1 Pickups & Objectives (exact WFC coordinates, Z offset = 0.0!)
    act_hp = _sync_actor_pool(dst_base, donor_hp, twfc_health, new_actors, 'HP', z_offset=0.0)
    act_am = _sync_actor_pool(dst_base, donor_am, twfc_ammo, new_actors, 'AMMO', z_offset=0.0)
    act_os = _sync_actor_pool(dst_base, donor_pf, twfc_os, new_actors, 'OS', z_offset=0.0)
    act_dom = _sync_actor_pool(dst_base, donor_dom, twfc_dom, new_actors, 'DOM', z_offset=0.0)
    act_flag = _sync_actor_pool(dst_base, donor_flag, twfc_flag, new_actors, 'FLAG', z_offset=0.0)
    act_hh = _sync_actor_pool(dst_base, donor_hh, twfc_koth, new_actors, 'KOTH', z_offset=0.0)

    patch_level_actors(dst_base, dst_pl, new_actors)

    all_spawns = twfc_spawns_t0 + twfc_spawns_t1
    if all_spawns:
        min_z = min(loc[2] for _, loc, _ in all_spawns)
        patch_world_killz(dst_base, min_z - 2500.0)

    dst_base.save_tfoc(out_base_path)
    print(
        f'[{out_prefix}] BASE saved: t0={len(act_t0)} t1={len(act_t1)} clusters={len(all_clusters)} '
        f'dom={len(act_dom)} flag={len(act_flag)} hp={len(act_hp)} ammo={len(act_am)} os={len(act_os)} '
        f'size={os.path.getsize(out_base_path) / (1024*1024):.1f} MB'
    )


_ESC_WEAPON_ROLE_MAP = {
    'TnWeaponHeavyMG': ['TnWeaponHeavyMG', 'TnWeaponAssaultRifle'],
    'TnWeaponBurstRifle': ['TnWeaponBurstRifle', 'TnWeaponAssaultRifle'],
    'TnWeaponGrenadeLauncher': ['TnWeaponGrenadeLauncher', 'TnWeaponClusterCannon'],
    'TnWeaponRocketLauncher': ['TnWeaponRocketLauncher', 'TnWeaponBazooka'],
    'TnWeaponHeavyRocketTurret': ['TnWeaponRocketLauncher', 'TnWeaponBazooka'],
    'TnWeaponShotgun': ['TnWeaponShotgun'],
    'TnWeaponEmpShotgun': ['TnWeaponIonBlaster', 'TnWeaponAoESlow', 'TnWeaponShotgun'],
    'TnWeaponSniperRifle': ['TnWeaponSniperRifle'],
    'TnWeaponHeavyPistol': ['TnWeaponHeavyPistol', 'TnWeaponAssaultRifle'],
    'TnWeaponGatlingGun': ['TnWeaponHeavyMG', 'TnWeaponAssaultRifle'],
    'TnWeaponPlasmaCannon': ['TnWeaponClusterCannon', 'TnWeaponBazooka'],
    'TnWeaponRepairRay': ['TnWeaponDrainGun'],
    'TnWeaponFlakGrenades': ['TnEquipmentPickupMinePooper', 'TnWeaponGrenadeLauncher'],
    'TnWeaponFlashBangs': ['TnEquipmentPickupFastAbilityCooldown', 'TnEquipmentPickupRollerSphereGravityAura'],
    'TnWeaponHealGrenades': ['TnEquipmentPickupHealthRegen'],
    'TnWeaponKamikazeMines': ['TnEquipmentPickupMinePooper'],
}


def build_esc_map(
    twfc_base_path: str,
    twfc_art_paths: List[str],
    out_prefix: str,
    autobot_players: bool = True,
    cooked_pc_dir: str = r'TransGame\CookedPC',
    max_tex_dim: int = 1024,
) -> None:
    """
    Build ESC_TWFC_<Name>_BASE_m.xxx and ESC_TWFC_<Name>_ART_m.xxx with 1:1 WFC stations, spawns & lighting.
    autobot_players=True  -> clones ESC_Gladiator (Decepticon waves)
    autobot_players=False -> clones ESC_Iacon (Autobot waves)
    """
    tfc = TFCIndex()
    src_base = UPKPackage.load(twfc_base_path)
    donor_prefix = 'ESC_Gladiator' if autobot_players else 'ESC_Iacon'
    donor_base_path = os.path.join(cooked_pc_dir, f'{donor_prefix}_BASE_m.xxx')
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
    _disable_donor_lights_in_pkg(dst_base, keep_dominant_dir=False)
    _patch_post_process_volumes(dst_base, st.get('twfc_pp', {}))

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
    twfc_stations: List[Tuple[str, Optional[str], Tuple[float, float, float], Tuple[int, int, int]]] = []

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
        elif cn in ('TnWeaponPickupFactory', 'TnAmmoCratePickupFactory', 'TnHealthPickupFactory', 'TnOverShieldPickupFactory', 'TnPickupFactory'):
            _, ppr = parse_props(src_base, e.data, find_props_start(src_base, e.data))
            ppd = props_to_dict(ppr)
            if 'bHidden' in ppd and bool(ppd['bHidden'][3]):
                continue
            loc, rot = extract_actor_loc_rot(src_base, i + 1)
            inv = _extract_inventory_type_name(src_base, i + 1)
            twfc_stations.append((cn, inv, loc, rot))

    if not twfc_pstarts and twfc_surv_spawns:
        twfc_pstarts = [twfc_surv_spawns[0]]

    med_z = sorted(loc[2] for loc, _ in twfc_pstarts)[len(twfc_pstarts) // 2]
    ground_ssps = [s for s in twfc_surv_spawns if abs(s[0][2] - med_z) <= 1800.0]
    if len(ground_ssps) < 4 and twfc_surv_spawns:
        ground_ssps = sorted(twfc_surv_spawns, key=lambda s: abs(s[0][2] - med_z))
    high_ssps = [s for s in twfc_surv_spawns if abs(s[0][2] - med_z) > 1800.0]

    dst_pl = dst_base.find_export('PersistentLevel', 'Level')
    old_actors = get_level_actors(dst_base, dst_pl)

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
        'PointLight',
        'SpotLight',
        'DirectionalLight',
        'SkyLight',
        'DominantDirectionalLight',
        'PointLightToggleable',
        'StaticLightCollectionActor',
        'TnInteractCurrencyReceptacle',
        'TnInteractCurrencyReceptacleMultiUse',
        'TnInteractLootBox',
        'TnInteractSurvivalWeaponUpgradeConsole',
    }
    new_actors: List[int] = []
    placed_loc_by_ref: Dict[int, Tuple[float, float, float]] = {}
    cluster_refs: List[int] = []
    donor_kiosks_by_inv: Dict[str, List[int]] = {}
    all_donor_kiosks: List[int] = []
    donor_player_ssps: List[int] = []
    donor_air_ssps: List[int] = []
    donor_ground_ssps: List[int] = []

    c_ps = c_asp = c_pn = c_tac = 0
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
        elif cn == 'TnSurvivalSpawnPoint':
            if aref in player_ssp_refs:
                donor_player_ssps.append(aref)
            elif aref in air_ssp_refs:
                donor_air_ssps.append(aref)
            else:
                donor_ground_ssps.append(aref)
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
        elif cn == 'TnPickupFactoryPurchasable':
            inv = _extract_inventory_type_name(dst_base, aref) or 'Unknown'
            donor_kiosks_by_inv.setdefault(inv, []).append(aref)
            all_donor_kiosks.append(aref)
        new_actors.append(aref)

    # 1:1 PlayerStart SurvivalSpawnPoints (no duplicates!)
    act_pssp = _sync_actor_pool(dst_base, donor_player_ssps, twfc_pstarts, new_actors, 'PSSP', z_offset=45.0)
    for r, (loc, _) in zip(act_pssp, twfc_pstarts):
        placed_loc_by_ref[r] = (loc[0], loc[1], loc[2] + 45.0)

    # 1:1 Ground AI SurvivalSpawnPoints (no modulo-stacking!)
    act_gssp = _sync_actor_pool(dst_base, donor_ground_ssps, ground_ssps, new_actors, 'GSSP', z_offset=45.0)
    for r, (loc, _) in zip(act_gssp, ground_ssps):
        placed_loc_by_ref[r] = (loc[0], loc[1], loc[2] + 45.0)

    # 1:1 Air AI SurvivalSpawnPoints
    src_air = twfc_air_nodes if twfc_air_nodes else high_ssps
    act_assp = _sync_actor_pool(dst_base, donor_air_ssps, src_air, new_actors, 'ASSP', z_offset=150.0)
    for r, (loc, _) in zip(act_assp, src_air):
        placed_loc_by_ref[r] = (loc[0], loc[1], loc[2] + 150.0)

    # 1:1 Typed Escalation Stations (match by InventoryType, clone when needed, hide unused!)
    templates_by_inv = {k: v[0] for k, v in donor_kiosks_by_inv.items() if v}
    free_by_inv = {k: list(v) for k, v in donor_kiosks_by_inv.items()}
    used_kiosks: Set[int] = set()
    c_kiosk = 0

    def _resolve_donor_inv(src_cn: str, src_inv: Optional[str]) -> Optional[str]:
        if src_cn == 'TnAmmoCratePickupFactory':
            cands = ['TnAmmoCratePickup', 'TnAmmoCratePickupHeavy']
        elif src_cn == 'TnHealthPickupFactory':
            cands = ['TnHealthPickup']
        elif src_cn == 'TnOverShieldPickupFactory':
            cands = ['TnEquipmentPickupBarrier', 'TnEquipmentPickupHealthRegen']
        else:
            cands = _ESC_WEAPON_ROLE_MAP.get(src_inv or '', ['TnWeaponAssaultRifle', 'TnWeaponHeavyMG'])
        for c in cands:
            if c in templates_by_inv:
                return c
        return next(iter(templates_by_inv.keys()), None)

    for s_idx, (src_cn, src_inv, loc, rot) in enumerate(twfc_stations):
        d_inv = _resolve_donor_inv(src_cn, src_inv)
        if not d_inv:
            continue
        pool = free_by_inv.get(d_inv, [])
        if pool:
            kref = pool.pop(0)
            patch_actor_loc_rot(dst_base, kref, loc, rot, hidden=False)
            used_kiosks.add(kref)
        else:
            tmpl = templates_by_inv[d_inv]
            kref = clone_actor_with_subobjects(dst_base, tmpl, f'TWFC_Kiosk_{s_idx}', loc, rot)
            new_actors.append(kref)
            used_kiosks.add(kref)
        c_kiosk += 1

    # Hide all unused donor kiosks so zero phantom stations exist!
    for kref in all_donor_kiosks:
        if kref not in used_kiosks:
            patch_actor_loc_rot(dst_base, kref, (0.0, 0.0, -500000.0), hidden=True)

    # Place each TnSpawnClusterSurvival at centroid of its active SpawnPoints (hide empty clusters)
    c_sc = 0
    for aref in cluster_refs:
        pts_locs = [placed_loc_by_ref[r] for r in cluster_pts.get(aref, []) if r in placed_loc_by_ref]
        if pts_locs:
            cloc = (
                sum(p[0] for p in pts_locs) / len(pts_locs),
                sum(p[1] for p in pts_locs) / len(pts_locs),
                sum(p[2] for p in pts_locs) / len(pts_locs),
            )
            patch_actor_loc_rot(dst_base, aref, cloc, (0, 0, 0), hidden=False, extra_center_point=True)
            c_sc += 1
        else:
            patch_actor_loc_rot(dst_base, aref, (0.0, 0.0, -500000.0), hidden=True)

    patch_level_actors(dst_base, dst_pl, new_actors)
    if twfc_pstarts:
        min_z = min(loc[2] for loc, _ in (twfc_pstarts + ground_ssps))
        patch_world_killz(dst_base, min_z - 2500.0)

    dst_base.save_tfoc(out_base_path)
    print(
        f'[{out_prefix}] ESC BASE saved: pstarts={len(act_pssp)}, clusters={c_sc}, '
        f'surv_spawns={len(act_gssp)}, kiosks={c_kiosk}/{len(twfc_stations)}, '
        f'size={os.path.getsize(out_base_path) / (1024*1024):.1f} MB'
    )


if __name__ == '__main__':
    build_mp_map(
        twfc_base_path=r'C:\Games\Transformers - War for Cybertron\TransGame\CookedPC\MP_UND_Gorge_BASE_m.xxx',
        twfc_art_paths=[r'C:\Games\Transformers - War for Cybertron\TransGame\CookedPC\MP_UND_Gorge_ART_m.xxx'],
        out_prefix='MP_TWFC_Gorge',
    )
