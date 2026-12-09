"""
TWFC (UE3 Ver 511/144-145, LE/BE) -> TFOC (UE3 Ver 846/181, LE) Asset & Physics Converters:
- FPropertyTag reader/writer (100% verified 0 failures on TWFC LE/BE and TFOC)
- Full-Res UTexture2D converter (indexes BOTH *.tfc AND *.xxx via outer package chain, preserves UnpackMin/SRGB, BE Xbox360 untiling)
- Full UMaterialInstanceConstant / TextureSet converter (Color_NormX + Masks_NormY on neutral ENV_BRDF_A_MAT, plus EnergonSigns_CLR_Mat for unlit/skybox)
- Full RB_BodySetup converter (AggGeom: ConvexElems, BoxElems, SphereElems, SphylElems -> TFOC runtime Havok cooking)
- UStaticMesh + kDOPTree + RB_BodySetup converter
- TWFC BSP UModel -> textured solid TFOC StaticMeshes (+ oriented slab RB_BodySetup + kDOPTree)
- TWFC BlockingVolume / TnTransformerBlockingVolume -> hidden collision TFOC StaticMeshes (+ RB_BodySetup + kDOPTree)
"""
import os
import glob
import math
import zlib
import struct
import hashlib
from typing import Dict, List, Optional, Tuple, Any

from upk_io import UPKPackage, UPKExport, UPK_MAGIC, UPK_MAGIC_BE, lzo1x_decompress_fast


# ---------------------------------------------------------------------------
# Property Tag Reader / Writer (High Moon UE3: BoolProperty=4B, ByteProperty no enum name)
# ---------------------------------------------------------------------------
def find_props_start(pkg: UPKPackage, data: bytes) -> int:
    """Detect the byte offset where FPropertyTag list starts (handles NetIndex, UComponent, RF_HasStack)."""
    en = '>' if pkg.big_endian else '<'
    n = len(data)
    valid_types = {
        'IntProperty', 'FloatProperty', 'BoolProperty', 'ByteProperty', 'NameProperty',
        'ObjectProperty', 'StrProperty', 'StructProperty', 'ArrayProperty', 'ComponentProperty',
        'DelegateProperty', 'InterfaceProperty', 'ClassProperty',
    }
    for off in [4, 8] + list(range(1, min(n, 64))) + [0]:
        if off + 8 > n:
            continue
        ni, num = struct.unpack_from(en + 'ii', data, off)
        if not (0 <= ni < len(pkg.names)) or num < 0 or num > 65536:
            continue
        nm = pkg.names[ni][0]
        if nm == 'None':
            return off
        if off + 16 <= n:
            ti, tnum = struct.unpack_from(en + 'ii', data, off + 8)
            if 0 <= ti < len(pkg.names) and tnum == 0 and pkg.names[ti][0] in valid_types:
                return off
    return 4


def parse_props(pkg: UPKPackage, data: bytes, pos: int = 4) -> Tuple[int, List[Tuple[str, str, Optional[str], int, Any]]]:
    """Return (end_pos, list of (name, type_name, struct_name, array_idx, raw_or_val))."""
    en = '>' if pkg.big_endian else '<'
    n = len(data)
    out = []
    while pos + 8 <= n:
        ni, _ = struct.unpack_from(en + 'ii', data, pos)
        if ni < 0 or ni >= len(pkg.names):
            raise ValueError(f'Bad property name idx {ni} at {pos:#x}')
        nm = pkg.names[ni][0]
        pos += 8
        if nm == 'None':
            return pos, out
        ti, _ = struct.unpack_from(en + 'ii', data, pos)
        pos += 8
        tn = pkg.names[ti][0]
        sz, arr_idx = struct.unpack_from(en + 'ii', data, pos)
        pos += 8
        sname = None
        if tn == 'StructProperty':
            si, _ = struct.unpack_from(en + 'ii', data, pos)
            pos += 8
            sname = pkg.names[si][0]
        elif tn == 'BoolProperty':
            val = struct.unpack_from(en + 'I', data, pos)[0]
            pos += 4
            out.append((nm, tn, sname, arr_idx, val))
            continue
        raw = data[pos:pos + sz]
        pos += sz
        out.append((nm, tn, sname, arr_idx, raw))
    return pos, out


def props_to_dict(props: List[Tuple[str, str, Optional[str], int, Any]]) -> Dict[str, Tuple[str, Optional[str], int, Any]]:
    d = {}
    for nm, tn, sn, ai, val in props:
        if nm not in d:
            d[nm] = (tn, sn, ai, val)
    return d


def write_prop_int(pkg: UPKPackage, name: str, val: int, arr_idx: int = 0) -> bytes:
    return struct.pack('<6ii', pkg.add_name(name), 0, pkg.add_name('IntProperty'), 0, 4, arr_idx, val)


def write_prop_float(pkg: UPKPackage, name: str, val: float, arr_idx: int = 0) -> bytes:
    return struct.pack('<6if', pkg.add_name(name), 0, pkg.add_name('FloatProperty'), 0, 4, arr_idx, val)


def write_prop_bool(pkg: UPKPackage, name: str, val: bool, arr_idx: int = 0) -> bytes:
    return struct.pack('<6iI', pkg.add_name(name), 0, pkg.add_name('BoolProperty'), 0, 0, arr_idx, 1 if val else 0)


def write_prop_name(pkg: UPKPackage, name: str, val_name: str, val_num: int = 0, arr_idx: int = 0) -> bytes:
    return struct.pack('<6iii', pkg.add_name(name), 0, pkg.add_name('NameProperty'), 0, 8, arr_idx, pkg.add_name(val_name), val_num)


def write_prop_byte_enum(pkg: UPKPackage, name: str, enum_val: str, arr_idx: int = 0) -> bytes:
    return struct.pack('<6iii', pkg.add_name(name), 0, pkg.add_name('ByteProperty'), 0, 8, arr_idx, pkg.add_name(enum_val), 0)


def write_prop_obj(pkg: UPKPackage, name: str, obj_ref: int, arr_idx: int = 0) -> bytes:
    return struct.pack('<6ii', pkg.add_name(name), 0, pkg.add_name('ObjectProperty'), 0, 4, arr_idx, obj_ref)


def write_prop_struct(pkg: UPKPackage, name: str, struct_name: str, payload: bytes, arr_idx: int = 0) -> bytes:
    return struct.pack('<8i', pkg.add_name(name), 0, pkg.add_name('StructProperty'), 0, len(payload), arr_idx, pkg.add_name(struct_name), 0) + payload


def write_prop_array(pkg: UPKPackage, name: str, payload: bytes, arr_idx: int = 0) -> bytes:
    return struct.pack('<6i', pkg.add_name(name), 0, pkg.add_name('ArrayProperty'), 0, len(payload), arr_idx) + payload


def write_prop_none(pkg: UPKPackage) -> bytes:
    return struct.pack('<2i', pkg.add_name('None'), 0)


def read_fvec(raw: bytes, be: bool) -> Tuple[float, float, float]:
    return struct.unpack_from(('>' if be else '<') + '3f', raw, 0)


def read_frot(raw: bytes, be: bool) -> Tuple[int, int, int]:
    return struct.unpack_from(('>' if be else '<') + '3i', raw, 0)


def root_outer_pkg_name(pkg: UPKPackage, ref: int) -> str:
    """Walk outer_index chain to return the outermost Package name (e.g. ENV_CORE_Deco_p)."""
    cur = ref
    last = ''
    for _ in range(16):
        if cur == 0:
            break
        last = pkg.obj_name(cur)
        if cur > 0:
            cur = pkg.exports[cur - 1].outer_index
        else:
            cur = pkg.imports[-cur - 1].outer_index
    return last


# ---------------------------------------------------------------------------
# TFC + External XXX BulkData Index & Decompression
# ---------------------------------------------------------------------------
class TFCIndex:
    def __init__(self, twfc_root: str = r'C:\Games\Transformers - War for Cybertron'):
        self.tfc_files: Dict[str, str] = {}
        self.xxx_files: Dict[str, str] = {}
        self.pc_xxx_files: Dict[str, str] = {}
        for p in glob.glob(os.path.join(twfc_root, '**', '*.tfc'), recursive=True):
            base = os.path.splitext(os.path.basename(p))[0].lower()
            self.tfc_files[base] = p
        pc_cooked = os.path.join(twfc_root, 'TransGame', 'CookedPC')
        if os.path.isdir(pc_cooked):
            for p in glob.glob(os.path.join(pc_cooked, '*.xxx')):
                base = os.path.splitext(os.path.basename(p))[0].lower()
                self.pc_xxx_files[base] = p
                self.xxx_files[base] = p
        for p in glob.glob(os.path.join(twfc_root, '**', '*.xxx'), recursive=True):
            base = os.path.splitext(os.path.basename(p))[0].lower()
            if base not in self.xxx_files:
                self.xxx_files[base] = p
        self.files = self.tfc_files

    def read_external_mip(
        self,
        tfc_name: Optional[str],
        outer_pkg_name: Optional[str],
        src_dir: Optional[str],
        offset: int,
        size_on_disk: int,
        flags: int,
        be: bool,
    ) -> Optional[bytes]:
        """Resolve external bulkdata from .tfc or <outer_pkg>.xxx with UPK_MAGIC validation when compressed."""
        if offset < 0 or size_on_disk <= 0:
            return None
        en = '>' if be else '<'
        need_magic = bool(flags & 0x12)  # ZLIB (0x02) or LZO (0x10)
        candidates: List[str] = []
        if tfc_name:
            k = tfc_name.lower()
            if src_dir:
                p_local = os.path.join(src_dir, tfc_name + '.tfc')
                if os.path.isfile(p_local):
                    candidates.append(p_local)
            if k in self.tfc_files:
                candidates.append(self.tfc_files[k])
            if k in self.xxx_files:
                candidates.append(self.xxx_files[k])
        if outer_pkg_name:
            k = outer_pkg_name.lower()
            if src_dir:
                for ext in ('.xxx', '.tfc'):
                    p_local = os.path.join(src_dir, outer_pkg_name + ext)
                    if os.path.isfile(p_local):
                        candidates.append(p_local)
            if k in self.xxx_files:
                candidates.append(self.xxx_files[k])
            if k in self.tfc_files:
                candidates.append(self.tfc_files[k])

        seen = set()
        for path in candidates:
            if not path or path in seen or not os.path.isfile(path):
                continue
            seen.add(path)
            if os.path.getsize(path) < offset + size_on_disk:
                continue
            with open(path, 'rb') as f:
                f.seek(offset)
                raw = f.read(size_on_disk)
            if len(raw) < size_on_disk:
                continue
            if need_magic and len(raw) >= 4:
                m = struct.unpack_from(en + 'I', raw, 0)[0]
                if m != UPK_MAGIC:
                    continue
            return raw
        return None


def decompress_bulk_data(raw: bytes, flags: int, elem_count: int, be: bool) -> bytes:
    """Decompress UE3 FUntypedBulkData (ZLIB=0x02, LZO=0x10, or raw=0)."""
    is_zlib = bool(flags & 0x02)
    is_lzo = bool(flags & 0x10)
    if not is_zlib and not is_lzo:
        return raw[:elem_count]
    en = '>' if be else '<'
    magic = struct.unpack_from(en + 'I', raw, 0)[0]
    if magic == UPK_MAGIC:
        block_size, tot_comp, tot_uncomp = struct.unpack_from(en + '3I', raw, 4)
        num_blocks = (tot_uncomp + block_size - 1) // block_size if block_size > 0 else 1
        pos = 16
        blocks = []
        for _ in range(num_blocks):
            bcs, bus = struct.unpack_from(en + '2I', raw, pos)
            pos += 8
            blocks.append((bcs, bus))
        out = bytearray()
        for bcs, bus in blocks:
            cdata = raw[pos:pos + bcs]
            pos += bcs
            if bcs == bus:
                out.extend(cdata)
            elif is_zlib:
                out.extend(zlib.decompress(cdata))
            else:
                out.extend(lzo1x_decompress_fast(cdata, bus))
        return bytes(out[:elem_count])
    if is_zlib:
        return zlib.decompress(raw)[:elem_count]
    return lzo1x_decompress_fast(raw, elem_count)[:elem_count]


def untile_xbox360_dxt(data: bytes, width: int, height: int, block_bytes: int) -> bytes:
    """
    Convert Xbox 360 Big-Endian DXT1 (block_bytes=8) or DXT5 (block_bytes=16) mip
    into PC Little-Endian linear DXT.
    1. 16-bit endian swap every 2 bytes.
    2. Xbox 360 XGAddress2DTiledOffset untiling when buffer is padded-tiled.
    """
    n = len(data) & ~1
    swapped = bytearray(n)
    swapped[0::2] = data[1:n:2]
    swapped[1::2] = data[0:n:2]

    bw = max(1, width // 4)
    bh = max(1, height // 4)
    if bw < 4 or bh < 4:
        return bytes(swapped[:bw * bh * block_bytes])

    tiled_w = (bw + 31) & ~31
    tiled_h = (bh + 31) & ~31
    if len(swapped) < tiled_w * tiled_h * block_bytes:
        return bytes(swapped[:bw * bh * block_bytes])

    log_bpp = 3 if block_bytes == 8 else 4
    out = bytearray(bw * bh * block_bytes)
    for y in range(bh):
        for x in range(bw):
            macro = ((x >> 5) + (y >> 5) * (tiled_w >> 5)) << (log_bpp + 7)
            micro = (((x & 7) + ((y & 6) << 2)) << log_bpp)
            offset = macro + ((micro & ~15) << 1) + (micro & 15) + ((y & 8) << (3 + log_bpp)) + ((y & 1) << 4)
            src_off = (((offset & ~511) << 3) + ((offset & 448) << 2) + (offset & 63)
                       + ((y & 16) << 7) + (((((y & 8) >> 2) + (x >> 3)) & 3) << 6))
            dst_off = (y * bw + x) * block_bytes
            if src_off + block_bytes <= len(swapped):
                out[dst_off:dst_off + block_bytes] = swapped[src_off:src_off + block_bytes]
    return bytes(out)


# ---------------------------------------------------------------------------
# Vector / Matrix Math Helpers (for BSP & BlockingVolume BodySetup generation)
# ---------------------------------------------------------------------------
def _vec_sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])

def _vec_dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]

def _vec_cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])

def _vec_norm(v):
    l = math.sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2])
    if l < 1e-6:
        return (0.0, 0.0, 1.0)
    return (v[0] / l, v[1] / l, v[2] / l)

def _make_box_elem_props(dst: UPKPackage, mat16: Tuple[float, ...], sx: float, sy: float, sz: float) -> bytes:
    """Serialize one FKBoxElem inside AggGeom.BoxElems."""
    buf = bytearray()
    buf.extend(write_prop_struct(dst, 'TM', 'Matrix', struct.pack('<16f', *mat16)))
    buf.extend(write_prop_float(dst, 'X', max(sx, 2.0)))
    buf.extend(write_prop_float(dst, 'Y', max(sy, 2.0)))
    buf.extend(write_prop_float(dst, 'Z', max(sz, 2.0)))
    buf.extend(write_prop_none(dst))
    return bytes(buf)


def _oriented_slab_box_for_poly(pts: List[Tuple[float, float, float]], normal: Tuple[float, float, float], thickness: float = 28.0) -> Optional[Tuple[Tuple[float, ...], float, float, float]]:
    """Build an oriented FKBoxElem (16-float TM, X, Y, Z) aligned to a planar BSP polygon, extruded -thickness along normal."""
    if len(pts) < 3:
        return None
    nz = _vec_norm(normal)
    e0 = _vec_sub(pts[1], pts[0])
    if math.sqrt(_vec_dot(e0, e0)) < 1e-3:
        up = (1.0, 0.0, 0.0) if abs(nz[2]) > 0.9 else (0.0, 0.0, 1.0)
        tx = _vec_norm(_vec_cross(up, nz))
    else:
        tx = _vec_norm(e0)
    ty = _vec_norm(_vec_cross(nz, tx))
    tx = _vec_norm(_vec_cross(ty, nz))

    p0 = pts[0]
    us = [_vec_dot(_vec_sub(p, p0), tx) for p in pts]
    vs = [_vec_dot(_vec_sub(p, p0), ty) for p in pts]
    min_u, max_u = min(us), max(us)
    min_v, max_v = min(vs), max(vs)
    sx = max_u - min_u
    sy = max_v - min_v
    if sx < 4.0 or sy < 4.0:
        return None
    cu = 0.5 * (min_u + max_u)
    cv = 0.5 * (min_v + max_v)
    cx = p0[0] + tx[0] * cu + ty[0] * cv - nz[0] * (thickness * 0.5)
    cy = p0[1] + tx[1] * cu + ty[1] * cv - nz[1] * (thickness * 0.5)
    cz = p0[2] + tx[2] * cu + ty[2] * cv - nz[2] * (thickness * 0.5)
    mat16 = (
        tx[0], tx[1], tx[2], 0.0,
        ty[0], ty[1], ty[2], 0.0,
        nz[0], nz[1], nz[2], 0.0,
        cx,    cy,    cz,    1.0,
    )
    return (mat16, sx, sy, thickness)


def _ue3_rot_matrix(pitch_u: int, yaw_u: int, roll_u: int):
    """Return 3x3 UE3 rotation axes (X, Y, Z) from Unreal rotator units (65536 = 2*pi)."""
    k = 2.0 * math.pi / 65536.0
    p = pitch_u * k
    y = yaw_u * k
    r = roll_u * k
    cp, sp = math.cos(p), math.sin(p)
    cy, sy = math.cos(y), math.sin(y)
    cr, sr = math.cos(r), math.sin(r)
    rx = (cp * cy, cp * sy, sp)
    ry = (sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp)
    rz = (-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp)
    return rx, ry, rz


# ---------------------------------------------------------------------------
# Recursive FPropertyTag Remapper for RB_BodySetup.AggGeom (TWFC LE/BE -> TFOC LE)
# ---------------------------------------------------------------------------
def _remap_agg_geom_raw(src: UPKPackage, dst: UPKPackage, raw: bytes) -> bytes:
    """Convert TWFC KAggregateGeom struct payload (LE or BE) into TFOC LE KAggregateGeom."""
    be = src.big_endian
    en = '>' if be else '<'
    _, aprops = parse_props(src, raw, 0)
    out = bytearray()

    for anm, atn, asn, aai, araw in aprops:
        if atn != 'ArrayProperty' or len(araw) < 4:
            continue
        cnt = struct.unpack_from(en + 'I', araw, 0)[0]
        ap = 4
        arr_buf = bytearray(struct.pack('<I', cnt))

        if anm == 'ConvexElems':
            for _ in range(cnt):
                ap, cprops = parse_props(src, araw, ap)
                for cnm, ctn, csn, cai, craw in cprops:
                    if cnm in ('VertexData', 'EdgeDirections', 'FaceNormalDirections') and ctn == 'ArrayProperty':
                        vc = struct.unpack_from(en + 'I', craw, 0)[0]
                        if be:
                            b = bytearray(struct.pack('<I', vc))
                            for k in range(vc):
                                b.extend(struct.pack('<3f', *struct.unpack_from('>3f', craw, 4 + k * 12)))
                            arr_buf.extend(write_prop_array(dst, cnm, bytes(b), cai))
                        else:
                            arr_buf.extend(write_prop_array(dst, cnm, craw, cai))
                    elif cnm in ('PermutedVertexData', 'FacePlaneData') and ctn == 'ArrayProperty':
                        pc = struct.unpack_from(en + 'I', craw, 0)[0]
                        if be:
                            b = bytearray(struct.pack('<I', pc))
                            for k in range(pc):
                                b.extend(struct.pack('<4f', *struct.unpack_from('>4f', craw, 4 + k * 16)))
                            arr_buf.extend(write_prop_array(dst, cnm, bytes(b), cai))
                        else:
                            arr_buf.extend(write_prop_array(dst, cnm, craw, cai))
                    elif cnm == 'FaceTriData' and ctn == 'ArrayProperty':
                        ic = struct.unpack_from(en + 'I', craw, 0)[0]
                        if be:
                            vals = struct.unpack_from(f'>{ic}i', craw, 4)
                            arr_buf.extend(write_prop_array(dst, cnm, struct.pack(f'<I{ic}i', ic, *vals), cai))
                        else:
                            arr_buf.extend(write_prop_array(dst, cnm, craw, cai))
                    elif cnm in ('ElemBox', 'InnerElemBox') and ctn == 'StructProperty' and len(craw) >= 25:
                        if be:
                            vals = struct.unpack_from('>6fB', craw, 0)
                            arr_buf.extend(write_prop_struct(dst, cnm, 'Box', struct.pack('<6fB', *vals), cai))
                        else:
                            arr_buf.extend(write_prop_struct(dst, cnm, 'Box', craw, cai))
                arr_buf.extend(write_prop_none(dst))
            out.extend(write_prop_array(dst, 'ConvexElems', bytes(arr_buf), aai))

        elif anm in ('BoxElems', 'SphereElems', 'SphylElems'):
            for _ in range(cnt):
                ap, eprops = parse_props(src, araw, ap)
                for enm, etn, esn, eai, eraw in eprops:
                    if etn == 'StructProperty' and esn == 'Matrix' and len(eraw) == 64:
                        if be:
                            vals = struct.unpack_from('>16f', eraw, 0)
                            arr_buf.extend(write_prop_struct(dst, enm, 'Matrix', struct.pack('<16f', *vals), eai))
                        else:
                            arr_buf.extend(write_prop_struct(dst, enm, 'Matrix', eraw, eai))
                    elif etn == 'StructProperty' and esn == 'Vector' and len(eraw) == 12:
                        if be:
                            vals = struct.unpack_from('>3f', eraw, 0)
                            arr_buf.extend(write_prop_struct(dst, enm, 'Vector', struct.pack('<3f', *vals), eai))
                        else:
                            arr_buf.extend(write_prop_struct(dst, enm, 'Vector', eraw, eai))
                    elif etn == 'FloatProperty' and len(eraw) == 4:
                        val = struct.unpack_from(en + 'f', eraw, 0)[0]
                        arr_buf.extend(write_prop_float(dst, enm, val, eai))
                    elif etn == 'BoolProperty':
                        arr_buf.extend(write_prop_bool(dst, enm, bool(eraw), eai))
                arr_buf.extend(write_prop_none(dst))
            out.extend(write_prop_array(dst, anm, bytes(arr_buf), aai))

    out.extend(write_prop_none(dst))
    return bytes(out)


