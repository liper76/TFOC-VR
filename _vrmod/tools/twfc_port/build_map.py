"""
TWFC -> TFOC Map Builder (MP & Escalation).
Builds native TFOC Ver 846/181 _BASE_m.xxx + _ART_m.xxx packages from TWFC maps.
"""
import os
import sys
import struct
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


def get_level_actors(pkg: UPKPackage, level_ref: int) -> List[int]:
    exp = pkg.exports[level_ref - 1]
    d = exp.data
    p, _ = parse_props(pkg, d, 4)
    _, cnt = struct.unpack_from('<iI', d, p)
    return list(struct.unpack_from(f'<{cnt}i', d, p + 8))


def extract_actor_loc_rot(pkg: UPKPackage, exp_ref: int) -> Tuple[Tuple[float, float, float], Tuple[int, int, int]]:
    exp = pkg.exports[exp_ref - 1]
    start = find_props_start(pkg, exp.data)
    _, props = parse_props(pkg, exp.data, start)
    pd = props_to_dict(props)
    loc = read_fvec(pd['Location'][3], pkg.big_endian) if 'Location' in pd else (0.0, 0.0, 0.0)
    rot = read_frot(pd['Rotation'][3], pkg.big_endian) if 'Rotation' in pd else (0, 0, 0)
    return loc, rot


def patch_actor_loc_rot(pkg: UPKPackage, exp_ref: int, loc: Tuple[float, float, float], rot: Optional[Tuple[int, int, int]] = None) -> None:
    """Patch Location (and optionally Rotation) on an existing TFOC actor export."""
    exp = pkg.exports[exp_ref - 1]
    start = find_props_start(pkg, exp.data)
    tail_pos, props = parse_props(pkg, exp.data, start)
    tail = exp.data[tail_pos:]
    buf = bytearray(exp.data[:start])  # preserve NetIndex + StateFrame if any
    has_loc = False
    has_rot = False
    for nm, tn, sn, ai, raw in props:
        if nm == 'Location' and tn == 'StructProperty':
            buf.extend(write_prop_struct(pkg, 'Location', 'Vector', struct.pack('<3f', *loc), ai))
            has_loc = True
        elif nm == 'Rotation' and tn == 'StructProperty' and rot is not None:
            buf.extend(write_prop_struct(pkg, 'Rotation', 'Rotator', struct.pack('<3i', *rot), ai))
            has_rot = True
        else:
            if tn == 'StructProperty':
                buf.extend(write_prop_struct(pkg, nm, sn, raw, ai))
            elif tn == 'ArrayProperty':
                buf.extend(write_prop_array(pkg, nm, raw, ai))
            elif tn == 'ObjectProperty':
                buf.extend(write_prop_obj(pkg, nm, struct.unpack_from('<i', raw, 0)[0], ai))
            elif tn == 'BoolProperty':
                buf.extend(write_prop_bool(pkg, nm, bool(raw), ai))
            elif tn == 'FloatProperty':
                buf.extend(write_prop_float(pkg, nm, struct.unpack_from('<f', raw, 0)[0], ai))
            elif tn == 'IntProperty':
                buf.extend(write_prop_int(pkg, nm, struct.unpack_from('<i', raw, 0)[0], ai))
            elif tn == 'NameProperty':
                ni, nnum = struct.unpack_from('<ii', raw, 0)
                buf.extend(write_prop_name(pkg, nm, pkg.names[ni][0], nnum, ai))
            elif tn == 'ByteProperty':
                buf.extend(struct.pack('<6i', pkg.add_name(nm), 0, pkg.add_name('ByteProperty'), 0, len(raw), ai) + raw)
            else:
                buf.extend(struct.pack('<6i', pkg.add_name(nm), 0, pkg.add_name(tn), 0, len(raw), ai) + raw)
    if not has_loc:
        buf.extend(write_prop_struct(pkg, 'Location', 'Vector', struct.pack('<3f', *loc)))
    if rot is not None and not has_rot:
        buf.extend(write_prop_struct(pkg, 'Rotation', 'Rotator', struct.pack('<3i', *rot)))
    buf.extend(write_prop_none(pkg))
    buf.extend(tail)
    exp.data = bytes(buf)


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
            if tn == 'StructProperty':
                buf.extend(write_prop_struct(pkg, nm, sn, raw, ai))
            elif tn == 'ArrayProperty':
                buf.extend(write_prop_array(pkg, nm, raw, ai))
            elif tn == 'ObjectProperty':
                buf.extend(write_prop_obj(pkg, nm, struct.unpack_from('<i', raw, 0)[0], ai))
            elif tn == 'BoolProperty':
                buf.extend(write_prop_bool(pkg, nm, bool(raw), ai))
            elif tn == 'FloatProperty':
                buf.extend(write_prop_float(pkg, nm, struct.unpack_from('<f', raw, 0)[0], ai))
            elif tn == 'IntProperty':
                buf.extend(write_prop_int(pkg, nm, struct.unpack_from('<i', raw, 0)[0], ai))
            elif tn == 'NameProperty':
                ni, nnum = struct.unpack_from('<ii', raw, 0)
                buf.extend(write_prop_name(pkg, nm, pkg.names[ni][0], nnum, ai))
            else:
                buf.extend(struct.pack('<6i', pkg.add_name(nm), 0, pkg.add_name(tn), 0, len(raw), ai) + raw)
    if not wrote:
        buf.extend(write_prop_float(pkg, 'KillZ', kill_z))
    buf.extend(write_prop_none(pkg))
    buf.extend(tail)
    exp.data = bytes(buf)


def inject_twfc_art(src_art_paths: List[str], dst_art: UPKPackage, tfc: TFCIndex, max_tex_dim: int = 512) -> Tuple[int, int]:
    """
    Clear donor geometry from dst_art PersistentLevel and inject all converted
    TWFC StaticMeshCollectionActors from one or more src_art_paths.
    Returns (num_smcas_added, num_smcs_added).
    """
    pl_ref = dst_art.find_export('PersistentLevel', 'Level')
    if pl_ref is None:
        raise RuntimeError('PersistentLevel not found in donor ART package')

    # Only drop pure static geometry that Kismet never references; relocate any Kismet-able donor props out of sight
    DROP_ART_CLASSES = {
        'StaticMeshCollectionActor',
        'ModelComponent',
        'BRUSH',
        'Terrain',
        'StaticLightCollectionActor',
    }
    HIDE_ART_CLASSES = {
        'StaticInterpActor',
        'InterpActor',
        'Emitter',
        'LensFlareSource',
        'TnStaticDestructibleActor',
        'StaticMeshActor',
    }
    old_actors = get_level_actors(dst_art, pl_ref)
    new_actors = []
    for aref in old_actors:
        if aref <= 0:
            continue
        cn = dst_art.export_class_name(dst_art.exports[aref - 1])
        if cn in DROP_ART_CLASSES:
            continue
        if cn in HIDE_ART_CLASSES:
            patch_actor_loc_rot(dst_art, aref, (0.0, 0.0, -50000.0))
        new_actors.append(aref)

    # Find donor StaticMeshCollectionActor & StaticMeshComponent archetype/class indices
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

    total_smca = 0
    total_smc = 0

    for art_idx, src_path in enumerate(src_art_paths):
        src_art = UPKPackage.load(src_path)
        conv = AssetConverter(src_art, dst_art, tfc, max_tex_dim=max_tex_dim)
        be = src_art.big_endian
        en = '>' if be else '<'

        for i, e in enumerate(src_art.exports):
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

            # Reserve export index for the new StaticMeshCollectionActor first
            smca_name = f'TWFC_SMCA_{art_idx}_{total_smca}'
            smca_ref = dst_art.add_export(
                class_index=cls_smca,
                super_index=0,
                outer_index=pl_ref,
                obj_name=smca_name,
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
                if 'StaticMesh' not in spd:
                    continue
                sm_src_ref = struct.unpack_from(en + 'i', spd['StaticMesh'][3], 0)[0]
                sm_dst_ref = conv.convert_static_mesh(sm_src_ref)
                if not sm_dst_ref:
                    continue

                # Build clean TFOC StaticMeshComponent (8-byte UComponent header + props + LODData.Num=0)
                cbuf = bytearray(struct.pack('<2i', 0, 0))
                cbuf.extend(write_prop_obj(dst_art, 'StaticMesh', sm_dst_ref))
                if 'Materials' in spd:
                    mraw = spd['Materials'][3]
                    mcnt = struct.unpack_from(en + 'I', mraw, 0)[0]
                    mrefs = [conv.convert_material(r) for r in struct.unpack_from(en + f'{mcnt}i', mraw, 4)]
                    cbuf.extend(write_prop_array(dst_art, 'Materials', struct.pack(f'<I{mcnt}i', mcnt, *mrefs)))
                cbuf.extend(write_prop_bool(dst_art, 'bAcceptsLights', True))
                cbuf.extend(write_prop_bool(dst_art, 'bForceDirectLightMap', False))
                cbuf.extend(write_prop_bool(dst_art, 'bUsePrecomputedShadows', False))
                cbuf.extend(write_prop_bool(dst_art, 'CollideActors', True))
                cbuf.extend(write_prop_bool(dst_art, 'BlockActors', True))
                cbuf.extend(write_prop_bool(dst_art, 'BlockZeroExtent', True))
                cbuf.extend(write_prop_bool(dst_art, 'BlockNonZeroExtent', True))
                if 'HiddenGame' in spd and spd['HiddenGame'][3]:
                    cbuf.extend(write_prop_bool(dst_art, 'HiddenGame', True))
                cbuf.extend(write_prop_none(dst_art))
                cbuf.extend(struct.pack('<BI', 1, 0) + b'\x00' * 16)  # 1B flag + 4B LODData.Num=0 + 16B FGuid

                dst_smc_ref = dst_art.add_export(
                    class_index=cls_smc,
                    super_index=0,
                    outer_index=smca_ref,
                    obj_name=f'TWFC_SMC_{art_idx}_{total_smc}',
                    archetype_index=arch_smc,
                    object_flags=0x0007000400000400,
                    data=bytes(cbuf),
                )
                dst_smc_refs.append(dst_smc_ref)
                total_smc += 1

                # Copy 64-byte FMatrix (swap floats if BE)
                mat_off = p + k * 64
                if be:
                    vals = struct.unpack_from('>16f', e.data, mat_off)
                    dst_matrices.extend(struct.pack('<16f', *vals))
                else:
                    dst_matrices.extend(e.data[mat_off:mat_off + 64])

            if not dst_smc_refs:
                continue

            # Finalize StaticMeshCollectionActor data
            abuf = bytearray(struct.pack('<i', 0))
            abuf.extend(write_prop_array(dst_art, 'StaticMeshComponents', struct.pack(f'<I{len(dst_smc_refs)}i', len(dst_smc_refs), *dst_smc_refs)))
            abuf.extend(write_prop_none(dst_art))
            abuf.extend(dst_matrices)
            dst_art.exports[smca_ref - 1].data = bytes(abuf)
            new_actors.append(smca_ref)
            total_smca += 1

    patch_level_actors(dst_art, pl_ref, new_actors)
    return total_smca, total_smc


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
    out_art_name = f'{out_prefix}_ART_m'
    out_base_name = f'{out_prefix}_BASE_m'
    out_art_path = os.path.join(cooked_pc_dir, out_art_name + '.xxx')
    out_base_path = os.path.join(cooked_pc_dir, out_base_name + '.xxx')

    # 1. Build ART package
    print(f'[{out_prefix}] Building ART -> {out_art_path}')
    dst_art = UPKPackage.load(donor_art_path)
    n_smca, n_smc = inject_twfc_art(twfc_art_paths, dst_art, tfc, max_tex_dim=max_tex_dim)
    dst_art.save_tfoc(out_art_path)
    print(f'[{out_prefix}] ART saved: {n_smca} SMCAs, {n_smc} SMCs, size={os.path.getsize(out_art_path) / (1024*1024):.1f} MB')

    # 2. Build BASE package
    print(f'[{out_prefix}] Building BASE -> {out_base_path}')
    src_base = UPKPackage.load(twfc_base_path)
    dst_base = UPKPackage.load(donor_base_path)

    # Rename streaming level reference MP_Launch_ART_m -> out_art_name
    for idx, (nm, fl) in enumerate(dst_base.names):
        if nm == 'MP_Launch_ART_m':
            dst_base.names[idx] = (out_art_name, fl)
    dst_base.rebuild_name_index()

    # Collect TWFC gameplay actor locations
    twfc_spawns = []
    twfc_clusters = []
    twfc_dom = []
    twfc_flag = []
    twfc_koth = []
    twfc_health = []
    twfc_ammo = []
    twfc_os = []

    src_pl = src_base.find_export('PersistentLevel', 'Level')
    for i, e in enumerate(src_base.exports):
        if e.outer_index != src_pl:
            continue
        cn = src_base.export_class_name(e)
        if cn in ('TnTeamPlayerStart', 'TnFreeForAllPlayerStart', 'PlayerStart'):
            twfc_spawns.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn == 'TnSpawnCluster':
            twfc_clusters.append(extract_actor_loc_rot(src_base, i + 1))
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

    # Relocate donor gameplay actors; move donor BlockingVolumes / JumpPads to -50000 instead of dropping (keeps WorldInfo valid!)
    dst_pl = dst_base.find_export('PersistentLevel', 'Level')
    old_actors = get_level_actors(dst_base, dst_pl)
    HIDE_BASE_CLASSES = {'BlockingVolume', 'HmPlayerOnlyBlockingVolume', 'TnJumpPad', 'DynamicBlockingVolume'}
    new_actors = []

    c_spawn = c_clust = c_dom = c_flag = c_hh = c_hp = c_am = c_pf = 0
    for aref in old_actors:
        if aref <= 0:
            continue
        cn = dst_base.export_class_name(dst_base.exports[aref - 1])
        if cn in HIDE_BASE_CLASSES:
            patch_actor_loc_rot(dst_base, aref, (0.0, 0.0, -50000.0))
            new_actors.append(aref)
            continue
        if cn == 'TnTeamPlayerStart' and twfc_spawns:
            loc, rot = twfc_spawns[c_spawn % len(twfc_spawns)]
            # Raise slightly by +20 UU so pawn capsule never clips floor on spawn
            patch_actor_loc_rot(dst_base, aref, (loc[0], loc[1], loc[2] + 20.0), rot)
            c_spawn += 1
        elif cn == 'TnSpawnCluster' and twfc_clusters:
            loc, rot = twfc_clusters[c_clust % len(twfc_clusters)]
            patch_actor_loc_rot(dst_base, aref, (loc[0], loc[1], loc[2] + 20.0), rot)
            c_clust += 1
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

    # Set safe KillZ below lowest spawn
    if twfc_spawns:
        min_z = min(loc[2] for loc, _ in twfc_spawns)
        patch_world_killz(dst_base, min_z - 2500.0)

    dst_base.save_tfoc(out_base_path)
    print(f'[{out_prefix}] BASE saved: spawns={c_spawn}, dom={c_dom}, flag={c_flag}, hp={c_hp}, ammo={c_am}, size={os.path.getsize(out_base_path) / (1024*1024):.1f} MB')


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
    donor_prefix = 'ESC_Gladiator' if autobot_players else 'ESC_Iacon'
    donor_base_path = os.path.join(cooked_pc_dir, f'{donor_prefix}_BASE_m.xxx')
    donor_art_path = os.path.join(cooked_pc_dir, f'{donor_prefix}_ART_m.xxx')
    donor_art_name = f'{donor_prefix}_ART_m'

    out_art_name = f'{out_prefix}_ART_m'
    out_base_name = f'{out_prefix}_BASE_m'
    out_art_path = os.path.join(cooked_pc_dir, out_art_name + '.xxx')
    out_base_path = os.path.join(cooked_pc_dir, out_base_name + '.xxx')

    # 1. Build ART package
    print(f'[{out_prefix}] Building ESC ART ({donor_prefix}) -> {out_art_path}')
    dst_art = UPKPackage.load(donor_art_path)
    n_smca, n_smc = inject_twfc_art(twfc_art_paths, dst_art, tfc, max_tex_dim=max_tex_dim)
    dst_art.save_tfoc(out_art_path)
    print(f'[{out_prefix}] ESC ART saved: {n_smca} SMCAs, {n_smc} SMCs, size={os.path.getsize(out_art_path) / (1024*1024):.1f} MB')

    # 2. Build BASE package
    print(f'[{out_prefix}] Building ESC BASE ({donor_prefix}) -> {out_base_path}')
    src_base = UPKPackage.load(twfc_base_path)
    dst_base = UPKPackage.load(donor_base_path)

    for idx, (nm, fl) in enumerate(dst_base.names):
        if nm == donor_art_name:
            dst_base.names[idx] = (out_art_name, fl)
    dst_base.rebuild_name_index()

    twfc_pstarts = []
    twfc_surv_spawns = []
    twfc_air_nodes = []
    twfc_weapons = []
    twfc_ammo_hp = []
    twfc_path_nodes = []

    src_pl = src_base.find_export('PersistentLevel', 'Level')
    for i, e in enumerate(src_base.exports):
        if e.outer_index != src_pl:
            continue
        cn = src_base.export_class_name(e)
        if cn in ('TnTeamPlayerStart', 'PlayerStart'):
            twfc_pstarts.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn == 'TnSurvivalSpawnPoint':
            twfc_surv_spawns.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn in ('AirPathNode', 'TnTacticalAirPathNode'):
            twfc_air_nodes.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn == 'TnWeaponPickupFactory':
            twfc_weapons.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn in ('TnAmmoCratePickupFactory', 'TnHealthPickupFactory'):
            twfc_ammo_hp.append(extract_actor_loc_rot(src_base, i + 1))
        elif cn in ('PathNode', 'TnTacticalPathNode'):
            twfc_path_nodes.append(extract_actor_loc_rot(src_base, i + 1))

    if not twfc_pstarts and twfc_surv_spawns:
        twfc_pstarts = [twfc_surv_spawns[0]]
    all_kiosks = twfc_weapons + twfc_ammo_hp

    dst_pl = dst_base.find_export('PersistentLevel', 'Level')
    old_actors = get_level_actors(dst_base, dst_pl)
    HIDE_ESC_CLASSES = {'BlockingVolume', 'HmPlayerOnlyBlockingVolume', 'DynamicBlockingVolume'}
    new_actors = []

    c_ps = c_sc = c_sp = c_asp = c_kiosk = c_loot = 0
    for aref in old_actors:
        if aref <= 0:
            continue
        cn = dst_base.export_class_name(dst_base.exports[aref - 1])
        if cn in HIDE_ESC_CLASSES:
            patch_actor_loc_rot(dst_base, aref, (0.0, 0.0, -50000.0))
            new_actors.append(aref)
            continue
        if cn == 'TnTeamPlayerStart' and twfc_pstarts:
            loc, rot = twfc_pstarts[c_ps % len(twfc_pstarts)]
            patch_actor_loc_rot(dst_base, aref, (loc[0], loc[1], loc[2] + 20.0), rot)
            c_ps += 1
        elif cn == 'TnSpawnClusterSurvival' and twfc_pstarts:
            loc, rot = twfc_pstarts[c_sc % len(twfc_pstarts)]
            patch_actor_loc_rot(dst_base, aref, (loc[0], loc[1], loc[2] + 20.0), rot)
            c_sc += 1
        elif cn == 'TnSurvivalSpawnPoint' and twfc_surv_spawns:
            loc, rot = twfc_surv_spawns[c_sp % len(twfc_surv_spawns)]
            patch_actor_loc_rot(dst_base, aref, (loc[0], loc[1], loc[2] + 20.0), rot)
            c_sp += 1
        elif cn == 'TnSurvivalAirSpawnPoint' and (twfc_air_nodes or twfc_surv_spawns):
            src_list = twfc_air_nodes if twfc_air_nodes else twfc_surv_spawns
            loc, rot = src_list[c_asp % len(src_list)]
            patch_actor_loc_rot(dst_base, aref, (loc[0], loc[1], loc[2] + 150.0), rot)
            c_asp += 1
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

    patch_level_actors(dst_base, dst_pl, new_actors)
    if twfc_pstarts:
        min_z = min(loc[2] for loc, _ in (twfc_pstarts + twfc_surv_spawns))
        patch_world_killz(dst_base, min_z - 2500.0)

    dst_base.save_tfoc(out_base_path)
    print(f'[{out_prefix}] ESC BASE saved: pstarts={c_ps}, surv_spawns={c_sp}, kiosks={c_kiosk}, size={os.path.getsize(out_base_path) / (1024*1024):.1f} MB')


if __name__ == '__main__':
    build_mp_map(
        twfc_base_path=r'C:\Games\Transformers - War for Cybertron\TransGame\CookedPC\MP_UND_Gorge_BASE_m.xxx',
        twfc_art_paths=[r'C:\Games\Transformers - War for Cybertron\TransGame\CookedPC\MP_UND_Gorge_ART_m.xxx'],
        out_prefix='MP_TWFC_Gorge',
    )