# ---------------------------------------------------------------------------
# Asset Converter (TWFC -> TFOC)
# ---------------------------------------------------------------------------
class AssetConverter:
    def __init__(self, src_pkg: UPKPackage, dst_pkg: UPKPackage, tfc_index: TFCIndex, max_tex_dim: int = 1024):
        self.src = src_pkg
        self.dst = dst_pkg
        self.tfc = tfc_index
        self.max_tex_dim = max_tex_dim
        self.src_dir = os.path.dirname(os.path.abspath(src_pkg.path)) if src_pkg.path else None

        self.tex_cache: Dict[int, int] = {}
        self.mat_cache: Dict[int, int] = {}
        self.sm_cache: Dict[int, int] = {}
        self.bs_cache: Dict[int, int] = {}
        self.hidden_mats: set = set()
        self.hidden_meshes: set = set()

        # Stats
        self.stat_tex_ext = 0
        self.stat_tex_inline = 0
        self.stat_mat_ts = 0
        self.stat_mat_tpv = 0
        self.stat_mat_fallback = 0
        self.stat_bs_converted = 0
        self.stat_bs_generated = 0

        # TFOC donor class imports
        self.cls_tex2d = dst_pkg.find_import('Texture2D', 'Class')
        self.cls_mic = dst_pkg.find_import('MaterialInstanceConstant', 'Class')
        self.cls_ts = dst_pkg.find_import('TextureSet', 'Class')
        self.cls_sm = dst_pkg.find_import('StaticMesh', 'Class')
        self.cls_smc = dst_pkg.find_import('StaticMeshComponent', 'Class')
        self.cls_smca = dst_pkg.find_import('StaticMeshCollectionActor', 'Class')
        self.cls_bs = dst_pkg.find_import('RB_BodySetup', 'Class')
        self.arch_bs = 0
        for e in dst_pkg.exports:
            if dst_pkg.export_class_name(e) == 'RB_BodySetup':
                self.arch_bs = e.archetype_index
                break

        self.donor_brdf_mic_ref = None
        self.donor_core_mic_ref = None
        self.donor_masked_mic_ref = None
        self.donor_masked_tail_ts_offs: List[int] = []
        self.donor_monitor_mic_ref = None
        self.donor_holo_mic_ref = None
        self.donor_glow_mic_ref = None
        self.donor_fogsheet_mic_ref = None
        self.donor_smoke_mic_ref = None
        self.donor_ts_ref = None
        self.donor_unlit_mic_ref = None
        self.donor_unlit_tail_tex_off = -1
        self.fallback_mat_ref = None
        self._find_donors()

        pkg_cls = dst_pkg.find_import('Package', 'Class') or 0
        self.twfc_group_ref = dst_pkg.find_export('TWFC_Ported', 'Package')
        if self.twfc_group_ref is None:
            self.twfc_group_ref = dst_pkg.add_export(
                class_index=pkg_cls,
                super_index=0,
                outer_index=0,
                obj_name='TWFC_Ported',
                object_flags=0x000F000400000000,
                data=struct.pack('<i', 0) + write_prop_none(dst_pkg),
            )

    def _find_donors(self):
        ts_cands = []
        has_grid_grey = False
        for i, e in enumerate(self.dst.exports):
            if self.dst.export_class_name(e) == 'TextureSet':
                nm = self.dst.names[e.object_name[0]][0]
                if nm.startswith(('TR_', 'RB_', 'WP_')):
                    continue
                try:
                    _, props = parse_props(self.dst, e.data, 4)
                    pd = props_to_dict(props)
                    if 'Blueprint' in pd and 'Intermediates' in pd:
                        cnt = struct.unpack_from('<I', pd['Intermediates'][3], 0)[0]
                        bp = self.dst.obj_name(struct.unpack_from('<i', pd['Blueprint'][3], 0)[0])
                        if cnt >= 2 and 'MainTexSet_BluePrint' in bp:
                            prio = 100 if 'DefaultTextureSet' in nm else 10
                            ts_cands.append((prio, i + 1))
                except Exception:
                    pass
        if ts_cands:
            ts_cands.sort(reverse=True)
            self.donor_ts_ref = ts_cands[0][1]

        brdf_cands = []
        unlit_cands = []
        tex_refs = {i + 1 for i, ex in enumerate(self.dst.exports) if self.dst.export_class_name(ex) == 'Texture2D'}
        ts_refs = {i + 1 for i, ex in enumerate(self.dst.exports) if self.dst.export_class_name(ex) == 'TextureSet'}
        has_grid_grey = False
        for i, e in enumerate(self.dst.exports):
            cn = self.dst.export_class_name(e)
            nm = self.dst.names[e.object_name[0]][0]
            if cn == 'MaterialInstanceConstant':
                if nm.startswith(('TR_', 'RB_', 'WP_')):
                    continue
                if self.fallback_mat_ref is None:
                    self.fallback_mat_ref = i + 1
                try:
                    p, props = parse_props(self.dst, e.data, 4)
                    pd = props_to_dict(props)
                    if 'Parent' not in pd:
                        continue
                    pref = struct.unpack_from('<i', pd['Parent'][3], 0)[0]
                    pname = self.dst.obj_name(pref)
                    tail = e.data[p:]
                    # Specialized native TFOC donors matching WFC shaders
                    if pname == 'ENV_CORE_Base_Shader_MAT' and 'TextureSetParameterValues' in pd and self.donor_core_mic_ref is None:
                        self.donor_core_mic_ref = i + 1
                    elif 'Masked' in pname and 'TextureSetParameterValues' in pd and self.donor_masked_mic_ref is None:
                        self.donor_masked_mic_ref = i + 1
                        self.donor_masked_tail_ts_offs = [
                            off for off in range(0, len(tail) - 3, 4)
                            if struct.unpack_from('<i', tail, off)[0] in ts_refs
                        ]
                    elif pname == 'MonitorScreen_Parent_MAT':
                        if self.donor_monitor_mic_ref is None or 'Reddish' in nm:
                            self.donor_monitor_mic_ref = i + 1
                    elif pname == 'ENV_Hologram_Mat' and self.donor_holo_mic_ref is None:
                        self.donor_holo_mic_ref = i + 1
                    elif pname in ('GlowSphereCheap2Sided_Parent_MAT', 'GlowSphereCheapBias_Parent_MAT', 'GlowSphereCheap_Parent_MAT'):
                        if self.donor_glow_mic_ref is None or pname == 'GlowSphereCheap2Sided_Parent_MAT':
                            self.donor_glow_mic_ref = i + 1
                    elif pname == 'FogSheet_Parent_MAT' and self.donor_fogsheet_mic_ref is None:
                        self.donor_fogsheet_mic_ref = i + 1
                    elif pname == 'SmokeCoolDepth_Mat' and self.donor_smoke_mic_ref is None:
                        self.donor_smoke_mic_ref = i + 1

                    if 'TextureSetParameterValues' in pd and ('BRDF' in pname or 'Base_MATINST' in pname or pname == 'ENV_BRDF_A_MAT'):
                        if any(bad in (nm + ' ' + pname) for bad in ('Ash_BRDF_Ash', 'DullRusty', 'asH_tower', 'bridgecenter', 'Panner', 'LaserBar', '_Ash_')):
                            continue
                        has_ash = False
                        for off in range(0, len(tail) - 8, 4):
                            idx_t, z_t = struct.unpack_from('<II', tail, off)
                            if z_t == 0 and 0 < idx_t < len(self.dst.names) and 'Ash Clr' in self.dst.names[idx_t][0]:
                                has_ash = True
                                break
                        if has_ash:
                            continue
                        vc = struct.unpack_from('<I', pd['VectorParameterValues'][3], 0)[0] if 'VectorParameterValues' in pd else 0
                        sc = struct.unpack_from('<I', pd['ScalarParameterValues'][3], 0)[0] if 'ScalarParameterValues' in pd else 0
                        tc = struct.unpack_from('<I', pd['TextureParameterValues'][3], 0)[0] if 'TextureParameterValues' in pd else 0
                        score = vc * 30 + tc * 15 + sc
                        if nm == 'PROP_NEU_Monitor01_MATINST':
                            score = -1000
                        elif pname == 'IAC_BRDF_Base_MATINST':
                            score -= 100
                        elif 'Base_MATINST' in pname:
                            score -= 50
                        brdf_cands.append((score, i + 1, nm))
                    elif 'TextureParameterValues' in pd and (
                        pname == 'EnergonSigns_CLR_Mat' or 'Sign' in pname
                    ):
                        toff = -1
                        for off in range(0, len(tail) - 4, 4):
                            if struct.unpack_from('<i', tail, off)[0] in tex_refs:
                                toff = off
                                break
                        vc = struct.unpack_from('<I', pd['VectorParameterValues'][3], 0)[0] if 'VectorParameterValues' in pd else 0
                        uscore = vc * 10 + (0 if pname == 'EnergonSigns_CLR_Mat' else 20)
                        if 'MapExtras' in nm:
                            uscore -= 50
                        unlit_cands.append((uscore, i + 1, toff))
                except Exception:
                    pass
            elif cn == 'Material' and nm == 'Grid_Grey_Mat':
                self.fallback_mat_ref = i + 1
                has_grid_grey = True

        if unlit_cands:
            unlit_cands.sort(key=lambda x: x[0])
            self.donor_unlit_mic_ref = unlit_cands[0][1]
            self.donor_unlit_tail_tex_off = unlit_cands[0][2]
        if brdf_cands:
            brdf_cands.sort(key=lambda x: x[0])
            self.donor_brdf_mic_ref = brdf_cands[0][1]
            if not has_grid_grey:
                self.fallback_mat_ref = self.donor_brdf_mic_ref

    # ------------------------------------------------------------------
    # Texture2D Converter (Full-Res .xxx / .tfc + Inline + UnpackMin)
    # ------------------------------------------------------------------
    def convert_texture2d(self, src_ref: int) -> Optional[int]:
        if src_ref <= 0:
            return None
        if src_ref in self.tex_cache:
            return self.tex_cache[src_ref]
        if self.cls_tex2d is None:
            return None

        src_exp = self.src.exports[src_ref - 1]
        if self.src.export_class_name(src_exp) != 'Texture2D':
            return None

        be = self.src.big_endian
        en = '>' if be else '<'
        src_name = self.src.names[src_exp.object_name[0]][0]
        outer_pkg = root_outer_pkg_name(self.src, src_ref)
        p, props = parse_props(self.src, src_exp.data, 4)
        pd = props_to_dict(props)

        fmt_name = 'PF_DXT1'
        if 'Format' in pd and len(pd['Format'][3]) >= 8:
            fi = struct.unpack_from(en + 'ii', pd['Format'][3], 0)[0]
            if 0 <= fi < len(self.src.names):
                fmt_name = self.src.names[fi][0]

        tfc_name = None
        if 'TextureFileCacheName' in pd and len(pd['TextureFileCacheName'][3]) >= 8:
            ti = struct.unpack_from(en + 'ii', pd['TextureFileCacheName'][3], 0)[0]
            if 0 <= ti < len(self.src.names):
                tfc_name = self.src.names[ti][0]

        srgb = True
        if 'SRGB' in pd:
            srgb = bool(pd['SRGB'][3])

        extra_props: List[Tuple[str, str, int, Any]] = []
        for pnm, ptn, _, pai, praw in props:
            if pnm in ('UnpackMin', 'UnpackMax') and ptn == 'FloatProperty' and len(praw) == 4:
                extra_props.append((pnm, ptn, pai, struct.unpack_from(en + 'f', praw, 0)[0]))
            elif pnm in ('AddressX', 'AddressY') and ptn == 'ByteProperty' and len(praw) >= 8:
                ei = struct.unpack_from(en + 'ii', praw, 0)[0]
                if 0 <= ei < len(self.src.names):
                    extra_props.append((pnm, ptn, pai, self.src.names[ei][0]))
            elif pnm == 'CompressionNoAlpha' and ptn == 'BoolProperty':
                extra_props.append((pnm, ptn, pai, bool(praw)))

        if p + 4 > len(src_exp.data):
            return None
        mip_count = struct.unpack_from(en + 'I', src_exp.data, p)[0]
        p += 4

        mips: List[Tuple[int, int, bytes]] = []
        used_ext = False
        max_orig_dim = 0
        for _ in range(mip_count):
            if p + 20 > len(src_exp.data):
                break
            bflags, elem_cnt, sz_disk, off_file, extra = struct.unpack_from(en + 'IiiiI', src_exp.data, p)
            p += 20
            raw_mip = None
            is_ext = False
            if bflags & 0x20:
                pass
            elif bflags & 0x01:
                is_ext = True
                raw_mip = self.tfc.read_external_mip(tfc_name, outer_pkg, self.src_dir, off_file, sz_disk, bflags, be)
            else:
                if sz_disk > 0 and p + sz_disk <= len(src_exp.data):
                    raw_mip = src_exp.data[p:p + sz_disk]
                    p += sz_disk
            if p + 8 > len(src_exp.data):
                break
            mx, my = struct.unpack_from(en + '2I', src_exp.data, p)
            p += 8
            if mx > max_orig_dim:
                max_orig_dim = mx
            if my > max_orig_dim:
                max_orig_dim = my

            if raw_mip and mx > 0 and my > 0 and mx <= self.max_tex_dim and my <= self.max_tex_dim:
                try:
                    mip_bytes = decompress_bulk_data(raw_mip, bflags, elem_cnt, be)
                except Exception:
                    mip_bytes = None
                if mip_bytes:
                    # Definitive DLC BE archives already carry PC-linear LE DXT blocks
                    # (both inline and in TFCs), so keep mip_bytes untouched.
                    mips.append((mx, my, mip_bytes))
                    if is_ext:
                        used_ext = True

        # On BE DLC packages, external mip offsets often miss PS3 TFCs and fall back to 128px inline mips.
        # Recover full-res 1024px PC LE mips directly from TransGame/CookedPC/<outer_pkg>.xxx!
        if be and outer_pkg and (not mips or max(mips[0][0], mips[0][1]) < min(max_orig_dim, self.max_tex_dim)):
            pc_ref = self._convert_texture2d_from_pc_pkg(src_name, outer_pkg)
            if pc_ref is not None:
                self.tex_cache[src_ref] = pc_ref
                return pc_ref

        if not mips:
            return None

        if used_ext:
            self.stat_tex_ext += 1
        else:
            self.stat_tex_inline += 1

        top_w, top_h = mips[0][0], mips[0][1]
        buf = bytearray()
        buf.extend(struct.pack('<i', 0))
        buf.extend(write_prop_int(self.dst, 'SizeX', top_w))
        buf.extend(write_prop_int(self.dst, 'SizeY', top_h))
        buf.extend(write_prop_byte_enum(self.dst, 'Format', fmt_name))
        if not srgb:
            buf.extend(write_prop_bool(self.dst, 'SRGB', False))
        for pnm, ptn, pai, pval in extra_props:
            if ptn == 'FloatProperty':
                buf.extend(write_prop_float(self.dst, pnm, pval, pai))
            elif ptn == 'ByteProperty':
                buf.extend(write_prop_byte_enum(self.dst, pnm, pval, pai))
            elif ptn == 'BoolProperty':
                buf.extend(write_prop_bool(self.dst, pnm, pval, pai))
        buf.extend(write_prop_bool(self.dst, 'NeverStream', True))
        buf.extend(write_prop_int(self.dst, 'MipTailBaseIdx', len(mips) - 1))
        buf.extend(write_prop_none(self.dst))

        buf.extend(struct.pack('<I', len(mips)))
        patches: List[Tuple[int, int]] = []
        for mx, my, mdata in mips:
            sz = len(mdata)
            offset_field_rel = len(buf) + 12
            data_start_rel = len(buf) + 20
            buf.extend(struct.pack('<IiiiI', 0, sz, sz, 0, 0))
            buf.extend(mdata)
            buf.extend(struct.pack('<2I', mx, my))
            patches.append((offset_field_rel, data_start_rel))

        dst_ref = self.dst.add_export(
            class_index=self.cls_tex2d,
            super_index=0,
            outer_index=self.twfc_group_ref,
            obj_name=f'TWFC_T_{src_name}_{src_ref}',
            object_flags=0x000F000400000000,
            data=bytes(buf),
            bulk_patch_offsets=patches,
        )
        self.tex_cache[src_ref] = dst_ref
        return dst_ref

    # ------------------------------------------------------------------
    # Material / TextureSet / MIC Converter
    # ------------------------------------------------------------------
    def _extract_twfc_textureset(self, mat_ref: int, depth: int = 0) -> Optional[Tuple[int, int]]:
        """Extract (Color_NormX_ref, Masks_NormY_ref) from TWFC MaterialInstanceConstant TextureSetParameterValues."""
        if mat_ref <= 0 or depth > 6:
            return None
        exp = self.src.exports[mat_ref - 1]
        if self.src.export_class_name(exp) != 'MaterialInstanceConstant':
            return None
        be = self.src.big_endian
        en = '>' if be else '<'
        try:
            _, props = parse_props(self.src, exp.data, 4)
            pd = props_to_dict(props)
            if 'TextureSetParameterValues' in pd:
                arr = pd['TextureSetParameterValues'][3]
                cnt = struct.unpack_from(en + 'I', arr, 0)[0]
                ap = 4
                for _ in range(cnt):
                    ap, sub = parse_props(self.src, arr, ap)
                    for snm, stn, _, _, sraw in sub:
                        if snm == 'ParameterValue' and stn == 'ObjectProperty':
                            ts_ref = struct.unpack_from(en + 'i', sraw, 0)[0]
                            if ts_ref > 0 and self.src.export_class_name(self.src.exports[ts_ref - 1]) == 'TextureSet':
                                ts_exp = self.src.exports[ts_ref - 1]
                                _, ts_props = parse_props(self.src, ts_exp.data, find_props_start(self.src, ts_exp.data))
                                tspd = props_to_dict(ts_props)
                                if 'Intermediates' in tspd:
                                    iraw = tspd['Intermediates'][3]
                                    icnt = struct.unpack_from(en + 'I', iraw, 0)[0]
                                    if icnt >= 1:
                                        irefs = struct.unpack_from(en + f'{icnt}i', iraw, 4)
                                        c_ref = irefs[0] if icnt >= 1 else 0
                                        m_ref = irefs[1] if icnt >= 2 else 0
                                        if c_ref > 0:
                                            return (c_ref, m_ref)
            if 'Parent' in pd:
                pref = struct.unpack_from(en + 'i', pd['Parent'][3], 0)[0]
                if pref > 0 and pref != mat_ref:
                    return self._extract_twfc_textureset(pref, depth + 1)
        except Exception:
            pass
        return None

    def _get_blend_mode(self, mat_ref: int, depth: int = 0) -> str:
        """Walk Material/MIC Parent chain to resolve UE3 BlendMode."""
        if mat_ref <= 0 or depth > 6:
            return 'BLEND_Opaque'
        exp = self.src.exports[mat_ref - 1]
        cn = self.src.export_class_name(exp)
        if cn not in ('Material', 'MaterialInstanceConstant'):
            return 'BLEND_Opaque'
        en = '>' if self.src.big_endian else '<'
        try:
            _, props = parse_props(self.src, exp.data, find_props_start(self.src, exp.data))
            pd = props_to_dict(props)
            if 'BlendMode' in pd and isinstance(pd['BlendMode'][3], bytes) and len(pd['BlendMode'][3]) >= 4:
                ni = struct.unpack_from(en + 'i', pd['BlendMode'][3], 0)[0]
                if 0 <= ni < len(self.src.names):
                    return self.src.names[ni][0]
            if 'Parent' in pd:
                pref = struct.unpack_from(en + 'i', pd['Parent'][3], 0)[0]
                if pref > 0 and pref != mat_ref:
                    return self._get_blend_mode(pref, depth + 1)
        except Exception:
            pass
        return 'BLEND_Opaque'

    def _extract_twfc_diffuse_tex(self, mat_ref: int, depth: int = 0) -> Optional[int]:
        """Fallback: find best diffuse/emissive Texture2D from TextureParameterValues, Material expressions, or Material body."""
        if mat_ref <= 0 or depth > 6:
            return None
        exp = self.src.exports[mat_ref - 1]
        cn = self.src.export_class_name(exp)
        be = self.src.big_endian
        en = '>' if be else '<'
        candidates: List[Tuple[int, str, int]] = []

        if cn == 'MaterialInstanceConstant':
            try:
                _, props = parse_props(self.src, exp.data, find_props_start(self.src, exp.data))
                pd = props_to_dict(props)
                if 'TextureParameterValues' in pd:
                    arr = pd['TextureParameterValues'][3]
                    cnt = struct.unpack_from(en + 'I', arr, 0)[0]
                    ap = 4
                    for _ in range(cnt):
                        ap, sub = parse_props(self.src, arr, ap)
                        pname = ''
                        tref = 0
                        for snm, stn, _, _, sraw in sub:
                            if snm == 'ParameterName' and stn == 'NameProperty':
                                pname = self.src.names[struct.unpack_from(en + 'ii', sraw, 0)[0]][0]
                            elif snm == 'ParameterValue' and stn == 'ObjectProperty':
                                tref = struct.unpack_from(en + 'i', sraw, 0)[0]
                        if tref > 0 and self.src.export_class_name(self.src.exports[tref - 1]) == 'Texture2D':
                            tname = self.src.names[self.src.exports[tref - 1].object_name[0]][0]
                            p_low = pname.lower()
                            t_low = tname.lower()
                            if p_low in ('detailnormalmap', 'normalmap', 'masksmap', 'reflection_map', 'reflectioncubemap', 'refractioncubemap'):
                                continue
                            if t_low.endswith(('_norm', '_nrm')) or 'cubemap' in t_low:
                                continue
                            low = (p_low + ' ' + t_low)
                            if 'mask' in low:
                                prio = 2
                            elif any(k in low for k in ('diff', 'clr', 'color', 'albedo', 'base', 'sky', 'sign', 'emis')):
                                prio = 10
                            else:
                                prio = 6
                            candidates.append((prio, tname, tref))
                if not candidates and 'Parent' in pd:
                    pref = struct.unpack_from(en + 'i', pd['Parent'][3], 0)[0]
                    if pref > 0 and pref != mat_ref:
                        return self._extract_twfc_diffuse_tex(pref, depth + 1)
            except Exception:
                pass
        elif cn == 'Material':
            for e in self.src.exports:
                if e.outer_index == mat_ref and 'TextureSample' in self.src.export_class_name(e):
                    try:
                        _, props = parse_props(self.src, e.data, find_props_start(self.src, e.data))
                        pd = props_to_dict(props)
                        if 'Texture' in pd:
                            tref = struct.unpack_from(en + 'i', pd['Texture'][3], 0)[0]
                            if tref > 0 and self.src.export_class_name(self.src.exports[tref - 1]) == 'Texture2D':
                                tname = self.src.names[self.src.exports[tref - 1].object_name[0]][0]
                                low = tname.lower()
                                if any(k in low for k in ('norm', 'nrm', 'spec', 'noise')):
                                    prio = 1
                                elif any(k in low for k in ('nebula', 'iaconsunset', 'iaconsky', 'kaonnebula', 'skymap')):
                                    prio = 15
                                elif 'starfield' in low:
                                    prio = 6
                                elif any(k in low for k in ('clr', 'diff', 'color', 'emis', 'sky', 'sign')):
                                    prio = 10
                                elif 'mask' in low:
                                    prio = 4
                                else:
                                    prio = 6
                                candidates.append((prio, tname, tref))
                    except Exception:
                        pass
            if not candidates:
                st = find_props_start(self.src, exp.data)
                for off in range(st, len(exp.data) - 3, 4):
                    v = struct.unpack_from(en + 'i', exp.data, off)[0]
                    if 0 < v <= len(self.src.exports) and self.src.export_class_name(self.src.exports[v - 1]) == 'Texture2D':
                        tname = self.src.names[self.src.exports[v - 1].object_name[0]][0]
                        low = tname.lower()
                        if any(k in low for k in ('norm', 'nrm', 'spec', 'noise')):
                            prio = 1
                        elif any(k in low for k in ('nebula', 'iaconsunset', 'iaconsky', 'kaonnebula', 'skymap')):
                            prio = 15
                        elif 'starfield' in low:
                            prio = 6
                        elif any(k in low for k in ('clr', 'diff', 'color', 'emis', 'sky', 'sign')):
                            prio = 9
                        elif 'mask' in low:
                            prio = 4
                        else:
                            prio = 5
                        candidates.append((prio, tname, v))

        if not candidates:
            return None
        candidates.sort(key=lambda x: x[0], reverse=True)
        return candidates[0][2]

    def _extract_twfc_mic_params(
        self, src_ref: int
    ) -> Tuple[Dict[str, Tuple[float, float, float, float]], Dict[str, float], List[str]]:
        """Walk TWFC MIC parent chain (child overrides parent) and collect vectors, scalars, and parent names."""
        en = '>' if self.src.big_endian else '<'
        chain_v: List[Dict[str, Tuple[float, float, float, float]]] = []
        chain_s: List[Dict[str, float]] = []
        parents: List[str] = []
        cur = src_ref
        for _ in range(6):
            if cur == 0:
                break
            if cur < 0:
                parents.append(self.src.obj_name(cur))
                break
            if cur > len(self.src.exports):
                break
            e = self.src.exports[cur - 1]
            parents.append(self.src.names[e.object_name[0]][0])
            if self.src.export_class_name(e) != 'MaterialInstanceConstant':
                break
            vd: Dict[str, Tuple[float, float, float, float]] = {}
            sd: Dict[str, float] = {}
            nxt = 0
            try:
                _, props = parse_props(self.src, e.data, find_props_start(self.src, e.data))
                pd = props_to_dict(props)
                if 'VectorParameterValues' in pd:
                    raw = pd['VectorParameterValues'][3]
                    cnt = struct.unpack_from(en + 'I', raw, 0)[0]
                    ap = 4
                    for _ in range(cnt):
                        ap, sprops = parse_props(self.src, raw, ap)
                        spd = props_to_dict(sprops)
                        if 'ParameterName' in spd and 'ParameterValue' in spd and len(spd['ParameterValue'][3]) >= 16:
                            ni = struct.unpack_from(en + 'i', spd['ParameterName'][3], 0)[0]
                            if 0 <= ni < len(self.src.names):
                                pname = self.src.names[ni][0]
                                vd[pname] = struct.unpack_from(en + '4f', spd['ParameterValue'][3], 0)
                if 'ScalarParameterValues' in pd:
                    raw = pd['ScalarParameterValues'][3]
                    cnt = struct.unpack_from(en + 'I', raw, 0)[0]
                    ap = 4
                    for _ in range(cnt):
                        ap, sprops = parse_props(self.src, raw, ap)
                        spd = props_to_dict(sprops)
                        if 'ParameterName' in spd and 'ParameterValue' in spd and len(spd['ParameterValue'][3]) >= 4:
                            ni = struct.unpack_from(en + 'i', spd['ParameterName'][3], 0)[0]
                            if 0 <= ni < len(self.src.names):
                                pname = self.src.names[ni][0]
                                sd[pname] = struct.unpack_from(en + 'f', spd['ParameterValue'][3], 0)[0]
                if 'Parent' in pd and len(pd['Parent'][3]) >= 4:
                    nxt = struct.unpack_from(en + 'i', pd['Parent'][3], 0)[0]
            except Exception:
                break
            chain_v.append(vd)
            chain_s.append(sd)
            cur = nxt

        merged_v: Dict[str, Tuple[float, float, float, float]] = {}
        merged_s: Dict[str, float] = {}
        for vd in reversed(chain_v):
            merged_v.update(vd)
        for sd in reversed(chain_s):
            merged_s.update(sd)
        return merged_v, merged_s, parents

    def _encode_mic_vec_array(self, vecs: Dict[str, Tuple[float, float, float, float]]) -> bytes:
        arr = bytearray(struct.pack('<I', len(vecs)))
        zero_guid = b'\x00' * 16
        for pname, rgba in vecs.items():
            arr.extend(write_prop_name(self.dst, 'ParameterName', pname))
            arr.extend(write_prop_struct(self.dst, 'ParameterValue', 'LinearColor', struct.pack('<4f', *rgba)))
            arr.extend(write_prop_struct(self.dst, 'ExpressionGUID', 'Guid', zero_guid))
            arr.extend(write_prop_none(self.dst))
        return bytes(arr)

    def _encode_mic_scalar_array(self, scalars: Dict[str, float]) -> bytes:
        arr = bytearray(struct.pack('<I', len(scalars)))
        zero_guid = b'\x00' * 16
        for pname, val in scalars.items():
            arr.extend(write_prop_name(self.dst, 'ParameterName', pname))
            arr.extend(write_prop_float(self.dst, 'ParameterValue', float(val)))
            arr.extend(write_prop_struct(self.dst, 'ExpressionGUID', 'Guid', zero_guid))
            arr.extend(write_prop_none(self.dst))
        return bytes(arr)

    def _clone_brdf_mic(
        self,
        src_name: str,
        src_ref: int,
        color_dst_ref: int,
        masks_dst_ref: Optional[int],
        donor_ref: Optional[int] = None,
        tail_ts_offs: Optional[List[int]] = None,
    ) -> int:
        """Clone donor TFOC TextureSet + MIC binding Color_NormX/Masks_NormY and exact TWFC Vector/Scalar params."""
        donor_ts = self.dst.exports[self.donor_ts_ref - 1]
        _, ts_props = parse_props(self.dst, donor_ts.data, 4)
        ts_buf = bytearray(struct.pack('<i', 0))
        for nm, tn, sn, ai, raw in ts_props:
            if nm == 'Intermediates' and tn == 'ArrayProperty':
                cnt = struct.unpack_from('<I', raw, 0)[0]
                refs = list(struct.unpack_from(f'<{cnt}i', raw, 4))
                if len(refs) >= 1:
                    refs[0] = color_dst_ref
                if len(refs) >= 2 and masks_dst_ref:
                    refs[1] = masks_dst_ref
                new_raw = struct.pack(f'<I{len(refs)}i', len(refs), *refs)
                ts_buf.extend(write_prop_array(self.dst, 'Intermediates', new_raw, ai))
            elif tn == 'ObjectProperty':
                ts_buf.extend(write_prop_obj(self.dst, nm, struct.unpack_from('<i', raw, 0)[0], ai))
        ts_buf.extend(write_prop_none(self.dst))

        new_ts_ref = self.dst.add_export(
            class_index=donor_ts.class_index,
            super_index=0,
            outer_index=self.twfc_group_ref,
            obj_name=f'TWFC_TS_{src_name}_{src_ref}',
            object_flags=0x000F000400000000,
            data=bytes(ts_buf),
        )

        use_donor_ref = donor_ref or self.donor_brdf_mic_ref
        donor_mic = self.dst.exports[use_donor_ref - 1]
        tail_pos, mic_props = parse_props(self.dst, donor_mic.data, 4)
        mic_tail = bytearray(donor_mic.data[tail_pos:])
        if tail_ts_offs:
            for toff in tail_ts_offs:
                if 0 <= toff <= len(mic_tail) - 4:
                    struct.pack_into('<i', mic_tail, toff, new_ts_ref)

        # Read donor VectorParameterValues & ScalarParameterValues as baseline defaults
        donor_vecs: Dict[str, Tuple[float, float, float, float]] = {}
        donor_scalars: Dict[str, float] = {}
        for nm, tn, sn, ai, raw in mic_props:
            if nm == 'VectorParameterValues' and tn == 'ArrayProperty':
                cnt = struct.unpack_from('<I', raw, 0)[0]
                ap = 4
                for _ in range(cnt):
                    ap, sub = parse_props(self.dst, raw, ap)
                    spd = props_to_dict(sub)
                    if 'ParameterName' in spd and 'ParameterValue' in spd and len(spd['ParameterValue'][3]) >= 16:
                        pn = self.dst.names[struct.unpack_from('<i', spd['ParameterName'][3], 0)[0]][0]
                        donor_vecs[pn] = struct.unpack_from('<4f', spd['ParameterValue'][3], 0)
            elif nm == 'ScalarParameterValues' and tn == 'ArrayProperty':
                cnt = struct.unpack_from('<I', raw, 0)[0]
                ap = 4
                for _ in range(cnt):
                    ap, sub = parse_props(self.dst, raw, ap)
                    spd = props_to_dict(sub)
                    if 'ParameterName' in spd and 'ParameterValue' in spd and len(spd['ParameterValue'][3]) >= 4:
                        pn = self.dst.names[struct.unpack_from('<i', spd['ParameterName'][3], 0)[0]][0]
                        donor_scalars[pn] = struct.unpack_from('<f', spd['ParameterValue'][3], 0)[0]

        # Extract TWFC params (only if src_ref is a real local export)
        twfc_vecs, twfc_scalars, _ = self._extract_twfc_mic_params(src_ref) if src_ref > 0 and src_ref <= len(self.src.exports) else ({}, {}, [])
        low = src_name.lower()
        is_noemiss = ('noemiss' in low or 'no_emiss' in low or 'noemi' in low or 'oemi' in low)

        # Merge vectors: clear donor's hardcoded Emissive_Color unless TWFC explicitly sets one!
        merged_vecs = dict(donor_vecs)
        if 'Emissive_Color' in twfc_vecs:
            merged_vecs['Emissive_Color'] = twfc_vecs['Emissive_Color']
        elif 'Emissive_Color' in merged_vecs:
            merged_vecs['Emissive_Color'] = (0.0, 0.0, 0.0, 1.0)

        vec_map = {
            'Cust_Color_A': 'Cust Color A',
            'Cust_COLOR_B': 'Cust COLOR B',
            'Cust Color A': 'Cust Color A',
            'Cust COLOR B': 'Cust COLOR B',
            'Reflection_ColorTint': 'Reflection_ColorTint',
            'DiffuseSpecColorTint': 'DiffuseSpecColorTint',
            'CLR_s_BrightenClr': 'CLR_s_BrightenClr',
        }
        for src_k, dst_k in vec_map.items():
            if src_k in twfc_vecs:
                merged_vecs[dst_k] = twfc_vecs[src_k]

        # Merge scalars: clear donor monitor-screen brighten/cubemap-washout defaults, then apply TWFC scalars
        merged_scalars = dict(donor_scalars)
        merged_scalars['Diffuse_ReflectionIntensity'] = 0.08
        merged_scalars['DiffuseIntensity'] = 0.90
        if 'Clr_S_Darken_Intensity' in merged_scalars:
            merged_scalars['Clr_S_Darken_Intensity'] = 0.0
        if 'Clr_S_Brighten_Power' in merged_scalars:
            merged_scalars['Clr_S_Brighten_Power'] = 1.0
        if 'Clr_S_Brighten_Shift' in merged_scalars:
            merged_scalars['Clr_S_Brighten_Shift'] = 0.0
        if is_noemiss:
            merged_scalars['EmissiveIntensity'] = 0.0
        elif 'EmissiveIntensity' in twfc_scalars:
            merged_scalars['EmissiveIntensity'] = min(max(float(twfc_scalars['EmissiveIntensity']), 0.0), 6.0)
        elif 'Emissive_Color' in twfc_vecs and max(twfc_vecs['Emissive_Color'][:3]) > 0.02:
            merged_scalars['EmissiveIntensity'] = 1.2
        else:
            merged_scalars['EmissiveIntensity'] = 0.0

        scalar_clamps = {
            'DiffuseIntensity': (0.2, 1.05),
            'NormalMapIntensity': (0.1, 3.0),
            'SpecularIntensity': (0.1, 2.5),
            'SpecularPower': (5.0, 500.0),
            'SpecPowerAdd': (0.0, 2.0),
            'Diffuse_ReflectionIntensity': (0.02, 0.18),
            'DetailUTiling': (0.5, 64.0),
            'DetailVTiling': (0.5, 64.0),
            'DetailNormalMapIntensity': (0.0, 2.0),
        }
        for sk, (lo, hi) in scalar_clamps.items():
            if sk in twfc_scalars:
                merged_scalars[sk] = min(max(float(twfc_scalars[sk]), lo), hi)
        if 'UTiling' in twfc_scalars:
            uv = min(max(float(twfc_scalars['UTiling']), 0.05), 32.0)
            merged_scalars['UTile'] = uv
            if 'UTile_A' in merged_scalars:
                merged_scalars['UTile_A'] = uv
        if 'VTiling' in twfc_scalars:
            vv = min(max(float(twfc_scalars['VTiling']), 0.05), 32.0)
            merged_scalars['VTile'] = vv
            if 'VTile_A' in merged_scalars:
                merged_scalars['VTile_A'] = vv

        mic_buf = bytearray(struct.pack('<i', 0))
        wrote_v = False
        wrote_s = False
        for nm, tn, sn, ai, raw in mic_props:
            if nm == 'TextureSetParameterValues' and tn == 'ArrayProperty':
                cnt = struct.unpack_from('<I', raw, 0)[0]
                ap = 4
                new_arr = bytearray(struct.pack('<I', cnt))
                for k in range(cnt):
                    sub_start = ap
                    ap, sub = parse_props(self.dst, raw, ap)
                    if k == 0:
                        for snm, stn, ssn, sai, sraw in sub:
                            if snm == 'ParameterValue' and stn == 'ObjectProperty':
                                new_arr.extend(write_prop_obj(self.dst, snm, new_ts_ref, sai))
                            elif stn == 'NameProperty':
                                ni, nnum = struct.unpack_from('<ii', sraw, 0)
                                new_arr.extend(write_prop_name(self.dst, snm, self.dst.names[ni][0], nnum, sai))
                            elif stn == 'StructProperty':
                                new_arr.extend(write_prop_struct(self.dst, snm, ssn, sraw, sai))
                            elif stn == 'ObjectProperty':
                                new_arr.extend(write_prop_obj(self.dst, snm, struct.unpack_from('<i', sraw, 0)[0], sai))
                        new_arr.extend(write_prop_none(self.dst))
                    else:
                        new_arr.extend(raw[sub_start:ap])
                mic_buf.extend(write_prop_array(self.dst, nm, bytes(new_arr), ai))
            elif nm == 'VectorParameterValues' and tn == 'ArrayProperty':
                mic_buf.extend(write_prop_array(self.dst, nm, self._encode_mic_vec_array(merged_vecs), ai))
                wrote_v = True
            elif nm == 'ScalarParameterValues' and tn == 'ArrayProperty':
                mic_buf.extend(write_prop_array(self.dst, nm, self._encode_mic_scalar_array(merged_scalars), ai))
                wrote_s = True
            elif tn == 'StructProperty':
                mic_buf.extend(write_prop_struct(self.dst, nm, sn, raw, ai))
            elif tn == 'ArrayProperty':
                mic_buf.extend(write_prop_array(self.dst, nm, raw, ai))
            elif tn == 'ObjectProperty':
                mic_buf.extend(write_prop_obj(self.dst, nm, struct.unpack_from('<i', raw, 0)[0], ai))
            elif tn == 'BoolProperty':
                mic_buf.extend(write_prop_bool(self.dst, nm, bool(raw), ai))
            elif tn == 'FloatProperty':
                mic_buf.extend(write_prop_float(self.dst, nm, struct.unpack_from('<f', raw, 0)[0], ai))
            elif tn == 'IntProperty':
                mic_buf.extend(write_prop_int(self.dst, nm, struct.unpack_from('<i', raw, 0)[0], ai))
        if not wrote_v and merged_vecs:
            mic_buf.extend(write_prop_array(self.dst, 'VectorParameterValues', self._encode_mic_vec_array(merged_vecs)))
        if not wrote_s and merged_scalars:
            mic_buf.extend(write_prop_array(self.dst, 'ScalarParameterValues', self._encode_mic_scalar_array(merged_scalars)))
        mic_buf.extend(write_prop_none(self.dst))
        mic_buf.extend(mic_tail)

        return self.dst.add_export(
            class_index=donor_mic.class_index,
            super_index=0,
            outer_index=self.twfc_group_ref,
            obj_name=f'TWFC_MIC_{src_name}_{src_ref}',
            object_flags=0x000F000400000000,
            data=bytes(mic_buf),
        )

    def _clone_unlit_mic(self, src_name: str, src_ref: int, tex_dst_ref: int, emissive_intensity: float = 1.0) -> int:
        """Clone donor EnergonSigns_CLR_Mat MIC for skyboxes / glowing signs / unlit trims / light rays."""
        donor_mic = self.dst.exports[self.donor_unlit_mic_ref - 1]
        tail_pos, mic_props = parse_props(self.dst, donor_mic.data, 4)
        mic_tail = bytearray(donor_mic.data[tail_pos:])
        if self.donor_unlit_tail_tex_off >= 0 and self.donor_unlit_tail_tex_off + 4 <= len(mic_tail):
            struct.pack_into('<i', mic_tail, self.donor_unlit_tail_tex_off, tex_dst_ref)

        mic_buf = bytearray(struct.pack('<i', 0))
        for nm, tn, sn, ai, raw in mic_props:
            if nm == 'TextureParameterValues' and tn == 'ArrayProperty':
                cnt = struct.unpack_from('<I', raw, 0)[0]
                ap = 4
                new_arr = bytearray(struct.pack('<I', cnt))
                for k in range(cnt):
                    sub_start = ap
                    ap, sub = parse_props(self.dst, raw, ap)
                    if k == 0:
                        for snm, stn, ssn, sai, sraw in sub:
                            if snm == 'ParameterValue' and stn == 'ObjectProperty':
                                new_arr.extend(write_prop_obj(self.dst, snm, tex_dst_ref, sai))
                            elif stn == 'NameProperty':
                                ni, nnum = struct.unpack_from('<ii', sraw, 0)
                                new_arr.extend(write_prop_name(self.dst, snm, self.dst.names[ni][0], nnum, sai))
                            elif stn == 'StructProperty':
                                new_arr.extend(write_prop_struct(self.dst, snm, ssn, sraw, sai))
                        new_arr.extend(write_prop_none(self.dst))
                    else:
                        new_arr.extend(raw[sub_start:ap])
                mic_buf.extend(write_prop_array(self.dst, nm, bytes(new_arr), ai))
            elif nm == 'ScalarParameterValues' and tn == 'ArrayProperty':
                cnt = struct.unpack_from('<I', raw, 0)[0]
                ap = 4
                new_arr = bytearray(struct.pack('<I', cnt))
                for _ in range(cnt):
                    ap, sub = parse_props(self.dst, raw, ap)
                    spd = props_to_dict(sub)
                    pname_l = ''
                    if 'ParameterName' in spd:
                        pname_l = self.dst.names[struct.unpack_from('<i', spd['ParameterName'][3], 0)[0]][0].lower()
                    for snm, stn, ssn, sai, sraw in sub:
                        if snm == 'ParameterValue' and stn == 'FloatProperty' and 'emiss' in pname_l:
                            new_arr.extend(write_prop_float(self.dst, snm, float(emissive_intensity), sai))
                        elif stn == 'FloatProperty':
                            new_arr.extend(write_prop_float(self.dst, snm, struct.unpack_from('<f', sraw, 0)[0], sai))
                        elif stn == 'NameProperty':
                            ni, nnum = struct.unpack_from('<ii', sraw, 0)
                            new_arr.extend(write_prop_name(self.dst, snm, self.dst.names[ni][0], nnum, sai))
                        elif stn == 'StructProperty':
                            new_arr.extend(write_prop_struct(self.dst, snm, ssn, sraw, sai))
                    new_arr.extend(write_prop_none(self.dst))
                mic_buf.extend(write_prop_array(self.dst, nm, bytes(new_arr), ai))
            elif tn == 'StructProperty':
                mic_buf.extend(write_prop_struct(self.dst, nm, sn, raw, ai))
            elif tn == 'ArrayProperty':
                mic_buf.extend(write_prop_array(self.dst, nm, raw, ai))
            elif tn == 'ObjectProperty':
                mic_buf.extend(write_prop_obj(self.dst, nm, struct.unpack_from('<i', raw, 0)[0], ai))
            elif tn == 'BoolProperty':
                mic_buf.extend(write_prop_bool(self.dst, nm, bool(raw), ai))
            elif tn == 'FloatProperty':
                mic_buf.extend(write_prop_float(self.dst, nm, struct.unpack_from('<f', raw, 0)[0], ai))
            elif tn == 'IntProperty':
                mic_buf.extend(write_prop_int(self.dst, nm, struct.unpack_from('<i', raw, 0)[0], ai))
        mic_buf.extend(write_prop_none(self.dst))
        mic_buf.extend(mic_tail)

        return self.dst.add_export(
            class_index=donor_mic.class_index,
            super_index=0,
            outer_index=self.twfc_group_ref,
            obj_name=f'TWFC_UMIC_{src_name}_{src_ref}',
            object_flags=0x000F000400000000,
            data=bytes(mic_buf),
        )

    def _clone_fx_mic(
        self,
        src_name: str,
        src_ref: int,
        donor_ref: int,
        color_rgb: Optional[Tuple[float, float, float]] = None,
        intensity: Optional[float] = None,
    ) -> int:
        """Clone a native TFOC FX MIC (MonitorScreen, GlowSphere, FogSheet, Smoke) with TWFC color/intensity."""
        donor_mic = self.dst.exports[donor_ref - 1]
        tail_pos, mic_props = parse_props(self.dst, donor_mic.data, 4)
        mic_tail = donor_mic.data[tail_pos:]
        mic_buf = bytearray(struct.pack('<i', 0))
        for nm, tn, sn, ai, raw in mic_props:
            if nm == 'VectorParameterValues' and tn == 'ArrayProperty' and color_rgb is not None:
                cnt = struct.unpack_from('<I', raw, 0)[0]
                ap = 4
                new_arr = bytearray(struct.pack('<I', cnt))
                rgba = (float(color_rgb[0]), float(color_rgb[1]), float(color_rgb[2]), 1.0)
                for _ in range(cnt):
                    ap, sub = parse_props(self.dst, raw, ap)
                    for snm, stn, ssn, sai, sraw in sub:
                        if snm == 'ParameterValue' and stn == 'StructProperty' and ssn == 'LinearColor':
                            new_arr.extend(write_prop_struct(self.dst, snm, ssn, struct.pack('<4f', *rgba), sai))
                        elif stn == 'NameProperty':
                            ni, nnum = struct.unpack_from('<ii', sraw, 0)
                            new_arr.extend(write_prop_name(self.dst, snm, self.dst.names[ni][0], nnum, sai))
                        elif stn == 'StructProperty':
                            new_arr.extend(write_prop_struct(self.dst, snm, ssn, sraw, sai))
                    new_arr.extend(write_prop_none(self.dst))
                mic_buf.extend(write_prop_array(self.dst, nm, bytes(new_arr), ai))
            elif nm == 'ScalarParameterValues' and tn == 'ArrayProperty' and intensity is not None:
                cnt = struct.unpack_from('<I', raw, 0)[0]
                ap = 4
                new_arr = bytearray(struct.pack('<I', cnt))
                for _ in range(cnt):
                    ap, sub = parse_props(self.dst, raw, ap)
                    spd = props_to_dict(sub)
                    pname_l = ''
                    if 'ParameterName' in spd:
                        pname_l = self.dst.names[struct.unpack_from('<i', spd['ParameterName'][3], 0)[0]][0].lower()
                    for snm, stn, ssn, sai, sraw in sub:
                        if snm == 'ParameterValue' and stn == 'FloatProperty' and ('intens' in pname_l):
                            new_arr.extend(write_prop_float(self.dst, snm, float(intensity), sai))
                        elif stn == 'FloatProperty':
                            new_arr.extend(write_prop_float(self.dst, snm, struct.unpack_from('<f', sraw, 0)[0], sai))
                        elif stn == 'NameProperty':
                            ni, nnum = struct.unpack_from('<ii', sraw, 0)
                            new_arr.extend(write_prop_name(self.dst, snm, self.dst.names[ni][0], nnum, sai))
                        elif stn == 'StructProperty':
                            new_arr.extend(write_prop_struct(self.dst, snm, ssn, sraw, sai))
                    new_arr.extend(write_prop_none(self.dst))
                mic_buf.extend(write_prop_array(self.dst, nm, bytes(new_arr), ai))
            elif tn == 'StructProperty':
                mic_buf.extend(write_prop_struct(self.dst, nm, sn, raw, ai))
            elif tn == 'ArrayProperty':
                mic_buf.extend(write_prop_array(self.dst, nm, raw, ai))
            elif tn == 'ObjectProperty':
                mic_buf.extend(write_prop_obj(self.dst, nm, struct.unpack_from('<i', raw, 0)[0], ai))
            elif tn == 'BoolProperty':
                mic_buf.extend(write_prop_bool(self.dst, nm, bool(raw), ai))
            elif tn == 'FloatProperty':
                mic_buf.extend(write_prop_float(self.dst, nm, struct.unpack_from('<f', raw, 0)[0], ai))
            elif tn == 'IntProperty':
                mic_buf.extend(write_prop_int(self.dst, nm, struct.unpack_from('<i', raw, 0)[0], ai))
        mic_buf.extend(write_prop_none(self.dst))
        mic_buf.extend(mic_tail)
        return self.dst.add_export(
            class_index=donor_mic.class_index,
            super_index=0,
            outer_index=self.twfc_group_ref,
            obj_name=f'TWFC_FXMIC_{src_name}_{src_ref}',
            object_flags=0x000F000400000000,
            data=bytes(mic_buf),
        )

    def _extract_mat_tint_rgb(self, src_ref: int) -> Optional[Tuple[float, float, float]]:
        """Extract dominant non-black VectorParameterValues LinearColor RGB along MIC parent chain."""
        en = '>' if self.src.big_endian else '<'
        cur = src_ref
        for _ in range(6):
            if cur <= 0 or cur > len(self.src.exports):
                break
            e = self.src.exports[cur - 1]
            cn = self.src.export_class_name(e)
            if cn != 'MaterialInstanceConstant':
                break
            try:
                _, props = parse_props(self.src, e.data, find_props_start(self.src, e.data))
                pd = props_to_dict(props)
                if 'VectorParameterValues' in pd:
                    raw = pd['VectorParameterValues'][3]
                    cnt = struct.unpack_from(en + 'I', raw, 0)[0]
                    ap = 4
                    best_rgb = None
                    best_score = -1.0
                    for _ in range(cnt):
                        ap, sprops = parse_props(self.src, raw, ap)
                        spd = props_to_dict(sprops)
                        pname = ''
                        if 'ParameterName' in spd:
                            ni = struct.unpack_from(en + 'i', spd['ParameterName'][3], 0)[0]
                            if 0 <= ni < len(self.src.names):
                                pname = self.src.names[ni][0].lower()
                        if 'ParameterValue' in spd and len(spd['ParameterValue'][3]) >= 12:
                            r, g, b = struct.unpack_from(en + '3f', spd['ParameterValue'][3], 0)
                            peak = max(r, g, b)
                            if peak > 0.02:
                                score = peak + (2.0 if any(k in pname for k in ('color', 'tint', 'emiss', 'glow', 'ray', 'beam')) else 0.0)
                                if score > best_score:
                                    best_score = score
                                    best_rgb = (max(0.0, r), max(0.0, g), max(0.0, b))
                    if best_rgb is not None:
                        return best_rgb
                if 'Parent' in pd:
                    cur = struct.unpack_from(en + 'i', pd['Parent'][3], 0)[0]
                else:
                    break
            except Exception:
                break
        return None

    def _encode_dxt1_mip(self, pixels: List[Tuple[int, int, int]], w: int, h: int) -> bytes:
        """Encode RGBA/RGB pixel list (len w*h, 0..255) into PC LE PF_DXT1 mip bytes."""
        bw = max(1, (w + 3) // 4)
        bh = max(1, (h + 3) // 4)
        out = bytearray(bw * bh * 8)
        o_pos = 0
        for by in range(bh):
            y0 = by * 4
            for bx in range(bw):
                x0 = bx * 4
                blk = []
                min_y = 100000
                max_y = -1
                min_px = (0, 0, 0)
                max_px = (0, 0, 0)
                for dy in range(4):
                    py = min(y0 + dy, h - 1) * w
                    for dx in range(4):
                        px = min(x0 + dx, w - 1)
                        r, g, b = pixels[py + px]
                        lum = r * 3 + g * 6 + b
                        blk.append((r, g, b, lum))
                        if lum < min_y:
                            min_y = lum
                            min_px = (r, g, b)
                        if lum > max_y:
                            max_y = lum
                            max_px = (r, g, b)
                c0 = ((max_px[0] >> 3) << 11) | ((max_px[1] >> 2) << 5) | (max_px[2] >> 3)
                c1 = ((min_px[0] >> 3) << 11) | ((min_px[1] >> 2) << 5) | (min_px[2] >> 3)
                if c0 == c1:
                    struct.pack_into('<HHI', out, o_pos, c0, c1, 0)
                    o_pos += 8
                    continue
                if c0 < c1:
                    c0, c1 = c1, c0
                    min_y, max_y = max_y, min_y
                span = max_y - min_y
                bits = 0
                for idx_p, (_, _, _, lum) in enumerate(blk):
                    t = (lum - min_y) / span if span != 0 else 0.0
                    # DXT1 (c0>c1): 0=c0(t=0), 2=2/3c0+1/3c1(t=0.33), 3=1/3c0+2/3c1(t=0.67), 1=c1(t=1)
                    if t < 0.166:
                        code = 0
                    elif t < 0.500:
                        code = 2
                    elif t < 0.833:
                        code = 3
                    else:
                        code = 1
                    bits |= (code << (idx_p * 2))
                struct.pack_into('<HHI', out, o_pos, c0, c1, bits)
                o_pos += 8
        return bytes(out)

    def _create_dxt1_tex_from_mip0(self, name: str, pixels: List[Tuple[int, int, int]], w: int, h: int, srgb: bool = True) -> int:
        """Create an inline PC LE PF_DXT1 Texture2D export with full mipchain from mip0 pixels."""
        mips: List[Tuple[int, int, bytes]] = []
        cw, ch = w, h
        cur = pixels
        num_mips = max(w, h).bit_length()
        for _ in range(num_mips):
            mips.append((max(1, cw), max(1, ch), self._encode_dxt1_mip(cur, max(1, cw), max(1, ch))))
            if cw <= 1 and ch <= 1:
                break
            nw = max(1, cw // 2)
            nh = max(1, ch // 2)
            nxt: List[Tuple[int, int, int]] = []
            for y in range(nh):
                sy0 = min(y * 2, ch - 1)
                sy1 = min(sy0 + 1, ch - 1)
                for x in range(nw):
                    sx0 = min(x * 2, cw - 1)
                    sx1 = min(sx0 + 1, cw - 1)
                    p00 = cur[sy0 * cw + sx0]
                    p10 = cur[sy0 * cw + sx1]
                    p01 = cur[sy1 * cw + sx0]
                    p11 = cur[sy1 * cw + sx1]
                    nxt.append((
                        (p00[0] + p10[0] + p01[0] + p11[0]) >> 2,
                        (p00[1] + p10[1] + p01[1] + p11[1]) >> 2,
                        (p00[2] + p10[2] + p01[2] + p11[2]) >> 2,
                    ))
            cur = nxt
            cw, ch = nw, nh

        buf = bytearray()
        buf.extend(struct.pack('<i', 0))
        buf.extend(write_prop_int(self.dst, 'SizeX', w))
        buf.extend(write_prop_int(self.dst, 'SizeY', h))
        buf.extend(write_prop_int(self.dst, 'OriginalSizeX', w))
        buf.extend(write_prop_int(self.dst, 'OriginalSizeY', h))
        buf.extend(write_prop_byte_enum(self.dst, 'Format', 'PF_DXT1'))
        if srgb:
            buf.extend(write_prop_bool(self.dst, 'SRGB', True))
        buf.extend(write_prop_byte_enum(self.dst, 'LODGroup', 'TEXTUREGROUP_World'))
        buf.extend(write_prop_bool(self.dst, 'NeverStream', True))
        buf.extend(write_prop_int(self.dst, 'MipTailBaseIdx', len(mips) - 1))
        buf.extend(write_prop_none(self.dst))
        buf.extend(struct.pack('<I', len(mips)))

        patch_offs: List[Tuple[int, int]] = []
        for mw, mh, mb in mips:
            buf.extend(struct.pack('<3I', 0, len(mb), len(mb)))
            f_rel = len(buf)
            patch_offs.append((f_rel, f_rel + 8))
            buf.extend(struct.pack('<2I', 0, 0))
            buf.extend(mb)
            buf.extend(struct.pack('<2I', mw, mh))

        return self.dst.add_export(
            class_index=self.cls_tex2d,
            super_index=0,
            outer_index=self.twfc_group_ref,
            obj_name=name,
            object_flags=0x000F000400000000,
            data=bytes(buf),
            bulk_patch_offsets=patch_offs,
        )

    def _prepare_unlit_texture(self, src_ref: int, mat_name: str, tex_dst_ref: int) -> int:
        """Extract single channel + apply TWFC Vector tint for channel-packed VFX masks."""
        if not hasattr(self, 'unlit_tex_cache'):
            self.unlit_tex_cache = {}
        te = self.dst.exports[tex_dst_ref - 1]
        tname = self.dst.names[te.object_name[0]][0].lower()
        mlow = mat_name.lower()

        is_packed_cloud = 'diffclouds' in tname or 'lightvolume' in mlow or 'energonplasma' in mlow
        is_packed_rays = 'lightrays' in tname or 'lightrays' in mlow
        is_packed_fence = 'energyfence' in tname or 'energyfence' in mlow
        is_packed_bridge = 'hallobridge' in tname or 'lasertarget' in mlow
        is_tintable_mono = any(k in tname for k in ('waterfall', 'pinlights', 'lightbeam_falloff', 'drips_mask', 'chainlinkfence'))
        if not (is_packed_cloud or is_packed_rays or is_packed_fence or is_packed_bridge or is_tintable_mono):
            return tex_dst_ref

        tint = self._extract_mat_tint_rgb(src_ref)
        if 'lightvolume' in mlow and tint is None:
            tint = (0.85, 0.72, 0.55)
        elif 'energonplasma' in mlow and tint is None:
            tint = (0.15, 0.65, 1.0)
        elif 'lightrays' in mlow and tint is None:
            tint = (0.95, 0.55, 0.30)
        elif is_packed_fence and tint is None:
            tint = (0.85, 0.15, 0.10) if 'purple' not in mlow else (0.28, 0.14, 0.90)
        elif 'waterfall' in tname and tint is None:
            tint = (0.10, 0.45, 0.85)
        if tint is None and not (is_packed_cloud or is_packed_rays or is_packed_fence or is_packed_bridge):
            return tex_dst_ref
        if tint is None:
            tint = (1.0, 1.0, 1.0)

        # Normalize bright HDR tints cleanly & scale additive/volumetric intensity so beams remain translucent
        peak = max(tint[0], tint[1], tint[2], 0.01)
        if peak > 1.0:
            tint = (tint[0] / peak, tint[1] / peak, tint[2] / peak)
        if 'lightvolume' in mlow:
            intensity = 0.05
        elif 'lightrays' in mlow:
            intensity = 0.08
        elif is_packed_fence or is_packed_bridge:
            intensity = 0.50
        elif 'waterfall' in tname:
            intensity = 0.60
        elif 'energonplasma' in mlow:
            intensity = 0.65
        else:
            intensity = 0.90

        ckey = (tex_dst_ref, round(tint[0], 2), round(tint[1], 2), round(tint[2], 2), round(intensity, 2))
        if ckey in self.unlit_tex_cache:
            return self.unlit_tex_cache[ckey]

        d = te.data
        end_p, tprops = parse_props(self.dst, d, find_props_start(self.dst, d))
        tpd = props_to_dict(tprops)
        fmt = self.dst.names[struct.unpack_from('<i', tpd['Format'][3], 0)[0]][0]
        sx = struct.unpack_from('<i', tpd['SizeX'][3], 0)[0]
        sy = struct.unpack_from('<i', tpd['SizeY'][3], 0)[0]
        if fmt not in ('PF_DXT1', 'PF_DXT5') or sx > 1024 or sy > 1024 or sx < 4 or sy < 4:
            return tex_dst_ref
        fl, ec, sd, _ = struct.unpack_from('<4I', d, end_p + 4)
        if fl != 0 or sd <= 0 or end_p + 24 + sd > len(d):
            return tex_dst_ref
        mb = d[end_p + 24:end_p + 24 + sd]

        is_dxt5 = (fmt == 'PF_DXT5')
        bsize = 16 if is_dxt5 else 8
        bw = max(1, sx // 4)
        pixels: List[Tuple[int, int, int]] = [(0, 0, 0)] * (sx * sy)
        for py in range(sy):
            by, iy = py // 4, py % 4
            for px in range(sx):
                bx, ix = px // 4, px % 4
                boff = (by * bw + bx) * bsize + (8 if is_dxt5 else 0)
                c0, c1, code = struct.unpack_from('<HHI', mb, boff)
                r0, g0, b0 = ((c0 >> 11) & 31) * 255 // 31, ((c0 >> 5) & 63) * 255 // 63, (c0 & 31) * 255 // 31
                r1, g1, b1 = ((c1 >> 11) & 31) * 255 // 31, ((c1 >> 5) & 63) * 255 // 63, (c1 & 31) * 255 // 31
                ci = (code >> (2 * (iy * 4 + ix))) & 3
                if ci == 0:
                    r, g, b = r0, g0, b0
                elif ci == 1:
                    r, g, b = r1, g1, b1
                elif c0 > c1 or is_dxt5:
                    if ci == 2:
                        r, g, b = (2 * r0 + r1) // 3, (2 * g0 + g1) // 3, (2 * b0 + b1) // 3
                    else:
                        r, g, b = (r0 + 2 * r1) // 3, (g0 + 2 * g1) // 3, (b0 + 2 * b1) // 3
                else:
                    if ci == 2:
                        r, g, b = (r0 + r1) // 2, (g0 + g1) // 2, (b0 + b1) // 2
                    else:
                        r, g, b = 0, 0, 0

                if is_packed_fence:
                    m = (r * g) // 255
                elif is_packed_bridge:
                    m = max(r, g) if 'laser' in mlow else g
                elif is_packed_cloud or is_packed_rays:
                    m = r
                else:
                    m = max(r, g, b)
                sc = m * intensity
                pixels[py * sx + px] = (
                    min(255, int(sc * tint[0])),
                    min(255, int(sc * tint[1])),
                    min(255, int(sc * tint[2])),
                )

        new_tex = self._create_dxt1_tex_from_mip0(f'TWFC_TU_{src_ref}_{len(self.unlit_tex_cache)}', pixels, sx, sy)
        self.unlit_tex_cache[ckey] = new_tex
        return new_tex

    def _get_ext_pc_pkg(self, outer_name: Optional[str]):
        """Load and cache an external PC LE TWFC package from TransGame/CookedPC/<outer_name>.xxx."""
        if not outer_name:
            return None
        ostem = outer_name.lower()
        pkg_path = self.tfc.pc_xxx_files.get(ostem) or self.tfc.xxx_files.get(ostem)
        if not pkg_path:
            return None
        ext_pkgs = getattr(self, '_ext_pkg_cache', None)
        if ext_pkgs is None:
            ext_pkgs = {}
            self._ext_pkg_cache = ext_pkgs
        ext_caches = getattr(self, '_ext_tex_caches', None)
        if ext_caches is None:
            ext_caches = {}
            self._ext_tex_caches = ext_caches
        if ostem not in ext_pkgs:
            try:
                ext_pkgs[ostem] = UPKPackage.load(pkg_path)
                ext_caches[ostem] = {}
            except Exception:
                ext_pkgs[ostem] = None
                ext_caches[ostem] = {}
        pkg = ext_pkgs[ostem]
        if pkg is None:
            return None
        return pkg, pkg_path, ext_caches[ostem]

    def _convert_texture2d_from_pc_pkg(self, src_name: str, outer_pkg: str) -> Optional[int]:
        got = self._get_ext_pc_pkg(outer_pkg)
        if not got:
            return None
        ext_pkg, pkg_path, ext_cache = got
        if ext_pkg.big_endian:
            return None
        tlow = src_name.lower()
        found_ref = 0
        for idx, ex in enumerate(ext_pkg.exports):
            if ext_pkg.export_class_name(ex) == 'Texture2D' and ext_pkg.names[ex.object_name[0]][0].lower() == tlow:
                found_ref = idx + 1
                break
        if found_ref <= 0:
            return None
        saved_src, saved_dir, saved_cache = self.src, self.src_dir, self.tex_cache
        try:
            self.src = ext_pkg
            self.src_dir = os.path.dirname(pkg_path)
            self.tex_cache = ext_cache
            return self.convert_texture2d(found_ref)
        finally:
            self.src, self.src_dir, self.tex_cache = saved_src, saved_dir, saved_cache

    def _extract_twfc_textureset_ext(self, mat_ref: int, depth: int = 0) -> Optional[Tuple[str, str]]:
        """Walk TWFC MIC parent chain to find an imported external TextureSet (ts_ref < 0)."""
        if mat_ref <= 0 or depth > 6 or mat_ref > len(self.src.exports):
            return None
        exp = self.src.exports[mat_ref - 1]
        if self.src.export_class_name(exp) != 'MaterialInstanceConstant':
            return None
        en = '>' if self.src.big_endian else '<'
        try:
            _, props = parse_props(self.src, exp.data, find_props_start(self.src, exp.data))
            pd = props_to_dict(props)
            if 'TextureSetParameterValues' in pd:
                raw = pd['TextureSetParameterValues'][3]
                cnt = struct.unpack_from(en + 'I', raw, 0)[0]
                ap = 4
                for _ in range(cnt):
                    ap, sub = parse_props(self.src, raw, ap)
                    spd = props_to_dict(sub)
                    if 'ParameterValue' in spd and len(spd['ParameterValue'][3]) >= 4:
                        ts_ref = struct.unpack_from(en + 'i', spd['ParameterValue'][3], 0)[0]
                        if ts_ref < 0:
                            ts_nm = self.src.obj_name(ts_ref)
                            outer = root_outer_pkg_name(self.src, ts_ref)
                            if ts_nm and outer:
                                return (ts_nm, outer)
            if 'Parent' in pd and len(pd['Parent'][3]) >= 4:
                pref = struct.unpack_from(en + 'i', pd['Parent'][3], 0)[0]
                if pref > 0:
                    return self._extract_twfc_textureset_ext(pref, depth + 1)
        except Exception:
            pass
        return None

    def _resolve_external_textureset_by_name(self, ts_name: str, outer_pkg: str) -> Optional[Tuple[int, Optional[int]]]:
        """Resolve an imported TextureSet (e.g. ENV_Crater_CLR_TEXSET in ENV_IAC_Ground_p) into (c_dst, m_dst)."""
        got = self._get_ext_pc_pkg(outer_pkg)
        if not got:
            return None
        ext_pkg, pkg_path, ext_cache = got
        en = '>' if ext_pkg.big_endian else '<'
        tlow = ts_name.lower()
        c_ref = m_ref = 0
        for idx, ex in enumerate(ext_pkg.exports):
            if ext_pkg.export_class_name(ex) == 'TextureSet' and ext_pkg.names[ex.object_name[0]][0].lower() == tlow:
                try:
                    _, props = parse_props(ext_pkg, ex.data, 4)
                    pd = props_to_dict(props)
                    if 'Intermediates' in pd:
                        raw = pd['Intermediates'][3]
                        cnt = struct.unpack_from(en + 'I', raw, 0)[0]
                        refs = struct.unpack_from(en + f'{cnt}i', raw, 4)
                        if len(refs) >= 1 and refs[0] > 0:
                            c_ref = refs[0]
                        if len(refs) >= 2 and refs[1] > 0:
                            m_ref = refs[1]
                except Exception:
                    pass
                break
        if c_ref <= 0:
            stem = tlow
            for suf in ('_texset', '_txtset', '_clr'):
                if stem.endswith(suf):
                    stem = stem[:-len(suf)]
            pair = self._find_texset_pair_in_pkg(ext_pkg, stem)
            if pair:
                c_ref, m_ref = pair
        if c_ref <= 0:
            return None
        saved_src, saved_dir, saved_cache = self.src, self.src_dir, self.tex_cache
        try:
            self.src = ext_pkg
            self.src_dir = os.path.dirname(pkg_path)
            self.tex_cache = ext_cache
            c_dst = self.convert_texture2d(c_ref)
            m_dst = self.convert_texture2d(m_ref) if m_ref > 0 else None
        finally:
            self.src, self.src_dir, self.tex_cache = saved_src, saved_dir, saved_cache
        if c_dst:
            return (c_dst, m_dst)
        return None

    def convert_external_static_mesh(self, sm_name: str, outer_pkg: str) -> Optional[int]:
        """Resolve and convert an imported StaticMesh (sm_ref < 0) from TransGame/CookedPC/<outer_pkg>.xxx."""
        got = self._get_ext_pc_pkg(outer_pkg)
        if not got:
            return None
        ext_pkg, pkg_path, ext_cache = got
        slow = sm_name.lower()
        found_ref = 0
        for idx, ex in enumerate(ext_pkg.exports):
            if ext_pkg.export_class_name(ex) == 'StaticMesh' and ext_pkg.names[ex.object_name[0]][0].lower() == slow:
                found_ref = idx + 1
                break
        if found_ref <= 0:
            return None
        ext_sm_caches = getattr(self, '_ext_sm_caches', None)
        if ext_sm_caches is None:
            ext_sm_caches = {}
            self._ext_sm_caches = ext_sm_caches
        ext_mat_caches = getattr(self, '_ext_mat_caches', None)
        if ext_mat_caches is None:
            ext_mat_caches = {}
            self._ext_mat_caches = ext_mat_caches
        ostem = outer_pkg.lower()
        ext_sm_caches.setdefault(ostem, {})
        ext_mat_caches.setdefault(ostem, {})
        saved = (self.src, self.src_dir, self.tex_cache, self.sm_cache, self.mat_cache)
        try:
            self.src = ext_pkg
            self.src_dir = os.path.dirname(pkg_path)
            self.tex_cache = ext_cache
            self.sm_cache = ext_sm_caches[ostem]
            self.mat_cache = ext_mat_caches[ostem]
            return self.convert_static_mesh(found_ref)
        finally:
            self.src, self.src_dir, self.tex_cache, self.sm_cache, self.mat_cache = saved

    def _create_solid_dxt1_texture(self, name_hint: str, src_ref: int, rgb: Tuple[float, float, float]) -> int:
        if not hasattr(self, 'solid_tex_cache'):
            self.solid_tex_cache = {}
        # Clamp solid fallback luminance so untextured panels never blow out to pure bright white
        peak = max(rgb[0], rgb[1], rgb[2], 1e-6)
        scale = min(1.0, 0.45 / peak)
        r = min(255, max(0, int(rgb[0] * scale * 255)))
        g = min(255, max(0, int(rgb[1] * scale * 255)))
        b = min(255, max(0, int(rgb[2] * scale * 255)))
        key = (r, g, b)
        if key in self.solid_tex_cache:
            return self.solid_tex_cache[key]
        tex_ref = self._create_dxt1_tex_from_mip0(f'TWFC_TSolid_{src_ref}', [key] * 64, 8, 8)
        self.solid_tex_cache[key] = tex_ref
        return tex_ref

    def _get_dark_metal_fallback(self) -> int:
        """Return a clean dark brushed-Cybertronian-metal fallback MIC (never a computer monitor or bright grey grid!)."""
        fb = getattr(self, '_dark_metal_fb_ref', None)
        if fb is not None:
            return fb
        if self.donor_brdf_mic_ref and self.donor_ts_ref:
            try:
                tex = self._create_solid_dxt1_texture('DarkMetalFallback', 999991, (0.18, 0.20, 0.23))
                fb = self._clone_brdf_mic('TWFC_Fallback_DarkMetal', 999991, tex, None)
                self._dark_metal_fb_ref = fb
                return fb
            except Exception:
                pass
        self._dark_metal_fb_ref = self.fallback_mat_ref or 0
        return self._dark_metal_fb_ref

    def _clone_skybox_mat(self, src_name: str, src_ref: int, dst_tex_ref: int) -> int:
        """Clone the donor's native OPAQUE unlit skybox shader (never BLEND_Additive EnergonSigns_CLR_Mat!)."""
        # 1. ESC_Gladiator_ART_m: native SkyDome_PARENT_MAT via Spacedome_IaconSunset_MAT_INST
        sky_mic = self.dst.find_export('Spacedome_IaconSunset_MAT_INST', 'MaterialInstanceConstant')
        if sky_mic:
            orig_e = self.dst.exports[sky_mic - 1]
            p, props = parse_props(self.dst, orig_e.data, 4)
            tail = orig_e.data[p:]
            pd = props_to_dict(props)
            buf = bytearray(orig_e.data[:4])
            # Rewrite TextureParameterValues['SkyMap'] = dst_tex_ref and ScalarParameterValues['Intensity'/'Contrast']
            for nm, tn, sn, ai, raw in props:
                if nm == 'TextureParameterValues' and tn == 'ArrayProperty':
                    abuf = bytearray(struct.pack('<I', 1))
                    abuf.extend(write_prop_name(self.dst, 'ParameterName', 'SkyMap'))
                    abuf.extend(write_prop_obj(self.dst, 'ParameterValue', dst_tex_ref))
                    abuf.extend(write_prop_none(self.dst))
                    buf.extend(write_prop_array(self.dst, 'TextureParameterValues', bytes(abuf)))
                elif nm == 'ScalarParameterValues' and tn == 'ArrayProperty':
                    abuf = bytearray(struct.pack('<I', 3))
                    for spn, spv in (('Intensity', 1.35), ('Contrast', 1.15), ('Desaturation', 0.0)):
                        abuf.extend(write_prop_name(self.dst, 'ParameterName', spn))
                        abuf.extend(write_prop_float(self.dst, 'ParameterValue', spv))
                        abuf.extend(write_prop_none(self.dst))
                    buf.extend(write_prop_array(self.dst, 'ScalarParameterValues', bytes(abuf)))
                elif nm == 'LightingGuid' and tn == 'StructProperty':
                    buf.extend(write_prop_struct(self.dst, 'LightingGuid', 'Guid', hashlib.md5(f'TWFC_SKY_{src_ref}'.encode()).digest(), ai))
                else:
                    buf.extend(_write_prop_raw(self.dst, nm, tn, sn, ai, raw))
            buf.extend(write_prop_none(self.dst))
            buf.extend(tail)
            return self.dst.add_export(
                class_index=orig_e.class_index, super_index=0, outer_index=self.twfc_group_ref,
                obj_name=f'TWFC_SKY_{src_name}_{src_ref}', archetype_index=orig_e.archetype_index,
                object_flags=orig_e.object_flags, data=bytes(buf),
            )

        # 2. MP_Launch_ART_m (METROSKY_01_CLR_Mat) or ESC_Iacon_ART_m (RST_BlueSky_SkyMAT): opaque unlit Material
        for mat_nm, tex_nm in (('METROSKY_01_CLR_Mat', 'METROSKY_01_CLR'), ('RST_BlueSky_SkyMAT', 'ENV_RST_BlueSky_CLR')):
            mref = self.dst.find_export(mat_nm, 'Material')
            tref = self.dst.find_export(tex_nm, 'Texture2D')
            if mref and tref:
                orig_e = self.dst.exports[mref - 1]
                data = bytearray(orig_e.data)
                old_b = struct.pack('<i', tref)
                new_b = struct.pack('<i', dst_tex_ref)
                for off in range(0, len(data) - 3, 4):
                    if data[off:off + 4] == old_b:
                        data[off:off + 4] = new_b
                return self.dst.add_export(
                    class_index=orig_e.class_index, super_index=0, outer_index=self.twfc_group_ref,
                    obj_name=f'TWFC_SKY_{src_name}_{src_ref}', archetype_index=orig_e.archetype_index,
                    object_flags=orig_e.object_flags, data=bytes(data),
                )

        if self.donor_unlit_mic_ref:
            return self._clone_unlit_mic(src_name, src_ref, dst_tex_ref, emissive_intensity=0.85)
        return self._get_dark_metal_fallback()

    def _find_texset_pair_in_pkg(self, pkg: UPKPackage, stem: str) -> Optional[Tuple[int, int]]:
        """Match a stripped material stem (e.g. 'crater', 'decoplazafloor') to *_Color_NormX / *_Masks_NormY in pkg."""
        if not stem or len(stem) < 4:
            return None
        by_norm: Dict[str, int] = {}
        cands: List[Tuple[int, str, int]] = []
        for idx, ex in enumerate(pkg.exports):
            if pkg.export_class_name(ex) != 'Texture2D':
                continue
            tn = pkg.names[ex.object_name[0]][0]
            tlow = tn.lower()
            by_norm[tlow] = idx + 1
            if tlow.endswith('_color_normx'):
                base = tlow[:-len('_color_normx')]
                for suf in ('_texset', '_txtset', '_clr', '_dif', '_d'):
                    if base.endswith(suf):
                        base = base[:-len(suf)]
                score = 0
                if base == stem or base == f'env_{stem}' or base == f'prop_{stem}':
                    score = 100
                elif stem in base or base in stem:
                    score = 50 - abs(len(base) - len(stem))
                if score > 0:
                    cands.append((score, tn.lower(), idx + 1))
        if not cands:
            return None
        cands.sort(key=lambda x: x[0], reverse=True)
        _, c_low, c_ref = cands[0]
        m_low = c_low[:-len('_color_normx')] + '_masks_normy'
        m_ref = by_norm.get(m_low, 0)
        return (c_ref, m_ref)

    def _resolve_external_texset_mat(self, mat_name: str, src_ref: int, outer_name: Optional[str]) -> Optional[int]:
        """Resolve an imported or parent-inherited material via self.src or TWFC external _p.xxx TextureSet pair."""
        if not (self.donor_brdf_mic_ref and self.donor_ts_ref):
            return None
        stem = mat_name.lower()
        for tok in ('_matinst_bat', '_matinst', '_matist', '_mat_inst', '_mat', '_inst', '_noemiss', '_noglow', '_bat', '_cool', '_warm', '_off', '_lowspec'):
            stem = stem.replace(tok, '')
        stem = stem.strip('_')
        if stem.endswith('_clr'):
            stem = stem[:-4]

        # 1. Try matching TextureSet pair directly inside self.src
        pair = self._find_texset_pair_in_pkg(self.src, stem)
        if pair:
            c_dst = self.convert_texture2d(pair[0])
            m_dst = self.convert_texture2d(pair[1]) if pair[1] > 0 else None
            if c_dst:
                return self._clone_brdf_mic(mat_name, src_ref, c_dst, m_dst)

        # 2. Try loading the external TWFC _p.xxx package owning the material import
        if outer_name:
            ostem = outer_name.lower()
            pkg_path = self.tfc.xxx_files.get(ostem)
            if pkg_path:
                ext_pkgs = getattr(self, '_ext_pkg_cache', None)
                if ext_pkgs is None:
                    ext_pkgs = {}
                    self._ext_pkg_cache = ext_pkgs
                ext_caches = getattr(self, '_ext_tex_caches', None)
                if ext_caches is None:
                    ext_caches = {}
                    self._ext_tex_caches = ext_caches
                if ostem not in ext_pkgs:
                    ext_pkgs[ostem] = UPKPackage.load(pkg_path)
                    ext_caches[ostem] = {}
                ext_pkg = ext_pkgs[ostem]
                pair = self._find_texset_pair_in_pkg(ext_pkg, stem)
                if pair:
                    saved_src, saved_dir, saved_cache = self.src, self.src_dir, self.tex_cache
                    try:
                        self.src = ext_pkg
                        self.src_dir = os.path.dirname(pkg_path)
                        self.tex_cache = ext_caches[ostem]
                        c_dst = self.convert_texture2d(pair[0])
                        m_dst = self.convert_texture2d(pair[1]) if pair[1] > 0 else None
                    finally:
                        self.src, self.src_dir, self.tex_cache = saved_src, saved_dir, saved_cache
                    if c_dst:
                        return self._clone_brdf_mic(mat_name, src_ref, c_dst, m_dst)
        return None

    def convert_material(self, src_ref: int) -> int:
        if src_ref in self.mat_cache:
            return self.mat_cache[src_ref]
        if src_ref == 0:
            return self._get_dark_metal_fallback()
        if src_ref < 0:
            imp_name = self.src.obj_name(src_ref)
            imp_low = imp_name.lower()
            if imp_name == 'DefaultMaterial' or any(
                k in imp_low for k in ('smoke', 'fog', 'steam', 'spark', 'forcefield', 'hidistort', 'distort', 'refractive_glass', 'blastburn', 'stain_', 'stains_', 'decal_crater', 'deathdecal', 'decaldefault', 'metaldecal', 'groundblobs')
            ):
                self.hidden_mats.add(src_ref)
                self.mat_cache[src_ref] = self._get_dark_metal_fallback()
                return self.mat_cache[src_ref]
            if 'darkenergoncrystal' in imp_low and self.donor_unlit_mic_ref:
                is_dark = 'crystaldark' in imp_low
                rgb = (115, 30, 165) if is_dark else (230, 64, 255)
                de_tex = self._create_dxt1_tex_from_mip0(f'TWFC_TDE_IMP_{1000000 - src_ref}', [rgb] * 64, 8, 8)
                new_mic = self._clone_unlit_mic(imp_name, 1000000 - src_ref, de_tex, emissive_intensity=(0.85 if is_dark else 1.45))
                self.mat_cache[src_ref] = new_mic
                self.stat_mat_tpv += 1
                return new_mic
            if any(k in imp_low for k in ('lightvolume', 'lightrays', 'glowsphere', 'lightflare')) and self.donor_glow_mic_ref:
                new_mic = self._clone_fx_mic(imp_name, 1000000 - src_ref, self.donor_glow_mic_ref, None, 0.35)
                self.mat_cache[src_ref] = new_mic
                self.stat_mat_tpv += 1
                return new_mic
            outer = root_outer_pkg_name(self.src, src_ref)
            ext_mic = self._resolve_external_texset_mat(imp_name, 1000000 - src_ref, outer)
            if ext_mic:
                self.mat_cache[src_ref] = ext_mic
                self.stat_mat_ts += 1
                return ext_mic
            self.stat_mat_fallback += 1
            self.mat_cache[src_ref] = self._get_dark_metal_fallback()
            return self.mat_cache[src_ref]

        src_name = self.src.names[self.src.exports[src_ref - 1].object_name[0]][0]
        low = src_name.lower()
        bm = self._get_blend_mode(src_ref)
        is_trans = bm in ('BLEND_Translucent', 'BLEND_Additive', 'BLEND_Modulate')
        twfc_vecs, twfc_scalars, twfc_parents = self._extract_twfc_mic_params(src_ref)
        parents_low = ' '.join(twfc_parents).lower()

        # Glass / Window / Skylight materials -> subtle translucent cyan-blue additive sheen (check BEFORE hidden_mats so IAC_Glass2_* with ENV_ForceField parent is never blacked out!)
        if any(
            k in low for k in ('wall_glass', 'glassfloor', 'iac_glass', 'glass_mat', 'windowglass', 'refractive_glass', 'podglasslight', 'engergonglass', 'energonglass')
        ):
            if self.donor_unlit_mic_ref:
                glass_tex = self._create_dxt1_tex_from_mip0(f'TWFC_TGlass_{src_ref}', [(115, 184, 255)] * 64, 8, 8)
                new_mic = self._clone_unlit_mic(src_name, src_ref, glass_tex, emissive_intensity=0.14)
                self.mat_cache[src_ref] = new_mic
                self.stat_mat_tpv += 1
                return new_mic
            self.hidden_mats.add(src_ref)

        # Never map broken procedural distortion/modulate/stain/decal cards or DefaultMaterial to opaque/white geometry
        if src_name == 'DefaultMaterial' or bm == 'BLEND_Modulate' or any(
            k in low or k in parents_low for k in (
                'steam_mat', 'forcefield', 'hidistort', 'fully_transparent',
                'energyfence', 'cboard', 'groundblobs', 'stain_', 'stains_',
                'deathdecal', 'decaldefault', 'metaldecal', 'decal_crater',
                'rustpatch', 'distortion_cloud', 'scorch', 'lensflare',
                'transparency_mat', 'bcksillouhettesmoke',
            )
        ):
            self.hidden_mats.add(src_ref)

        # Special WFC custom shaders: DarkEnergonCrystal, Blackout_MAT, EnergonTank_01_Panning
        if 'blackout_mat' in low and src_ref not in self.hidden_mats and self.donor_brdf_mic_ref and self.donor_ts_ref:
            blk_tex = self._create_solid_dxt1_texture(src_name, src_ref, (0.01, 0.01, 0.01))
            new_mic = self._clone_brdf_mic(src_name, src_ref, blk_tex, None)
            self.mat_cache[src_ref] = new_mic
            self.stat_mat_tpv += 1
            return new_mic
        if 'energontank_01_panning' in low and src_ref not in self.hidden_mats and self.donor_unlit_mic_ref:
            red_tex = self._create_dxt1_tex_from_mip0(f'TWFC_TEnergonRed_{src_ref}', [(245, 22, 22)] * 64, 8, 8)
            new_mic = self._clone_unlit_mic(src_name, src_ref, red_tex, emissive_intensity=1.5)
            self.mat_cache[src_ref] = new_mic
            self.stat_mat_tpv += 1
            return new_mic
        if ('darkenergoncrystal' in low or 'darkenergoncrystal' in parents_low) and src_ref not in self.hidden_mats and self.donor_unlit_mic_ref:
            c_src = self._extract_twfc_diffuse_tex(src_ref)
            c_dst = self.convert_texture2d(c_src) if c_src else None
            is_dark = 'crystaldark' in low
            tint_rgb = (0.45, 0.12, 0.65) if is_dark else (0.90, 0.25, 1.0)
            em_int = 0.85 if is_dark else 1.45
            if c_dst:
                # Tint Ice_crystals_CLR with glowing purple-pink Dark Energon!
                c_exp = self.dst.exports[c_dst - 1]
                p_c, pr_c = parse_props(self.dst, c_exp.data, 4)
                pd_c = props_to_dict(pr_c)
                sx_c = struct.unpack_from('<i', pd_c['SizeX'][3], 0)[0]
                sy_c = struct.unpack_from('<i', pd_c['SizeY'][3], 0)[0]
                mc_c = struct.unpack_from('<I', c_exp.data, p_c)[0]
                if mc_c > 0:
                    _, _, sz0, _, _ = struct.unpack_from('<IiiiI', c_exp.data, p_c + 4)
                    raw0 = c_exp.data[p_c + 24:p_c + 24 + sz0]
                    # Decode DXT1 and tint purple-magenta with bright pink crystal highlights
                    import numpy as _np
                    arr = decode_dxt1_np(raw0, sx_c, sy_c)
                    lum = arr.mean(axis=-1, keepdims=True)
                    col = _np.empty_like(arr)
                    col[..., 0] = _np.clip(lum[..., 0] * tint_rgb[0] + (lum[..., 0] ** 2) * 0.45, 0.0, 1.0)
                    col[..., 1] = _np.clip(lum[..., 0] * tint_rgb[1] + (lum[..., 0] ** 3) * 0.35, 0.0, 1.0)
                    col[..., 2] = _np.clip(lum[..., 0] * tint_rgb[2] + (lum[..., 0] ** 2) * 0.25, 0.0, 1.0)
                    tinted_ref = create_dxt1_tex_np(self.dst, self.cls_tex2d, self.twfc_group_ref, f'TWFC_TDE_{src_ref}', col)
                    new_mic = self._clone_unlit_mic(src_name, src_ref, tinted_ref, emissive_intensity=em_int)
                    self.mat_cache[src_ref] = new_mic
                    self.stat_mat_tpv += 1
                    return new_mic
            fallback_de = self._create_dxt1_tex_from_mip0(f'TWFC_TDE_{src_ref}', [(int(tint_rgb[0]*255), int(tint_rgb[1]*255), int(tint_rgb[2]*255))] * 64, 8, 8)
            new_mic = self._clone_unlit_mic(src_name, src_ref, fallback_de, emissive_intensity=em_int)
            self.mat_cache[src_ref] = new_mic
            self.stat_mat_tpv += 1
            return new_mic

        # Native TFOC MonitorScreen shader
        if ('monitorscreen' in parents_low or 'monitorscreen' in low) and self.donor_monitor_mic_ref and src_ref not in self.hidden_mats:
            tint = self._extract_mat_tint_rgb(src_ref)
            new_mic = self._clone_fx_mic(src_name, src_ref, self.donor_monitor_mic_ref, tint, None)
            self.mat_cache[src_ref] = new_mic
            self.stat_mat_tpv += 1
            return new_mic

        # Native TFOC FogSheet / Smoke FX shaders (hide if donor lacks them so no opaque cards appear)
        if any(k in low or k in parents_low for k in ('fogsheet', 'fogvolume')):
            if self.donor_fogsheet_mic_ref and src_ref not in self.hidden_mats:
                tint = self._extract_mat_tint_rgb(src_ref)
                new_mic = self._clone_fx_mic(src_name, src_ref, self.donor_fogsheet_mic_ref, tint, None)
                self.mat_cache[src_ref] = new_mic
                self.stat_mat_tpv += 1
                return new_mic
            self.hidden_mats.add(src_ref)
        elif any(k in low or k in parents_low for k in ('smokecool', 'brightsmoke', 'coolsmoke')):
            if self.donor_smoke_mic_ref and src_ref not in self.hidden_mats:
                tint = self._extract_mat_tint_rgb(src_ref)
                new_mic = self._clone_fx_mic(src_name, src_ref, self.donor_smoke_mic_ref, tint, 2.0)
                self.mat_cache[src_ref] = new_mic
                self.stat_mat_tpv += 1
                return new_mic
            self.hidden_mats.add(src_ref)

        ts_pair = self._extract_twfc_textureset(src_ref)
        if ts_pair and self.donor_brdf_mic_ref and self.donor_ts_ref:
            c_dst = self.convert_texture2d(ts_pair[0])
            m_dst = self.convert_texture2d(ts_pair[1]) if ts_pair[1] > 0 else None
            if c_dst:
                use_donor = self.donor_brdf_mic_ref
                use_tail_offs = None
                if bm == 'BLEND_Masked' and self.donor_masked_mic_ref:
                    use_donor = self.donor_masked_mic_ref
                    use_tail_offs = self.donor_masked_tail_ts_offs
                elif 'env_core_base_shader' in parents_low and self.donor_core_mic_ref:
                    use_donor = self.donor_core_mic_ref
                new_mic = self._clone_brdf_mic(src_name, src_ref, c_dst, m_dst, donor_ref=use_donor, tail_ts_offs=use_tail_offs)
                self.mat_cache[src_ref] = new_mic
                self.stat_mat_ts += 1
                return new_mic

        # Resolve imported external TextureSet (ts_ref < 0, e.g. ENV_Crater_CLR_TEXSET in ENV_IAC_Ground_p)
        if src_ref not in self.hidden_mats and self.donor_brdf_mic_ref and self.donor_ts_ref:
            ext_ts = self._extract_twfc_textureset_ext(src_ref)
            if not ext_ts and src_name == 'Crater_EdgeGlow_MAT':
                ext_ts = ('ENV_Crater_CLR_TEXSET', 'ENV_IAC_Ground_p')
            if ext_ts:
                ext_pair = self._resolve_external_textureset_by_name(ext_ts[0], ext_ts[1])
                if ext_pair:
                    c_dst, m_dst = ext_pair
                    use_donor = self.donor_brdf_mic_ref
                    use_tail_offs = None
                    if bm == 'BLEND_Masked' and self.donor_masked_mic_ref:
                        use_donor = self.donor_masked_mic_ref
                        use_tail_offs = self.donor_masked_tail_ts_offs
                    elif 'env_core_base_shader' in parents_low and self.donor_core_mic_ref:
                        use_donor = self.donor_core_mic_ref
                    new_mic = self._clone_brdf_mic(src_name, src_ref, c_dst, m_dst, donor_ref=use_donor, tail_ts_offs=use_tail_offs)
                    self.mat_cache[src_ref] = new_mic
                    self.stat_mat_ts += 1
                    return new_mic

        tex_src_ref = self._extract_twfc_diffuse_tex(src_ref)
        tex_dst_ref = self.convert_texture2d(tex_src_ref) if tex_src_ref else None

        # If this local child MIC inherits its TextureSet from an imported parent (e.g. Crater_off_MATINST -> Crater_MATINST),
        # resolve the external TextureSet before falling back to solid flat color!
        if not tex_dst_ref and src_ref not in self.hidden_mats:
            try:
                en = '>' if self.src.big_endian else '<'
                _, mprops = parse_props(self.src, self.src.exports[src_ref - 1].data, find_props_start(self.src, self.src.exports[src_ref - 1].data))
                mpd = props_to_dict(mprops)
                pref = struct.unpack_from(en + 'i', mpd['Parent'][3], 0)[0] if 'Parent' in mpd else 0
            except Exception:
                pref = 0
            if pref < 0:
                p_outer = root_outer_pkg_name(self.src, pref)
                ext_mic = self._resolve_external_texset_mat(src_name, src_ref, p_outer)
                if not ext_mic:
                    ext_mic = self._resolve_external_texset_mat(self.src.obj_name(pref), src_ref, p_outer)
                if ext_mic:
                    self.mat_cache[src_ref] = ext_mic
                    self.stat_mat_ts += 1
                    return ext_mic

        is_glow_fx = any(k in low or k in parents_low for k in ('lightvolume', 'lightray', 'lightbeam', 'glowsphere', 'lightflare', 'pinlight'))
        if not tex_dst_ref and src_ref not in self.hidden_mats and is_glow_fx and self.donor_glow_mic_ref:
            tint = self._extract_mat_tint_rgb(src_ref)
            new_mic = self._clone_fx_mic(src_name, src_ref, self.donor_glow_mic_ref, tint, 0.35)
            self.mat_cache[src_ref] = new_mic
            self.stat_mat_tpv += 1
            return new_mic

        is_emiss_name = ('emiss' in low and 'noemiss' not in low and 'no_emiss' not in low)
        if not tex_dst_ref and src_ref not in self.hidden_mats:
            if is_trans or any(k in low for k in ('glass', 'smoke', 'fog', 'distort', 'forcefield')):
                self.hidden_mats.add(src_ref)
            else:
                solid_rgb = self._extract_mat_tint_rgb(src_ref)
                if solid_rgb is not None:
                    tex_dst_ref = self._create_solid_dxt1_texture(src_name, src_ref, solid_rgb)
        if tex_dst_ref and src_ref not in self.hidden_mats:
            is_sky = ('skydome' in parents_low) or any(
                k in low for k in ('spacedome', 'skydome', 'iacon_nebula', 'sky_dome', 'starfield', 'newsky', 'kon_newsky', 'nebula_d_mat', 'sky_mat')
            )
            is_unlit = is_trans or is_emiss_name or is_glow_fx or ('prop_vendingmachine_' in low) or any(
                k in low for k in ('cloud', 'sign', 'logo', 'holo', 'hallogram', 'glow', 'beam', 'screen', 'monitor', 'fence', 'circuit', 'waterfall', 'river', 'nebulae_')
            )
            if is_sky:
                new_mic = self._clone_skybox_mat(src_name, src_ref, tex_dst_ref)
            elif is_unlit and self.donor_unlit_mic_ref:
                tex_dst_ref = self._prepare_unlit_texture(src_ref, src_name, tex_dst_ref)
                em_int = 0.65 if is_glow_fx else 1.0
                new_mic = self._clone_unlit_mic(src_name, src_ref, tex_dst_ref, emissive_intensity=em_int)
            elif self.donor_brdf_mic_ref and self.donor_ts_ref:
                new_mic = self._clone_brdf_mic(src_name, src_ref, tex_dst_ref, None)
            else:
                new_mic = self._get_dark_metal_fallback()
            self.mat_cache[src_ref] = new_mic
            self.stat_mat_tpv += 1
            return new_mic

        if is_trans:
            self.hidden_mats.add(src_ref)
        self.stat_mat_fallback += 1
        self.mat_cache[src_ref] = self._get_dark_metal_fallback()
        return self.mat_cache[src_ref]

    # ------------------------------------------------------------------
    # RB_BodySetup Converter & Generator
    # ------------------------------------------------------------------
    def convert_body_setup(self, src_bs_ref: int, outer_sm_ref: int) -> Optional[int]:
        if src_bs_ref <= 0 or self.cls_bs is None:
            return None
        if src_bs_ref in self.bs_cache:
            return self.bs_cache[src_bs_ref]
        src_exp = self.src.exports[src_bs_ref - 1]
        if self.src.export_class_name(src_exp) != 'RB_BodySetup':
            return None
        try:
            _, props = parse_props(self.src, src_exp.data, find_props_start(self.src, src_exp.data))
            pd = props_to_dict(props)
            if 'AggGeom' not in pd:
                return None
            agg_le = _remap_agg_geom_raw(self.src, self.dst, pd['AggGeom'][3])
            buf = bytearray(struct.pack('<i', 0))
            buf.extend(write_prop_struct(self.dst, 'AggGeom', 'KAggregateGeom', agg_le))
            buf.extend(write_prop_none(self.dst))
            buf.extend(struct.pack('<I', 0))
            dst_ref = self.dst.add_export(
                class_index=self.cls_bs,
                super_index=0,
                outer_index=outer_sm_ref,
                obj_name=f'TWFC_BS_{src_bs_ref}',
                archetype_index=self.arch_bs,
                object_flags=0x000F000400000000,
                data=bytes(buf),
            )
            self.bs_cache[src_bs_ref] = dst_ref
            self.stat_bs_converted += 1
            return dst_ref
        except Exception:
            return None

    def build_box_body_setup(self, name: str, outer_sm_ref: int, boxes: List[Tuple[Tuple[float, ...], float, float, float]]) -> Optional[int]:
        """Build a TFOC RB_BodySetup with AggGeom.BoxElems (list of (mat16, sx, sy, sz))."""
        if not boxes or self.cls_bs is None:
            return None
        arr = bytearray(struct.pack('<I', len(boxes)))
        for mat16, sx, sy, sz in boxes:
            arr.extend(_make_box_elem_props(self.dst, mat16, sx, sy, sz))
        agg = bytearray()
        agg.extend(write_prop_array(self.dst, 'BoxElems', bytes(arr)))
        agg.extend(write_prop_none(self.dst))

        buf = bytearray(struct.pack('<i', 0))
        buf.extend(write_prop_struct(self.dst, 'AggGeom', 'KAggregateGeom', bytes(agg)))
        buf.extend(write_prop_none(self.dst))
        buf.extend(struct.pack('<I', 0))
        self.stat_bs_generated += 1
        return self.dst.add_export(
            class_index=self.cls_bs,
            super_index=0,
            outer_index=outer_sm_ref,
            obj_name=name,
            archetype_index=self.arch_bs,
            object_flags=0x000F000400000000,
            data=bytes(buf),
        )

    # ------------------------------------------------------------------
    # StaticMesh Converter (TWFC -> TFOC with RB_BodySetup!)
    # ------------------------------------------------------------------
    def convert_static_mesh(self, src_ref: int) -> Optional[int]:
        if src_ref <= 0:
            return None
        if src_ref in self.sm_cache:
            return self.sm_cache[src_ref]
        if self.cls_sm is None:
            return None

        src_exp = self.src.exports[src_ref - 1]
        if self.src.export_class_name(src_exp) != 'StaticMesh':
            return None

        be = self.src.big_endian
        en = '>' if be else '<'
        d = src_exp.data
        src_name = self.src.names[src_exp.object_name[0]][0]

        p, props = parse_props(self.src, d, 4)
        pd = props_to_dict(props)

        node_es, node_cnt = struct.unpack_from(en + '2I', d, p)
        p += 8
        if node_es != 32:
            return None
        if be:
            nodes_le = bytearray()
            for _ in range(node_cnt):
                vals = struct.unpack_from('>6f2I', d, p)
                p += 32
                nodes_le.extend(struct.pack('<6f2I', *vals))
            nodes_raw = bytes(nodes_le)
        else:
            nodes_raw = d[p:p + node_cnt * 32]
            p += node_cnt * 32

        tri_es, tri_cnt = struct.unpack_from(en + '2I', d, p)
        p += 8
        if tri_es != 8:
            return None
        if be:
            tris_le = bytearray()
            for _ in range(tri_cnt):
                vals = struct.unpack_from('>4H', d, p)
                p += 8
                tris_le.extend(struct.pack('<4H', *vals))
            tris_raw = bytes(tris_le)
        else:
            tris_raw = d[p:p + tri_cnt * 8]
            p += tri_cnt * 8

        lod_cnt = struct.unpack_from(en + 'I', d, p)[0]
        p += 4
        if lod_cnt < 1:
            return None

        rt_flags, rt_ec, rt_sz, rt_off, rt_ex = struct.unpack_from(en + 'IiiiI', d, p)
        p += 20
        if not (rt_flags & 0x20) and not (rt_flags & 0x01) and rt_sz > 0:
            p += rt_sz

        elem_cnt = struct.unpack_from(en + 'I', d, p)[0]
        p += 4
        elements = []
        any_col = False
        src_mat_refs = []
        for _ in range(elem_cnt):
            mat_ref, en_col, old_col, shd, first_idx, num_tris, min_v, max_v, mat_idx, frag_cnt = struct.unpack_from(en + 'i8Ii', d, p)
            p += 40
            frags = []
            for _ in range(frag_cnt):
                bi, np_ = struct.unpack_from(en + '2i', d, p)
                p += 8
                frags.append((bi, np_))
            if en_col or old_col:
                any_col = True
            src_mat_refs.append(mat_ref)
            dst_mat = self.convert_material(mat_ref)
            elements.append((dst_mat, en_col, old_col, shd, first_idx, num_tris, min_v, max_v, mat_idx, frags))
        if src_mat_refs and all(r != 0 and r in self.hidden_mats for r in src_mat_refs):
            self.hidden_meshes.add(src_ref)

        pos_stride, pos_num = struct.unpack_from(en + '2I', d, p)
        p += 8
        pos_es, pos_cnt = struct.unpack_from(en + '2I', d, p)
        p += 8
        if be:
            pos_le = bytearray()
            for _ in range(pos_cnt):
                x, y, z = struct.unpack_from('>3f', d, p)
                p += 12
                pos_le.extend(struct.pack('<3f', x, y, z))
            pos_raw = bytes(pos_le)
        else:
            pos_raw = d[p:p + pos_cnt * pos_es]
            p += pos_cnt * pos_es

        num_uvs, vb_stride, vb_num, full_uv = struct.unpack_from(en + '4I', d, p)
        p += 16
        vb_es, vb_cnt = struct.unpack_from(en + '2I', d, p)
        p += 8
        vb_raw_src = d[p:p + vb_cnt * vb_es]
        p += vb_cnt * vb_es

        uv_bytes = num_uvs * (8 if full_uv else 4)
        expected_tfoc_stride = 8 + uv_bytes
        has_embedded_color = (vb_stride == expected_tfoc_stride + 4)

        vb_le = bytearray()
        for vi in range(vb_cnt):
            off = vi * vb_stride
            tx = vb_raw_src[off:off + 4]
            tz = vb_raw_src[off + 4:off + 8]
            if be:
                tx = tx[::-1]
                tz = tz[::-1]
            vb_le.extend(tx)
            vb_le.extend(tz)
            uv_off = off + (12 if has_embedded_color else 8)
            if full_uv:
                for u in range(num_uvs * 2):
                    val = struct.unpack_from(en + 'f', vb_raw_src, uv_off + u * 4)[0]
                    vb_le.extend(struct.pack('<f', val))
            else:
                for u in range(num_uvs * 2):
                    val = struct.unpack_from(en + 'H', vb_raw_src, uv_off + u * 2)[0]
                    vb_le.extend(struct.pack('<H', val))

        cv_stride, cv_num = struct.unpack_from(en + '2I', d, p)
        p += 8
        if cv_num > 0:
            ces, ccnt = struct.unpack_from(en + '2I', d, p)
            p += 8 + ces * ccnt
        ex_stride, ex_num = struct.unpack_from(en + '2I', d, p)
        p += 8
        ees, ecnt = struct.unpack_from(en + '2I', d, p)
        p += 8 + ees * ecnt

        lod_num_verts = struct.unpack_from(en + 'I', d, p)[0]
        p += 4

        ib_es, ib_cnt = struct.unpack_from(en + '2I', d, p)
        p += 8
        if be:
            ib_le = bytearray()
            fmt_ch = 'H' if ib_es == 2 else 'I'
            for _ in range(ib_cnt):
                v = struct.unpack_from('>' + fmt_ch, d, p)[0]
                p += ib_es
                ib_le.extend(struct.pack('<' + fmt_ch, v))
            ib_raw = bytes(ib_le)
        else:
            ib_raw = d[p:p + ib_cnt * ib_es]
            p += ib_cnt * ib_es

        min_x = min_y = min_z = 1e30
        max_x = max_y = max_z = -1e30
        for vi in range(pos_cnt):
            x, y, z = struct.unpack_from('<3f', pos_raw, vi * 12)
            if x < min_x: min_x = x
            if y < min_y: min_y = y
            if z < min_z: min_z = z
            if x > max_x: max_x = x
            if y > max_y: max_y = y
            if z > max_z: max_z = z
        if pos_cnt == 0:
            ox = oy = oz = ex_ = ey_ = ez_ = rad = 0.0
        else:
            ox = (min_x + max_x) * 0.5
            oy = (min_y + max_y) * 0.5
            oz = (min_z + max_z) * 0.5
            ex_ = (max_x - min_x) * 0.5
            ey_ = (max_y - min_y) * 0.5
            ez_ = (max_z - min_z) * 0.5
            rad = math.sqrt(ex_ * ex_ + ey_ * ey_ + ez_ * ez_)

        dst_ref = self.dst.add_export(
            class_index=self.cls_sm,
            super_index=0,
            outer_index=self.twfc_group_ref,
            obj_name=f'TWFC_SM_{src_name}_{src_ref}',
            object_flags=0x000F000400000000,
            data=b'',
        )

        dst_bs_ref = None
        if 'BodySetup' in pd:
            src_bs_ref = struct.unpack_from(en + 'i', pd['BodySetup'][3], 0)[0]
            if src_bs_ref > 0:
                dst_bs_ref = self.convert_body_setup(src_bs_ref, dst_ref)
        elif any_col and pos_cnt >= 3 and 16.0 < rad < 20000.0 and 'sky' not in src_name.lower() and 'fog' not in src_name.lower():
            mat16 = (
                1.0, 0.0, 0.0, 0.0,
                0.0, 1.0, 0.0, 0.0,
                0.0, 0.0, 1.0, 0.0,
                ox,  oy,  oz,  1.0,
            )
            dst_bs_ref = self.build_box_body_setup(f'TWFC_GenBS_{src_ref}', dst_ref, [(mat16, max(ex_ * 2.0, 8.0), max(ey_ * 2.0, 8.0), max(ez_ * 2.0, 8.0))])

        guid = hashlib.md5(f'TWFC_SM_{src_name}_{src_ref}'.encode()).digest()
        out = bytearray()
        out.extend(struct.pack('<i', 0))
        if dst_bs_ref:
            out.extend(write_prop_obj(self.dst, 'BodySetup', dst_bs_ref))
        bounds_sub = bytearray()
        bounds_sub.extend(write_prop_struct(self.dst, 'Origin', 'Vector', struct.pack('<3f', ox, oy, oz)))
        bounds_sub.extend(write_prop_struct(self.dst, 'BoxExtent', 'Vector', struct.pack('<3f', ex_, ey_, ez_)))
        bounds_sub.extend(write_prop_float(self.dst, 'SphereRadius', rad))
        bounds_sub.extend(write_prop_none(self.dst))
        out.extend(write_prop_struct(self.dst, 'Bounds', 'BoxSphereBounds', bytes(bounds_sub)))
        lm_ci = struct.unpack_from(en + 'i', pd['LightMapCoordinateIndex'][3], 0)[0] if 'LightMapCoordinateIndex' in pd else (1 if num_uvs >= 2 else 0)
        if 0 <= lm_ci < num_uvs:
            out.extend(write_prop_int(self.dst, 'LightMapCoordinateIndex', lm_ci))
        out.extend(write_prop_int(self.dst, 'InternalVersion', 19))
        out.extend(write_prop_struct(self.dst, 'LightingGuid', 'Guid', guid))
        out.extend(write_prop_none(self.dst))

        out.extend(struct.pack('<2I', 32, node_cnt))
        out.extend(nodes_raw)
        out.extend(struct.pack('<2I', 8, tri_cnt))
        out.extend(tris_raw)

        out.extend(struct.pack('<I', 1))
        out.extend(struct.pack('<IiiiI', 0, 0, 0, 0, 0))
        out.extend(struct.pack('<I', len(elements)))
        for dst_mat, en_col, old_col, shd, first_idx, num_tris, min_v, max_v, mat_idx, frags in elements:
            out.extend(struct.pack('<i8Ii', dst_mat, en_col, old_col, shd, first_idx, num_tris, min_v, max_v, mat_idx, len(frags)))
            for bi, np_ in frags:
                out.extend(struct.pack('<2i', bi, np_))
        out.extend(struct.pack('<4I', 12, pos_cnt, 12, pos_cnt))
        out.extend(pos_raw)
        out.extend(struct.pack('<6I', num_uvs, expected_tfoc_stride, vb_cnt, full_uv, expected_tfoc_stride, vb_cnt))
        out.extend(vb_le)
        out.extend(struct.pack('<4I', 0, 0, 4, 0))
        out.extend(struct.pack('<I', lod_num_verts))
        out.extend(struct.pack('<2I', ib_es, ib_cnt))
        out.extend(ib_raw)
        out.extend(struct.pack('<4I', 2, 0, 0, 0))
        out.extend(struct.pack('<2I4f', 1, 0, ox, oy, oz, rad))
        out.extend(guid)

        self.dst.exports[dst_ref - 1].data = bytes(out)
        self.sm_cache[src_ref] = dst_ref
        return dst_ref

    # ------------------------------------------------------------------
    # Raw Triangle Soup -> TFOC StaticMesh + kDOPTree + RB_BodySetup
    # ------------------------------------------------------------------
    def build_static_mesh_from_tris(
        self,
        name: str,
        verts: List[Tuple[float, float, float]],
        normals: List[Tuple[float, float, float]],
        uvs: List[Tuple[float, float]],
        tris: List[Tuple[int, int, int]],
        mat_ref: int,
        box_elems: Optional[List[Tuple[Tuple[float, ...], float, float, float]]] = None,
        uvs2: Optional[List[Tuple[float, float]]] = None,
    ) -> Optional[int]:
        if not verts or not tris or self.cls_sm is None:
            return None
        if not name.startswith('TWFC_BLK'):
            fixed_tris: List[Tuple[int, int, int]] = []
            for a_, b_, c_ in tris:
                va, vb, vc = verts[a_], verts[b_], verts[c_]
                cx = (vb[1] - va[1]) * (vc[2] - va[2]) - (vb[2] - va[2]) * (vc[1] - va[1])
                cy = (vb[2] - va[2]) * (vc[0] - va[0]) - (vb[0] - va[0]) * (vc[2] - va[2])
                cz = (vb[0] - va[0]) * (vc[1] - va[1]) - (vb[1] - va[1]) * (vc[0] - va[0])
                na = normals[a_]
                if cx * na[0] + cy * na[1] + cz * na[2] > 0.0:
                    fixed_tris.append((a_, c_, b_))
                else:
                    fixed_tris.append((a_, b_, c_))
            tris = fixed_tris
        nv = len(verts)
        nt = len(tris)
        min_x = min(v[0] for v in verts); max_x = max(v[0] for v in verts)
        min_y = min(v[1] for v in verts); max_y = max(v[1] for v in verts)
        min_z = min(v[2] for v in verts); max_z = max(v[2] for v in verts)
        ox = (min_x + max_x) * 0.5; oy = (min_y + max_y) * 0.5; oz = (min_z + max_z) * 0.5
        ex_ = (max_x - min_x) * 0.5; ey_ = (max_y - min_y) * 0.5; ez_ = (max_z - min_z) * 0.5
        rad = math.sqrt(ex_ * ex_ + ey_ * ey_ + ez_ * ez_)

        dst_ref = self.dst.add_export(
            class_index=self.cls_sm,
            super_index=0,
            outer_index=self.twfc_group_ref,
            obj_name=name,
            object_flags=0x000F000400000000,
            data=b'',
        )

        dst_bs_ref = self.build_box_body_setup(f'{name}_BS', dst_ref, box_elems) if box_elems else None

        guid = hashlib.md5(f'TWFC_RAW_{name}'.encode()).digest()
        out = bytearray()
        out.extend(struct.pack('<i', 0))
        if dst_bs_ref:
            out.extend(write_prop_obj(self.dst, 'BodySetup', dst_bs_ref))
        bounds_sub = bytearray()
        bounds_sub.extend(write_prop_struct(self.dst, 'Origin', 'Vector', struct.pack('<3f', ox, oy, oz)))
        bounds_sub.extend(write_prop_struct(self.dst, 'BoxExtent', 'Vector', struct.pack('<3f', ex_, ey_, ez_)))
        bounds_sub.extend(write_prop_float(self.dst, 'SphereRadius', rad))
        bounds_sub.extend(write_prop_none(self.dst))
        out.extend(write_prop_struct(self.dst, 'Bounds', 'BoxSphereBounds', bytes(bounds_sub)))
        if uvs2 is not None:
            out.extend(write_prop_int(self.dst, 'LightMapCoordinateIndex', 1))
        out.extend(write_prop_int(self.dst, 'InternalVersion', 19))
        out.extend(write_prop_struct(self.dst, 'LightingGuid', 'Guid', guid))
        out.extend(write_prop_none(self.dst))

        out.extend(struct.pack('<2I', 32, 1))
        out.extend(struct.pack('<6f2I', min_x, min_y, min_z, max_x, max_y, max_z, nt, 0))
        out.extend(struct.pack('<2I', 8, nt))
        for i0, i1, i2 in tris:
            out.extend(struct.pack('<4H', i0 & 0xFFFF, i1 & 0xFFFF, i2 & 0xFFFF, 0))

        out.extend(struct.pack('<I', 1))
        out.extend(struct.pack('<IiiiI', 0, 0, 0, 0, 0))
        out.extend(struct.pack('<I', 1))
        out.extend(struct.pack('<i8Ii2i', mat_ref, 1, 1, 1, 0, nt, 0, nv - 1, 0, 1, 0, nt))
        out.extend(struct.pack('<4I', 12, nv, 12, nv))
        for x, y, z in verts:
            out.extend(struct.pack('<3f', x, y, z))
        if uvs2 is not None:
            out.extend(struct.pack('<6I', 2, 24, nv, 1, 24, nv))
            for (nx, ny, nz), (u, v), (u2, v2) in zip(normals, uvs, uvs2):
                up = (1.0, 0.0, 0.0) if abs(nz) > 0.9 else (0.0, 0.0, 1.0)
                tx = _vec_norm(_vec_cross(up, (nx, ny, nz)))
                def pn(c): return max(0, min(255, int(c * 127.5 + 127.5)))
                out.extend(struct.pack('<4B4B4f', pn(tx[0]), pn(tx[1]), pn(tx[2]), 127, pn(nx), pn(ny), pn(nz), 255, u, v, u2, v2))
        else:
            out.extend(struct.pack('<6I', 1, 16, nv, 1, 16, nv))
            for (nx, ny, nz), (u, v) in zip(normals, uvs):
                up = (1.0, 0.0, 0.0) if abs(nz) > 0.9 else (0.0, 0.0, 1.0)
                tx = _vec_norm(_vec_cross(up, (nx, ny, nz)))
                def pn(c): return max(0, min(255, int(c * 127.5 + 127.5)))
                out.extend(struct.pack('<4B4B2f', pn(tx[0]), pn(tx[1]), pn(tx[2]), 127, pn(nx), pn(ny), pn(nz), 255, u, v))
        out.extend(struct.pack('<5I', 0, 0, 4, 0, nv))
        out.extend(struct.pack('<2I', 2, nt * 3))
        for i0, i1, i2 in tris:
            out.extend(struct.pack('<3H', i0 & 0xFFFF, i1 & 0xFFFF, i2 & 0xFFFF))
        out.extend(struct.pack('<4I', 2, 0, 0, 0))
        out.extend(struct.pack('<2I4f', 1, 0, ox, oy, oz, rad))
        out.extend(guid)

        self.dst.exports[dst_ref - 1].data = bytes(out)
        return dst_ref

    # ------------------------------------------------------------------
    # TWFC BSP UModel -> Textured Solid TFOC StaticMeshes (+ RB_BodySetup!)
    # ------------------------------------------------------------------
    def convert_bsp_model(
        self,
        name_prefix: str = 'TWFC_BSP',
        bsp_lm_map: Optional[Dict[int, Tuple[int, int, Tuple[float, float, float, float], Tuple[float, float], Tuple[float, float]]]] = None,
    ) -> List[Tuple[int, bool, Optional[Tuple[int, int, Tuple[float, float, float, float], Tuple[float, float], Tuple[float, float]]]]]:
        """Parse PersistentLevel.Model BSP geometry and emit textured solid StaticMeshes grouped by (material, hidden, lightmap)."""
        pl = self.src.find_export('PersistentLevel', 'Level')
        if pl is None:
            return []
        m_ref = self.src.find_export('Model', 'Model', outer=pl)
        if m_ref is None:
            return []
        d = self.src.exports[m_ref - 1].data
        if len(d) < 200:
            return []
        be = self.src.big_endian
        en = '>' if be else '<'

        try:
            p = 40
            ves, vcnt = struct.unpack_from(en + '2I', d, p); p += 8
            if ves != 12 or vcnt > 500000:
                return []
            vectors = [struct.unpack_from(en + '3f', d, p + i * 12) for i in range(vcnt)]
            p += ves * vcnt

            pes, pcnt = struct.unpack_from(en + '2I', d, p); p += 8
            if pes != 12 or pcnt > 500000:
                return []
            points = [struct.unpack_from(en + '3f', d, p + i * 12) for i in range(pcnt)]
            p += pes * pcnt

            nes, ncnt = struct.unpack_from(en + '2I', d, p); p += 8
            if nes != 64 or ncnt == 0 or ncnt > 500000:
                return []
            nodes_off = p
            p += nes * ncnt

            _polys_ref = struct.unpack_from(en + 'i', d, p)[0]; p += 4
            scnt = struct.unpack_from(en + 'I', d, p)[0]; p += 4
            surfs_off = p
            if scnt > 200000 or surfs_off + scnt * 56 + 8 > len(d):
                return []
            p = surfs_off + scnt * 56

            vert_es, vert_cnt = struct.unpack_from(en + '2I', d, p); p += 8
            if vert_es != 24 or vert_cnt == 0 or p + vert_es * vert_cnt > len(d):
                return []
            verts_off = p
        except Exception:
            return []

        by_mat: Dict[Tuple[int, bool, Any], List[Tuple[List[Tuple[float, float, float]], Tuple[float, float, float], List[Tuple[float, float]], List[Tuple[float, float]], Any]]] = {}
        for ni in range(ncnt):
            no = nodes_off + ni * 64
            i_vert_pool, i_surf = struct.unpack_from(en + '2i', d, no + 16)
            num_verts = d[no + 54]
            if num_verts < 3 or i_surf < 0 or i_surf >= scnt:
                continue
            if i_vert_pool < 0 or i_vert_pool + num_verts > vert_cnt:
                continue
            so = surfs_off + i_surf * 56
            mat_src, poly_flags, p_base, v_norm, v_tex_u, v_tex_v = struct.unpack_from(en + 'iI4i', d, so)
            if poly_flags & 0x04000001:
                continue
            poly_pts = []
            poly_uvs2 = []
            valid = True
            for k in range(num_verts):
                voff = verts_off + (i_vert_pool + k) * 24
                pv = struct.unpack_from(en + 'i', d, voff)[0]
                if pv < 0 or pv >= pcnt:
                    valid = False
                    break
                su, sv = struct.unpack_from(en + '2f', d, voff + 8)
                poly_pts.append(points[pv])
                poly_uvs2.append((su, sv))
            if not valid:
                continue

            norm = vectors[v_norm] if 0 <= v_norm < vcnt else _vec_norm(_vec_cross(_vec_sub(poly_pts[1], poly_pts[0]), _vec_sub(poly_pts[2], poly_pts[0])))
            base_pt = points[p_base] if 0 <= p_base < pcnt else poly_pts[0]
            vec_u = vectors[v_tex_u] if 0 <= v_tex_u < vcnt else (1.0, 0.0, 0.0)
            vec_v = vectors[v_tex_v] if 0 <= v_tex_v < vcnt else (0.0, 1.0, 0.0)

            dst_mat = self.convert_material(mat_src)
            # Only DefaultMaterial / hidden materials / PF_Invisible are hidden; pf==0x0 with real materials must render!
            is_hid_bsp = (mat_src <= 0) or (mat_src in self.hidden_mats)
            lm_info = bsp_lm_map.get(ni) if (bsp_lm_map and not is_hid_bsp) else None
            bkey = (dst_mat, is_hid_bsp, lm_info)
            poly_uvs = []
            for pt in poly_pts:
                rel = _vec_sub(pt, base_pt)
                poly_uvs.append((_vec_dot(rel, vec_u) / 128.0, _vec_dot(rel, vec_v) / 128.0))
            box = _oriented_slab_box_for_poly(poly_pts, norm, thickness=28.0)
            by_mat.setdefault(bkey, []).append((poly_pts, norm, poly_uvs, poly_uvs2, box))

        out_meshes: List[Tuple[int, bool, Any]] = []
        chunk_idx = 0

        def _flush_chunk(c_mat: int, c_hid: bool, c_lm: Any, cv: list, cn: list, cuv: list, cuv2: list, ct: list, cb: list) -> None:
            nonlocal chunk_idx
            if not ct:
                return
            sm_ref = self.build_static_mesh_from_tris(
                f'{name_prefix}_{chunk_idx}',
                cv, cn, cuv, ct,
                c_mat,
                box_elems=cb,
                uvs2=(cuv2 if c_lm is not None else None),
            )
            if sm_ref:
                out_meshes.append((sm_ref, c_hid, c_lm))
                chunk_idx += 1

        for (dst_mat, is_hid_bsp, lm_info), polys in by_mat.items():
            c_verts: List[Tuple[float, float, float]] = []
            c_norms: List[Tuple[float, float, float]] = []
            c_uvs: List[Tuple[float, float]] = []
            c_uvs2: List[Tuple[float, float]] = []
            c_tris: List[Tuple[int, int, int]] = []
            c_boxes = []
            for poly_pts, norm, poly_uvs, poly_uvs2, box in polys:
                if c_tris and (len(c_verts) + len(poly_pts) > 50000 or len(c_boxes) >= 1500):
                    _flush_chunk(dst_mat, is_hid_bsp, lm_info, c_verts, c_norms, c_uvs, c_uvs2, c_tris, c_boxes)
                    c_verts, c_norms, c_uvs, c_uvs2, c_tris, c_boxes = [], [], [], [], [], []
                base_vi = len(c_verts)
                for pt, uv, uv2 in zip(poly_pts, poly_uvs, poly_uvs2):
                    c_verts.append(pt)
                    c_norms.append(norm)
                    c_uvs.append(uv)
                    c_uvs2.append(uv2)
                for k in range(1, len(poly_pts) - 1):
                    c_tris.append((base_vi, base_vi + k, base_vi + k + 1))
                if box:
                    c_boxes.append(box)
            _flush_chunk(dst_mat, is_hid_bsp, lm_info, c_verts, c_norms, c_uvs, c_uvs2, c_tris, c_boxes)
        return out_meshes

    # ------------------------------------------------------------------
    # TWFC BlockingVolume / TnTransformerBlockingVolume -> Hidden Solid StaticMesh
    # ------------------------------------------------------------------
    def convert_blocking_volumes(self, src_pkg: UPKPackage, name_prefix: str = 'TWFC_BLK') -> Optional[int]:
        """Extract all BlockingVolume / TnTransformerBlockingVolume brushes into a hidden collision StaticMesh."""
        be = src_pkg.big_endian
        en = '>' if be else '<'
        pl = src_pkg.find_export('PersistentLevel', 'Level')
        if pl is None:
            return None

        all_verts: List[Tuple[float, float, float]] = []
        all_norms: List[Tuple[float, float, float]] = []
        all_uvs: List[Tuple[float, float]] = []
        all_tris: List[Tuple[int, int, int]] = []
        all_boxes: List[Tuple[Tuple[float, ...], float, float, float]] = []

        for e in src_pkg.exports:
            if e.outer_index != pl:
                continue
            cn = src_pkg.export_class_name(e)
            if cn not in ('BlockingVolume', 'TnTransformerBlockingVolume'):
                continue
            try:
                _, props = parse_props(src_pkg, e.data, find_props_start(src_pkg, e.data))
                pd = props_to_dict(props)
                bref = struct.unpack_from(en + 'i', pd['BRUSH'][3], 0)[0] if 'BRUSH' in pd else (
                    struct.unpack_from(en + 'i', pd['Brush'][3], 0)[0] if 'Brush' in pd else 0
                )
                if bref <= 0:
                    continue
                md = src_pkg.exports[bref - 1].data
                if len(md) < 56:
                    continue
                ox, oy, oz, ex_, ey_, ez_ = struct.unpack_from(en + '6f', md, 12)
                if ex_ < 1.0 and ey_ < 1.0 and ez_ < 1.0:
                    continue
                loc = read_fvec(pd['Location'][3], be) if 'Location' in pd else (0.0, 0.0, 0.0)
                rot = read_frot(pd['Rotation'][3], be) if 'Rotation' in pd else (0, 0, 0)
                ds = struct.unpack_from(en + 'f', pd['DrawScale'][3], 0)[0] if 'DrawScale' in pd else 1.0
                ds3 = read_fvec(pd['DrawScale3D'][3], be) if 'DrawScale3D' in pd else (1.0, 1.0, 1.0)
                sx = abs(ex_ * 2.0 * ds * ds3[0])
                sy = abs(ey_ * 2.0 * ds * ds3[1])
                sz = abs(ez_ * 2.0 * ds * ds3[2])
                if sx < 4.0 or sy < 4.0 or sz < 4.0 or sx > 50000.0 or sy > 50000.0 or sz > 50000.0:
                    continue
                rx, ry, rz = _ue3_rot_matrix(rot[0], rot[1], rot[2])
                lox, loy, loz = ox * ds * ds3[0], oy * ds * ds3[1], oz * ds * ds3[2]
                wx = loc[0] + rx[0] * lox + ry[0] * loy + rz[0] * loz
                wy = loc[1] + rx[1] * lox + ry[1] * loy + rz[1] * loz
                wz = loc[2] + rx[2] * lox + ry[2] * loy + rz[2] * loz
                mat16 = (
                    rx[0], rx[1], rx[2], 0.0,
                    ry[0], ry[1], ry[2], 0.0,
                    rz[0], rz[1], rz[2], 0.0,
                    wx,    wy,    wz,    1.0,
                )
                all_boxes.append((mat16, sx, sy, sz))

                hx, hy, hz = sx * 0.5, sy * 0.5, sz * 0.5
                corners = []
                for dx_ in (-hx, hx):
                    for dy_ in (-hy, hy):
                        for dz_ in (-hz, hz):
                            corners.append((
                                wx + rx[0] * dx_ + ry[0] * dy_ + rz[0] * dz_,
                                wy + rx[1] * dx_ + ry[1] * dy_ + rz[1] * dz_,
                                wz + rx[2] * dx_ + ry[2] * dy_ + rz[2] * dz_,
                            ))
                bi = len(all_verts)
                for c_ in corners:
                    all_verts.append(c_)
                    all_norms.append((0.0, 0.0, 1.0))
                    all_uvs.append((0.0, 0.0))
                cube_tris = [
                    (0, 1, 3), (0, 3, 2), (4, 6, 7), (4, 7, 5),
                    (0, 4, 5), (0, 5, 1), (2, 3, 7), (2, 7, 6),
                    (0, 2, 6), (0, 6, 4), (1, 5, 7), (1, 7, 3),
                ]
                for a_, b_, c_ in cube_tris:
                    all_tris.append((bi + a_, bi + b_, bi + c_))
            except Exception:
                continue

        if not all_boxes:
            return None
        return self.build_static_mesh_from_tris(
            name_prefix,
            all_verts, all_norms, all_uvs, all_tris,
            self.fallback_mat_ref or 0,
            box_elems=all_boxes[:256],
        )


# ---------------------------------------------------------------------------
# Vectorized NumPy DXT1 + TWFC -> TFOC Beast Baked FLightMap2D Converter
# ---------------------------------------------------------------------------
def decode_dxt1_np(data: bytes, w: int, h: int):
    """Fast vectorized NumPy DXT1 decoder -> float32 array [h, w, 3] in [0, 1]."""
    import numpy as np
    bw = max(1, (w + 3) // 4)
    bh = max(1, (h + 3) // 4)
    need = bw * bh * 8
    if len(data) < need:
        data = data + b'\x00' * (need - len(data))
    blk = np.frombuffer(data[:need], dtype='<u2').reshape(bh, bw, 4)
    c0 = blk[:, :, 0].astype(np.uint32)
    c1 = blk[:, :, 1].astype(np.uint32)
    bits = blk[:, :, 2].astype(np.uint32) | (blk[:, :, 3].astype(np.uint32) << 16)

    def _rgb565(c):
        r = ((c >> 11) & 31).astype(np.float32) * (1.0 / 31.0)
        g = ((c >> 5) & 63).astype(np.float32) * (1.0 / 63.0)
        b = (c & 31).astype(np.float32) * (1.0 / 31.0)
        return np.stack([r, g, b], axis=-1)

    p0 = _rgb565(c0)
    p1 = _rgb565(c1)
    gt = (c0 > c1)[..., None]
    p2 = np.where(gt, (2.0 * p0 + p1) / 3.0, 0.5 * (p0 + p1))
    p3 = np.where(gt, (p0 + 2.0 * p1) / 3.0, np.zeros_like(p0))
    pal = np.stack([p0, p1, p2, p3], axis=2)  # [bh, bw, 4, 3]

    # Unpack 16 2-bit indices per block -> [bh, bw, 4, 4]
    shifts = np.arange(0, 32, 2, dtype=np.uint32).reshape(1, 1, 16)
    idx = ((bits[:, :, None] >> shifts) & 3).reshape(bh, bw, 16)
    by_i = np.arange(bh)[:, None, None]
    bx_i = np.arange(bw)[None, :, None]
    px = pal[by_i, bx_i, idx].reshape(bh, bw, 4, 4, 3)
    img = px.transpose(0, 2, 1, 3, 4).reshape(bh * 4, bw * 4, 3)
    return img[:h, :w, :]


def encode_dxt1_np(img) -> bytes:
    """Fast vectorized NumPy DXT1 encoder from float32 [h, w, 3] in [0, 1]."""
    import numpy as np
    h, w, _ = img.shape
    bw = max(1, (w + 3) // 4)
    bh = max(1, (h + 3) // 4)
    ph, pw = bh * 4, bw * 4
    if ph != h or pw != w:
        padded = np.zeros((ph, pw, 3), dtype=np.float32)
        padded[:h, :w] = img
        if pw > w:
            padded[:h, w:] = img[:, -1:]
        if ph > h:
            padded[h:, :] = padded[h - 1:h, :]
        img = padded

    blks = np.clip(img, 0.0, 1.0).reshape(bh, 4, bw, 4, 3).transpose(0, 2, 1, 3, 4).reshape(bh, bw, 16, 3)
    lum = blks[..., 0] * 0.30 + blks[..., 1] * 0.59 + blks[..., 2] * 0.11  # [bh, bw, 16]
    imax = np.argmax(lum, axis=-1)
    imin = np.argmin(lum, axis=-1)
    by_i = np.arange(bh)[:, None]
    bx_i = np.arange(bw)[None, :]
    cmax = blks[by_i, bx_i, imax]  # [bh, bw, 3]
    cmin = blks[by_i, bx_i, imin]

    def _to565(c):
        r = np.clip(np.round(c[..., 0] * 31.0), 0, 31).astype(np.uint32)
        g = np.clip(np.round(c[..., 1] * 63.0), 0, 63).astype(np.uint32)
        b = np.clip(np.round(c[..., 2] * 31.0), 0, 31).astype(np.uint32)
        return (r << 11) | (g << 5) | b

    c0 = _to565(cmax)
    c1 = _to565(cmin)
    lmax = lum[by_i, bx_i, imax]
    lmin = lum[by_i, bx_i, imin]
    swap = c0 < c1
    c0_f = np.where(swap, c1, c0)
    c1_f = np.where(swap, c0, c1)
    lmax_f = np.where(swap, lmin, lmax)
    lmin_f = np.where(swap, lmax, lmin)

    span = lmax_f - lmin_f
    safe_span = np.where(np.abs(span) > 1e-6, span, 1.0)
    t = (lum - lmin_f[:, :, None]) / safe_span[:, :, None]  # 0 at c1_f, 1 at c0_f
    # DXT1 (c0>c1): 0=c0(t=1), 2=2/3c0+1/3c1(t=0.67), 3=1/3c0+2/3c1(t=0.33), 1=c1(t=0)
    code = np.where(t > 0.833, 0, np.where(t > 0.500, 2, np.where(t > 0.166, 3, 1))).astype(np.uint32)
    eq = (c0_f == c1_f)[:, :, None]
    code = np.where(eq, 0, code)
    shifts = np.arange(0, 32, 2, dtype=np.uint32).reshape(1, 1, 16)
    bits = np.bitwise_or.reduce(code << shifts, axis=-1)

    out = np.empty((bh, bw, 4), dtype='<u2')
    out[:, :, 0] = c0_f.astype(np.uint16)
    out[:, :, 1] = c1_f.astype(np.uint16)
    out[:, :, 2] = (bits & 0xFFFF).astype(np.uint16)
    out[:, :, 3] = (bits >> 16).astype(np.uint16)
    return out.tobytes()


def create_dxt1_tex_np(
    dst_pkg: UPKPackage,
    cls_ref: int,
    outer_ref: int,
    name: str,
    img_f32,
    post_mips: bytes = b'',
    srgb: bool = True,
) -> int:
    """Create a TFOC Texture2D or LightMapTexture2D export with full DXT1 mipchain from float32 [h, w, 3]."""
    import numpy as np
    h, w, _ = img_f32.shape
    mips: List[Tuple[int, int, bytes]] = []
    cur = img_f32.astype(np.float32)
    ch, cw = h, w
    while True:
        mips.append((cw, ch, encode_dxt1_np(cur)))
        if cw <= 1 and ch <= 1:
            break
        nw, nh = max(1, cw // 2), max(1, ch // 2)
        if ch >= 2 and cw >= 2:
            cur = 0.25 * (cur[0:nh*2:2, 0:nw*2:2] + cur[1:nh*2:2, 0:nw*2:2] + cur[0:nh*2:2, 1:nw*2:2] + cur[1:nh*2:2, 1:nw*2:2])
        else:
            cur = cur[:nh, :nw]
        cw, ch = nw, nh

    buf = bytearray(struct.pack('<i', 0))
    buf.extend(write_prop_int(dst_pkg, 'SizeX', w))
    buf.extend(write_prop_int(dst_pkg, 'SizeY', h))
    buf.extend(write_prop_byte_enum(dst_pkg, 'Format', 'PF_DXT1'))
    if not srgb:
        buf.extend(write_prop_bool(dst_pkg, 'SRGB', False))
    buf.extend(write_prop_bool(dst_pkg, 'NeverStream', True))
    buf.extend(write_prop_int(dst_pkg, 'MipTailBaseIdx', len(mips) - 1))
    buf.extend(write_prop_none(dst_pkg))
    buf.extend(struct.pack('<I', len(mips)))
    patches: List[Tuple[int, int]] = []
    for mx, my, mdata in mips:
        sz = len(mdata)
        off_rel = len(buf) + 12
        dat_rel = len(buf) + 20
        buf.extend(struct.pack('<IiiiI', 0, sz, sz, 0, 0))
        buf.extend(mdata)
        buf.extend(struct.pack('<2I', mx, my))
        patches.append((off_rel, dat_rel))
    buf.extend(post_mips)
    return dst_pkg.add_export(
        class_index=cls_ref,
        super_index=0,
        outer_index=outer_ref,
        obj_name=name,
        object_flags=0x0007000000000000,
        data=bytes(buf),
        bulk_patch_offsets=patches,
    )


def parse_twfc_smc_lightmap(src_pkg: UPKPackage, smc_ref: int):
    """Parse TWFC StaticMeshComponent FLightMap2D tail -> (t0, t1, t2, s0, s1, s2, cscale, cbias) or None."""
    if smc_ref <= 0 or smc_ref > len(src_pkg.exports):
        return None
    e = src_pkg.exports[smc_ref - 1]
    if src_pkg.export_class_name(e) != 'StaticMeshComponent':
        return None
    en = '>' if src_pkg.big_endian else '<'
    try:
        tp, _ = parse_props(src_pkg, e.data, 8)
        t = e.data[tp:]
        if len(t) < 100 or t[0] != 1:
            return None
        pos = 1
        lod_cnt = struct.unpack_from(en + 'I', t, pos)[0]; pos += 4
        if lod_cnt < 1:
            return None
        sm_cnt = struct.unpack_from(en + 'I', t, pos)[0]; pos += 4 + sm_cnt * 4
        sv_cnt = struct.unpack_from(en + 'I', t, pos)[0]; pos += 4 + sv_cnt * 4
        lmt = struct.unpack_from(en + 'I', t, pos)[0]; pos += 4
        if lmt != 2:
            return None
        g_cnt = struct.unpack_from(en + 'I', t, pos)[0]; pos += 4 + g_cnt * 16
        if pos + 80 > len(t):
            return None
        t0 = struct.unpack_from(en + 'i', t, pos + 4)[0]
        s0 = struct.unpack_from(en + '4f', t, pos + 8)
        t1 = struct.unpack_from(en + 'i', t, pos + 24)[0]
        s1 = struct.unpack_from(en + '4f', t, pos + 28)
        t2 = struct.unpack_from(en + 'i', t, pos + 44)[0]
        s2 = struct.unpack_from(en + '4f', t, pos + 48)
        cscale = struct.unpack_from(en + '2f', t, pos + 64)
        cbias = struct.unpack_from(en + '2f', t, pos + 72)
        if not (0 < t0 <= len(src_pkg.exports) and 0 < t1 <= len(src_pkg.exports) and 0 < t2 <= len(src_pkg.exports)):
            return None
        if (src_pkg.export_class_name(src_pkg.exports[t0 - 1]) != 'LightMapTexture2D'
                or src_pkg.export_class_name(src_pkg.exports[t1 - 1]) != 'LightMapTexture2D'
                or src_pkg.export_class_name(src_pkg.exports[t2 - 1]) != 'LightMapTexture2D'):
            return None
        return (t0, t1, t2, s0, s1, s2, cscale, cbias)
    except Exception:
        return None


def _decode_twfc_lm_tex(src_pkg: UPKPackage, lm_pkg: Optional[UPKPackage], ref_to_ord: Dict[int, int], lm_ord_refs: List[int], tex_ref: int):
    """Decode highest available DXT1 mip (256x256 from *_LM.xxx or 128x128 inline from src_pkg) -> float32 [H, W, 3]."""
    def _read_best_mip(pkg: UPKPackage, ref: int):
        be = pkg.big_endian
        en = '>' if be else '<'
        e = pkg.exports[ref - 1]
        ep, _ = parse_props(pkg, e.data, 4)
        mc = struct.unpack_from(en + 'I', e.data, ep)[0]
        pos = ep + 4
        for _ in range(mc):
            if pos + 20 > len(e.data):
                break
            bf, ec, sd, of, _ = struct.unpack_from(en + 'IiiiI', e.data, pos); pos += 20
            raw = None
            if not (bf & 0x20) and not (bf & 0x01) and sd > 0 and pos + sd <= len(e.data):
                raw = e.data[pos:pos + sd]
                pos += sd
            if pos + 8 > len(e.data):
                break
            mx, my = struct.unpack_from(en + '2I', e.data, pos); pos += 8
            if raw and mx >= 64 and my >= 64:
                try:
                    dec = decompress_bulk_data(raw, bf, ec, be)
                    if dec:
                        return decode_dxt1_np(dec, mx, my)
                except Exception:
                    pass
        return None

    if lm_pkg is not None and tex_ref in ref_to_ord:
        ord_i = ref_to_ord[tex_ref]
        if 0 <= ord_i < len(lm_ord_refs):
            arr = _read_best_mip(lm_pkg, lm_ord_refs[ord_i])
            if arr is not None:
                return arr
    return _read_best_mip(src_pkg, tex_ref)


def convert_twfc_lightmaps_for_pkg(
    src_pkg: UPKPackage,
    dst_art: UPKPackage,
    outer_group_ref: int,
    art_idx: int = 0,
) -> Dict[int, Tuple[int, int, Tuple[float, float, float, float], Tuple[float, float], Tuple[float, float]]]:
    """
    Convert all TWFC Beast FLightMap2D triplets in src_pkg into native TFOC
    (NormalizedAverageColor, DirectionalMaxComponent) LightMapTexture2D pairs.
    Returns map: src_smc_ref -> (dst_norm_avg_ref, dst_dir_max_ref, scale_dir, cscale, cbias).
    """
    import numpy as np
    cls_lm = dst_art.find_import('LightMapTexture2D', 'Class')
    if cls_lm is None:
        return {}

    # Load companion *_LM.xxx if present and LightMapTexture2D export counts match
    src_lm_refs = [i + 1 for i, e in enumerate(src_pkg.exports) if src_pkg.export_class_name(e) == 'LightMapTexture2D']
    if not src_lm_refs:
        return {}
    ref_to_ord = {r: idx for idx, r in enumerate(src_lm_refs)}
    lm_pkg = None
    lm_ord_refs: List[int] = []
    if src_pkg.path:
        base_no_ext = os.path.splitext(src_pkg.path)[0]
        lm_cand = base_no_ext + '_LM.xxx'
        if not os.path.isfile(lm_cand):
            # Case-insensitive search in same dir
            d = os.path.dirname(src_pkg.path)
            want = os.path.basename(lm_cand).lower()
            for fn in os.listdir(d):
                if fn.lower() == want:
                    lm_cand = os.path.join(d, fn)
                    break
        if os.path.isfile(lm_cand):
            try:
                cand_pkg = UPKPackage.load(lm_cand)
                cand_refs = [i + 1 for i, e in enumerate(cand_pkg.exports) if cand_pkg.export_class_name(e) == 'LightMapTexture2D']
                if len(cand_refs) == len(src_lm_refs):
                    lm_pkg = cand_pkg
                    lm_ord_refs = cand_refs
            except Exception:
                pass

    # Group all lightmapped SMCs AND BSP ModelComponent nodes by their (t0, t1, t2) triplet
    triplets: Dict[Tuple[int, int, int], List[Tuple[int, Tuple, Tuple, Tuple, Tuple, Tuple]]] = {}
    for i, e in enumerate(src_pkg.exports):
        if src_pkg.export_class_name(e) != 'StaticMeshComponent':
            continue
        parsed = parse_twfc_smc_lightmap(src_pkg, i + 1)
        if parsed is not None:
            t0, t1, t2, s0, s1, s2, cscale, cbias = parsed
            triplets.setdefault((t0, t1, t2), []).append((i + 1, s0, s1, s2, cscale, cbias))

    # Also parse ALL ModelComponent BSP FLightMap2D elements (negative key = -(node_idx + 1))
    be = src_pkg.big_endian
    en = '>' if be else '<'
    for i, e in enumerate(src_pkg.exports):
        if src_pkg.export_class_name(e) != 'ModelComponent':
            continue
        try:
            pos, _ = parse_props(src_pkg, e.data, find_props_start(src_pkg, e.data))
            d = e.data[pos:]
            if len(d) < 24:
                continue
            _, _mref, ecnt = struct.unpack_from(en + '2iI', d, 0)
            if ecnt == 0 or ecnt > 200:
                continue
            self_b = struct.pack(en + 'i', i + 1)
            pos_list = []
            idx_s = 12
            while True:
                k = d.find(self_b, idx_s)
                if k < 0:
                    break
                pos_list.append(k)
                idx_s = k + 4
            if len(pos_list) != ecnt:
                continue
            for k_idx, k in enumerate(pos_list):
                ncnt = struct.unpack_from(en + 'I', d, k + 8)[0]
                if ncnt == 0 or ncnt > 5000:
                    continue
                nodes = struct.unpack_from(en + f'{ncnt}H', d, k + 12)
                end_k = pos_list[k_idx + 1] if k_idx + 1 < len(pos_list) else len(d)
                sub = d[k + 12 + ncnt * 2 : end_k]
                for o in range(0, len(sub) - 75, 2):
                    t0 = struct.unpack_from(en + 'i', sub, o)[0]
                    t1 = struct.unpack_from(en + 'i', sub, o + 20)[0]
                    t2 = struct.unpack_from(en + 'i', sub, o + 40)[0]
                    if 0 < t0 <= len(src_pkg.exports) and 0 < t1 <= len(src_pkg.exports) and 0 < t2 <= len(src_pkg.exports):
                        if (
                            src_pkg.export_class_name(src_pkg.exports[t0 - 1]) == 'LightMapTexture2D'
                            and src_pkg.export_class_name(src_pkg.exports[t1 - 1]) == 'LightMapTexture2D'
                            and src_pkg.export_class_name(src_pkg.exports[t2 - 1]) == 'LightMapTexture2D'
                        ):
                            s0 = struct.unpack_from(en + '4f', sub, o + 4)
                            s1 = struct.unpack_from(en + '4f', sub, o + 24)
                            s2 = struct.unpack_from(en + '4f', sub, o + 44)
                            cscale = struct.unpack_from(en + '2f', sub, o + 60)
                            cbias = struct.unpack_from(en + '2f', sub, o + 68)
                            for ni in nodes:
                                triplets.setdefault((t0, t1, t2), []).append((-(ni + 1), s0, s1, s2, cscale, cbias))
                            break
        except Exception:
            pass

    out_map: Dict[int, Tuple[int, int, Tuple[float, float, float, float], Tuple[float, float], Tuple[float, float]]] = {}
    for trip_idx, ((t0, t1, t2), charts) in enumerate(triplets.items()):
        a0 = _decode_twfc_lm_tex(src_pkg, lm_pkg, ref_to_ord, lm_ord_refs, t0)
        a1 = _decode_twfc_lm_tex(src_pkg, lm_pkg, ref_to_ord, lm_ord_refs, t1)
        a2 = _decode_twfc_lm_tex(src_pkg, lm_pkg, ref_to_ord, lm_ord_refs, t2)
        if a0 is None or a1 is None or a2 is None:
            continue
        # Match shapes if one fell back to 128x128
        H = min(a0.shape[0], a1.shape[0], a2.shape[0])
        W = min(a0.shape[1], a1.shape[1], a2.shape[1])
        def _fit(a):
            if a.shape[0] == H and a.shape[1] == W:
                return a
            sy = a.shape[0] // H
            sx = a.shape[1] // W
            return a.reshape(H, sy, W, sx, 3).mean(axis=(1, 3))
        a0, a1, a2 = _fit(a0), _fit(a1), _fit(a2)

        # Decode TWFC sRGB lightmap textures to TRUE LINEAR before multiplying by linear ScaleVectors
        a0_lin = np.power(np.clip(a0, 0.0, 1.0), 2.2)
        a1_lin = np.power(np.clip(a1, 0.0, 1.0), 2.2)
        a2_lin = np.power(np.clip(a2, 0.0, 1.0), 2.2)

        # Fallback background decomposition (unit scale, linear -> sRGB)
        avg_bg = (a0_lin + a1_lin + a2_lin) / 3.0
        norm_avg = np.power(np.clip(avg_bg / np.maximum(avg_bg.max(axis=-1, keepdims=True), 1e-5), 0.0, 1.0), 1.0 / 2.2).astype(np.float32)
        dir_max = np.power(np.clip(np.stack([a0_lin.max(axis=-1), a1_lin.max(axis=-1), a2_lin.max(axis=-1)], axis=-1), 0.0, 1.0), 1.0 / 2.2).astype(np.float32)

        chart_scales: Dict[int, Tuple[float, float, float, float]] = {}
        for smc_ref, s0, s1, s2, (cu, cv), (bu, bv) in charts:
            x0 = max(0, int(math.floor(bu * W)))
            x1 = min(W, max(x0 + 1, int(math.ceil((bu + cu) * W)) + 1))
            y0 = max(0, int(math.floor(bv * H)))
            y1 = min(H, max(y0 + 1, int(math.ceil((bv + cv) * H)) + 1))
            c0 = a0_lin[y0:y1, x0:x1] * np.array(s0[:3], dtype=np.float32)
            c1 = a1_lin[y0:y1, x0:x1] * np.array(s1[:3], dtype=np.float32)
            c2 = a2_lin[y0:y1, x0:x1] * np.array(s2[:3], dtype=np.float32)
            avg = (c0 + c1 + c2) / 3.0
            norm_avg[y0:y1, x0:x1] = np.power(np.clip(avg / np.maximum(avg.max(axis=-1, keepdims=True), 1e-5), 0.0, 1.0), 1.0 / 2.2)
            l0 = c0.max(axis=-1)
            l1 = c1.max(axis=-1)
            l2 = c2.max(axis=-1)
            # Match native TFOC MP_Launch_ART_m where ScaleVectors >= 1.0 (dark alleys stay genuinely dark!)
            ms0 = max(float(l0.max()), 1.0)
            ms1 = max(float(l1.max()), 1.0)
            ms2 = max(float(l2.max()), 1.0)
            dir_max[y0:y1, x0:x1, 0] = np.power(np.clip(l0 / ms0, 0.0, 1.0), 1.0 / 2.2)
            dir_max[y0:y1, x0:x1, 1] = np.power(np.clip(l1 / ms1, 0.0, 1.0), 1.0 / 2.2)
            dir_max[y0:y1, x0:x1, 2] = np.power(np.clip(l2 / ms2, 0.0, 1.0), 1.0 / 2.2)
            chart_scales[smc_ref] = (ms0, ms1, ms2, 1.0)

        dst_norm_ref = create_dxt1_tex_np(
            dst_art, cls_lm, outer_group_ref,
            f'TWFC_LM_NormAvg_{art_idx}_{trip_idx}', norm_avg,
            post_mips=b'\x00\x00\x00\x00', srgb=True,
        )
        dst_dir_ref = create_dxt1_tex_np(
            dst_art, cls_lm, outer_group_ref,
            f'TWFC_LM_DirMax_{art_idx}_{trip_idx}', dir_max,
            post_mips=b'\x00\x00\x00\x00', srgb=True,
        )
        for smc_ref, _, _, _, cscale, cbias in charts:
            out_map[smc_ref] = (dst_norm_ref, dst_dir_ref, chart_scales[smc_ref], cscale, cbias)

    return out_map
