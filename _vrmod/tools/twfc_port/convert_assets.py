"""
TWFC (UE3 Ver 511/144-145, LE/BE) -> TFOC (UE3 Ver 846/181, LE) Asset Converters:
- FPropertyTag reader/writer (100% verified 0 failures on TWFC LE/BE and TFOC)
- UTexture2D converter (inline + .tfc, ZLIB/LZO1X, max 512px cap, BE Xbox360 untiling)
- UMaterialInstanceConstant / UMaterial -> TFOC TextureSet + BRDF MIC converter
- UStaticMesh + kDOPTree converter (strips TWFC 4B embedded vertex color, BE->LE swap)
- Raw triangle soup -> TFOC UStaticMesh + kDOPTree builder (for BSP UModel & BlockingVolumes)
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


# ---------------------------------------------------------------------------
# TFC Index & BulkData Decompression
# ---------------------------------------------------------------------------
class TFCIndex:
    def __init__(self, twfc_root: str = r'C:\Games\Transformers - War for Cybertron'):
        self.files: Dict[str, str] = {}
        for p in glob.glob(os.path.join(twfc_root, '**', '*.tfc'), recursive=True):
            base = os.path.splitext(os.path.basename(p))[0].lower()
            self.files[base] = p

    def read_chunk(self, tfc_name: str, offset: int, size_on_disk: int) -> Optional[bytes]:
        path = self.files.get(tfc_name.lower())
        if not path:
            return None
        with open(path, 'rb') as f:
            f.seek(offset)
            return f.read(size_on_disk)


def decompress_bulk_data(raw: bytes, flags: int, elem_count: int, be: bool) -> bytes:
    """Decompress UE3 FUntypedBulkData (ZLIB=0x02, LZO=0x10, or raw=0)."""
    is_zlib = bool(flags & 0x02)
    is_lzo = bool(flags & 0x10)
    if not is_zlib and not is_lzo:
        return raw[:elem_count]
    en = '>' if be else '<'
    magic = struct.unpack_from(en + 'I', raw, 0)[0]
    if magic == UPK_MAGIC:
        # Chunked UE3 bulkdata block: Magic(4), BlockSize(4), TotalComp(4), TotalUncomp(4), then headers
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
    # Single raw compressed stream
    if is_zlib:
        return zlib.decompress(raw)[:elem_count]
    return lzo1x_decompress_fast(raw, elem_count)[:elem_count]


def untile_xbox360_dxt(data: bytes, width: int, height: int, block_bytes: int) -> bytes:
    """
    Convert Xbox 360 Big-Endian DXT1 (block_bytes=8) or DXT5 (block_bytes=16) mip
    into PC Little-Endian linear DXT.
    1. 16-bit endian swap every 2 bytes (Xbox 360 DXT words are big-endian u16).
    2. Xbox 360 XGAddress2DTiledOffset untiling for block-compressed textures.
    """
    # 16-bit byte swap
    n = len(data) & ~1
    swapped = bytearray(n)
    swapped[0::2] = data[1:n:2]
    swapped[1::2] = data[0:n:2]

    bw = max(1, width // 4)
    bh = max(1, height // 4)
    # Xbox 360 pads tiled textures to multiples of 32 blocks in width/height for macro-tiles
    # For very small mips (< 4 blocks), linear after 16-bit swap
    if bw < 4 or bh < 4:
        return bytes(swapped[:bw * bh * block_bytes])

    tiled_w = (bw + 31) & ~31
    tiled_h = (bh + 31) & ~31
    if len(swapped) < tiled_w * tiled_h * block_bytes:
        # Not Xbox 360 padded-tiled (already linear BE) -> return 16-bit swapped linear!
        return bytes(swapped[:bw * bh * block_bytes])

    log_bpp = 3 if block_bytes == 8 else 4
    out = bytearray(bw * bh * block_bytes)
    for y in range(bh):
        for x in range(bw):
            # Standard XGAddress2DTiledOffset
            macro = ((x >> 5) + (y >> 5) * (tiled_w >> 5)) << (log_bpp + 7)
            micro = (((x & 7) + ((y & 6) << 2)) << log_bpp)
            offset = macro + ((micro & ~15) << 1) + (micro & 15) + ((y & 8) << (3 + log_bpp)) + ((y & 1) << 4)
            src_off = (((offset & ~511) << 3) + ((offset & 448) << 2) + (offset & 63)
                       + ((y & 16) << 7) + (((((y & 8) >> 2) + (x >> 3)) & 3) << 6))
            # Convert byte offset
            dst_off = (y * bw + x) * block_bytes
            if src_off + block_bytes <= len(swapped):
                out[dst_off:dst_off + block_bytes] = swapped[src_off:src_off + block_bytes]
    return bytes(out)


# ---------------------------------------------------------------------------
# Asset Converter (TWFC -> TFOC)
# ---------------------------------------------------------------------------
class AssetConverter:
    def __init__(self, src_pkg: UPKPackage, dst_pkg: UPKPackage, tfc_index: TFCIndex, max_tex_dim: int = 512):
        self.src = src_pkg
        self.dst = dst_pkg
        self.tfc = tfc_index
        self.max_tex_dim = max_tex_dim
        self.tex_cache: Dict[int, int] = {}
        self.mat_cache: Dict[int, int] = {}
        self.sm_cache: Dict[int, int] = {}

        # Find TFOC donor class imports & template exports in dst_pkg
        self.cls_tex2d = dst_pkg.find_import('Texture2D', 'Class')
        self.cls_mic = dst_pkg.find_import('MaterialInstanceConstant', 'Class')
        self.cls_ts = dst_pkg.find_import('TextureSet', 'Class')
        self.cls_sm = dst_pkg.find_import('StaticMesh', 'Class')
        self.cls_smc = dst_pkg.find_import('StaticMeshComponent', 'Class')
        self.cls_smca = dst_pkg.find_import('StaticMeshCollectionActor', 'Class')

        # Find donor BRDF MIC, TextureSet, and Unlit MIC in dst_pkg
        self.donor_brdf_mic_ref = None
        self.donor_ts_ref = None
        self.donor_unlit_mic_ref = None
        self.fallback_mat_ref = None
        self._find_donors()

        # Create a clean Package export in dst_pkg to hold all ported TWFC assets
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
        for i, e in enumerate(self.dst.exports):
            cn = self.dst.export_class_name(e)
            nm = self.dst.names[e.object_name[0]][0]
            if cn == 'MaterialInstanceConstant':
                if self.fallback_mat_ref is None:
                    self.fallback_mat_ref = i + 1
                try:
                    _, props = parse_props(self.dst, e.data)
                    pd = props_to_dict(props)
                    if 'Parent' in pd:
                        pref = struct.unpack_from('<i', pd['Parent'][3], 0)[0]
                        pname = self.dst.obj_name(pref)
                        if pname == 'ENV_BRDF_A_MAT' and 'TextureSetParameterValues' in pd and self.donor_brdf_mic_ref is None:
                            self.donor_brdf_mic_ref = i + 1
                            # Extract its TextureSet ref
                            arr = pd['TextureSetParameterValues'][3]
                            _, sub = parse_props(self.dst, arr, 4)
                            for snm, stn, _, _, sraw in sub:
                                if snm == 'ParameterValue' and stn == 'ObjectProperty':
                                    self.donor_ts_ref = struct.unpack_from('<i', sraw, 0)[0]
                        elif pname == 'EnergonSigns_CLR_Mat' and 'TextureParameterValues' in pd and self.donor_unlit_mic_ref is None:
                            self.donor_unlit_mic_ref = i + 1
                except Exception:
                    pass
            elif cn == 'Material' and nm == 'Grid_Grey_Mat' and self.fallback_mat_ref is None:
                self.fallback_mat_ref = i + 1

    # ------------------------------------------------------------------
    # Texture2D Converter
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

        # Parse mipmaps
        if p + 4 > len(src_exp.data):
            return None
        mip_count = struct.unpack_from(en + 'I', src_exp.data, p)[0]
        p += 4
        mips: List[Tuple[int, int, bytes]] = []
        for _ in range(mip_count):
            if p + 20 > len(src_exp.data):
                break
            bflags, elem_cnt, sz_disk, off_file, extra = struct.unpack_from(en + 'IiiiI', src_exp.data, p)
            p += 20
            mip_bytes = None
            if bflags & 0x20:
                # BULKDATA_Unused
                pass
            elif bflags & 0x01:
                # External TFC
                if tfc_name and sz_disk > 0 and off_file >= 0:
                    raw_ext = self.tfc.read_chunk(tfc_name, off_file, sz_disk)
                    if raw_ext:
                        try:
                            mip_bytes = decompress_bulk_data(raw_ext, bflags, elem_cnt, be)
                        except Exception:
                            mip_bytes = None
            else:
                # Inline
                if sz_disk > 0 and p + sz_disk <= len(src_exp.data):
                    raw_in = src_exp.data[p:p + sz_disk]
                    p += sz_disk
                    try:
                        mip_bytes = decompress_bulk_data(raw_in, bflags, elem_cnt, be)
                    except Exception:
                        mip_bytes = None
            if p + 8 > len(src_exp.data):
                break
            mx, my = struct.unpack_from(en + '2I', src_exp.data, p)
            p += 8
            if mip_bytes and mx > 0 and my > 0:
                if mx <= self.max_tex_dim and my <= self.max_tex_dim:
                    if be and fmt_name in ('PF_DXT1', 'PF_DXT5'):
                        bb = 8 if fmt_name == 'PF_DXT1' else 16
                        mip_bytes = untile_xbox360_dxt(mip_bytes, mx, my, bb)
                    mips.append((mx, my, mip_bytes))

        if not mips:
            return None

        top_w, top_h = mips[0][0], mips[0][1]
        # Build TFOC Texture2D export
        buf = bytearray()
        buf.extend(struct.pack('<i', 0))  # NetIndex
        buf.extend(write_prop_int(self.dst, 'SizeX', top_w))
        buf.extend(write_prop_int(self.dst, 'SizeY', top_h))
        buf.extend(write_prop_byte_enum(self.dst, 'Format', fmt_name))
        buf.extend(write_prop_bool(self.dst, 'SRGB', srgb))
        buf.extend(write_prop_bool(self.dst, 'NeverStream', True))
        buf.extend(write_prop_int(self.dst, 'MipTailBaseIdx', len(mips) - 1))
        buf.extend(write_prop_none(self.dst))

        # Mips array
        buf.extend(struct.pack('<I', len(mips)))
        patches: List[Tuple[int, int]] = []
        for mx, my, mdata in mips:
            sz = len(mdata)
            # 20-byte High Moon FUntypedBulkData: Flags(0), ElemCount(sz), SizeOnDisk(sz), Offset(patch), Extra(0)
            offset_field_rel = len(buf) + 12
            data_start_rel = len(buf) + 20
            buf.extend(struct.pack('<IiiiI', 0, sz, sz, 0, 0))
            buf.extend(mdata)
            buf.extend(struct.pack('<2I', mx, my))
            patches.append((offset_field_rel, data_start_rel))

        # TFOC Texture2D has 0 bytes after mips (verified on DestructiblePillar_Large_TEXSET_Color_NormX)
        dst_ref = self.dst.add_export(
            class_index=self.cls_tex2d,
            super_index=0,
            outer_index=self.twfc_group_ref,
            obj_name=f'TWFC_{src_name}_{src_ref}',
            object_flags=0x000F000400000000,
            data=bytes(buf),
            bulk_patch_offsets=patches,
        )
        self.tex_cache[src_ref] = dst_ref
        return dst_ref

    # ------------------------------------------------------------------
    # Material / MIC Converter
    # ------------------------------------------------------------------
    def _extract_twfc_diffuse_tex(self, mat_ref: int) -> Optional[int]:
        """Find best diffuse Texture2D export ref from a TWFC MaterialInstanceConstant or Material."""
        if mat_ref <= 0:
            return None
        exp = self.src.exports[mat_ref - 1]
        cn = self.src.export_class_name(exp)
        be = self.src.big_endian
        en = '>' if be else '<'

        candidates: List[Tuple[int, str, int]] = []  # (priority, param_or_tex_name, tex_ref)

        if cn == 'MaterialInstanceConstant':
            try:
                _, props = parse_props(self.src, exp.data, 4)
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
                            low = (pname + ' ' + tname).lower()
                            if any(k in low for k in ('norm', 'nrm', 'bump', 'mask', 'spec', 'detail')):
                                prio = 1
                            elif any(k in low for k in ('diff', 'clr', 'color', 'albedo', 'base')):
                                prio = 10
                            else:
                                prio = 5
                            candidates.append((prio, tname, tref))
            except Exception:
                pass
        elif cn == 'Material':
            # Scan MaterialExpressionTextureSample whose outer is this Material
            for i, e in enumerate(self.src.exports):
                if e.outer_index == mat_ref and self.src.export_class_name(e) == 'MaterialExpressionTextureSample':
                    try:
                        _, props = parse_props(self.src, e.data, 4)
                        pd = props_to_dict(props)
                        if 'Texture' in pd:
                            tref = struct.unpack_from(en + 'i', pd['Texture'][3], 0)[0]
                            if tref > 0 and self.src.export_class_name(self.src.exports[tref - 1]) == 'Texture2D':
                                tname = self.src.names[self.src.exports[tref - 1].object_name[0]][0]
                                low = tname.lower()
                                if any(k in low for k in ('norm', 'nrm', 'bump', 'mask', 'spec', 'detail')):
                                    prio = 1
                                elif any(k in low for k in ('diff', 'clr', 'color', 'albedo', 'base')):
                                    prio = 10
                                else:
                                    prio = 5
                                candidates.append((prio, tname, tref))
                    except Exception:
                        pass

        if not candidates:
            # Follow Parent chain on MaterialInstanceConstant
            if cn == 'MaterialInstanceConstant':
                try:
                    _, props = parse_props(self.src, exp.data, 4)
                    pd = props_to_dict(props)
                    if 'Parent' in pd:
                        pref = struct.unpack_from(en + 'i', pd['Parent'][3], 0)[0]
                        if pref > 0 and pref != mat_ref:
                            return self._extract_twfc_diffuse_tex(pref)
                except Exception:
                    pass
            return None
        candidates.sort(key=lambda x: x[0], reverse=True)
        return candidates[0][2]

    def convert_material(self, src_ref: int) -> int:
        if src_ref <= 0:
            return self.fallback_mat_ref or 0
        if src_ref in self.mat_cache:
            return self.mat_cache[src_ref]

        tex_src_ref = self._extract_twfc_diffuse_tex(src_ref)
        tex_dst_ref = self.convert_texture2d(tex_src_ref) if tex_src_ref else None
        if tex_dst_ref is None or self.donor_brdf_mic_ref is None or self.donor_ts_ref is None:
            self.mat_cache[src_ref] = self.fallback_mat_ref or 0
            return self.mat_cache[src_ref]

        src_name = self.src.names[self.src.exports[src_ref - 1].object_name[0]][0]

        # 1. Clone donor TextureSet and replace Intermediates[0] with tex_dst_ref
        donor_ts = self.dst.exports[self.donor_ts_ref - 1]
        _, ts_props = parse_props(self.dst, donor_ts.data, 4)
        ts_buf = bytearray(struct.pack('<i', 0))
        for nm, tn, sn, ai, raw in ts_props:
            if nm == 'Intermediates' and tn == 'ArrayProperty':
                cnt = struct.unpack_from('<I', raw, 0)[0]
                refs = list(struct.unpack_from(f'<{cnt}i', raw, 4))
                if refs:
                    refs[0] = tex_dst_ref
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

        # 2. Clone donor BRDF MaterialInstanceConstant and replace TextureSetParameterValues[0].ParameterValue
        donor_mic = self.dst.exports[self.donor_brdf_mic_ref - 1]
        tail_pos, mic_props = parse_props(self.dst, donor_mic.data, 4)
        mic_tail = donor_mic.data[tail_pos:]

        # Rebuild properties preserving everything except TextureSetParameterValues[0].ParameterValue
        mic_buf = bytearray(struct.pack('<i', 0))
        for nm, tn, sn, ai, raw in mic_props:
            if nm == 'TextureSetParameterValues' and tn == 'ArrayProperty':
                # Patch the first ObjectProperty (ParameterValue) inside the array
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

        new_mic_ref = self.dst.add_export(
            class_index=donor_mic.class_index,
            super_index=0,
            outer_index=self.twfc_group_ref,
            obj_name=f'TWFC_MIC_{src_name}_{src_ref}',
            object_flags=0x000F000400000000,
            data=bytes(mic_buf),
        )
        self.mat_cache[src_ref] = new_mic_ref
        return new_mic_ref

    # ------------------------------------------------------------------
    # StaticMesh Converter (TWFC -> TFOC)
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

        # 1. Read kDOPTree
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

        # 2. Read LODModels (convert LOD 0)
        lod_cnt = struct.unpack_from(en + 'I', d, p)[0]
        p += 4
        if lod_cnt < 1:
            return None

        # RawTriangles (20-byte FUntypedBulkData; skip payload if any)
        rt_flags, rt_ec, rt_sz, rt_off, rt_ex = struct.unpack_from(en + 'IiiiI', d, p)
        p += 20
        if not (rt_flags & 0x20) and not (rt_flags & 0x01) and rt_sz > 0:
            p += rt_sz

        # Elements
        elem_cnt = struct.unpack_from(en + 'I', d, p)[0]
        p += 4
        elements = []
        for _ in range(elem_cnt):
            mat_ref, en_col, old_col, shd, first_idx, num_tris, min_v, max_v, mat_idx, frag_cnt = struct.unpack_from(en + 'i8Ii', d, p)
            p += 40
            frags = []
            for _ in range(frag_cnt):
                bi, np_ = struct.unpack_from(en + '2i', d, p)
                p += 8
                frags.append((bi, np_))
            dst_mat = self.convert_material(mat_ref)
            elements.append((dst_mat, en_col, old_col, shd, first_idx, num_tris, min_v, max_v, mat_idx, frags))

        # PositionVertexBuffer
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

        # VertexBuffer (FStaticMeshVertexBuffer)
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
            # TangentX (4B), TangentZ (4B)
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

        # Skip TWFC ColorVertexBuffer + ExtraVertexBuffer
        cv_stride, cv_num = struct.unpack_from(en + '2I', d, p)
        p += 8
        if cv_num > 0:
            ces, ccnt = struct.unpack_from(en + '2I', d, p)
            p += 8 + ces * ccnt
        # Check if there is a 2nd 4-byte extra buffer (like PinLight_08_STAT at +0x270)
        ex_stride, ex_num = struct.unpack_from(en + '2I', d, p)
        if ex_stride == 4 and ex_num == vb_cnt:
            p += 8
            ees, ecnt = struct.unpack_from(en + '2I', d, p)
            p += 8 + ees * ecnt

        # NumVertices
        lod_num_verts = struct.unpack_from(en + 'I', d, p)[0]
        p += 4

        # IndexBuffer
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

        # Compute Bounds (Origin, BoxExtent, SphereRadius) from PositionVertexBuffer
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

        # Build TFOC StaticMesh export (matching esign_d2_hex_STAT byte-for-byte!)
        out = bytearray()
        out.extend(struct.pack('<i', 0))  # NetIndex
        # Bounds struct property
        bounds_sub = bytearray()
        bounds_sub.extend(write_prop_struct(self.dst, 'Origin', 'Vector', struct.pack('<3f', ox, oy, oz)))
        bounds_sub.extend(write_prop_struct(self.dst, 'BoxExtent', 'Vector', struct.pack('<3f', ex_, ey_, ez_)))
        bounds_sub.extend(write_prop_float(self.dst, 'SphereRadius', rad))
        bounds_sub.extend(write_prop_none(self.dst))
        out.extend(write_prop_struct(self.dst, 'Bounds', 'BoxSphereBounds', bytes(bounds_sub)))
        out.extend(write_prop_none(self.dst))

        # kDOPTree
        out.extend(struct.pack('<2I', 32, node_cnt))
        out.extend(nodes_raw)
        out.extend(struct.pack('<2I', 8, tri_cnt))
        out.extend(tris_raw)

        # LODModels (Num=1)
        out.extend(struct.pack('<I', 1))
        # Empty RawTriangles (20B)
        out.extend(struct.pack('<IiiiI', 0, 0, 0, 0, 0))
        # Elements
        out.extend(struct.pack('<I', len(elements)))
        for dst_mat, en_col, old_col, shd, first_idx, num_tris, min_v, max_v, mat_idx, frags in elements:
            out.extend(struct.pack('<i8Ii', dst_mat, en_col, old_col, shd, first_idx, num_tris, min_v, max_v, mat_idx, len(frags)))
            for bi, np_ in frags:
                out.extend(struct.pack('<2i', bi, np_))
        # PositionVertexBuffer
        out.extend(struct.pack('<4I', 12, pos_cnt, 12, pos_cnt))
        out.extend(pos_raw)
        # VertexBuffer
        out.extend(struct.pack('<6I', num_uvs, expected_tfoc_stride, vb_cnt, full_uv, expected_tfoc_stride, vb_cnt))
        out.extend(vb_le)
        # Empty ColorVertexBuffer (matches esign_d2_hex_STAT: 0, 0, 4, 0)
        out.extend(struct.pack('<4I', 0, 0, 4, 0))
        # NumVertices
        out.extend(struct.pack('<I', lod_num_verts))
        # IndexBuffer
        out.extend(struct.pack('<2I', ib_es, ib_cnt))
        out.extend(ib_raw)
        # Empty WireframeIndexBuffer + Edges + 0
        out.extend(struct.pack('<4I', 2, 0, 0, 0))
        # TFOC StaticMesh tail: InternalVersion(1) + 0 + Origin(3f) + SphereRadius(f) + LightingGuid(16B)
        guid = hashlib.md5(f'TWFC_SM_{src_name}_{src_ref}'.encode()).digest()
        out.extend(struct.pack('<2I4f', 1, 0, ox, oy, oz, rad))
        out.extend(guid)

        dst_ref = self.dst.add_export(
            class_index=self.cls_sm,
            super_index=0,
            outer_index=self.twfc_group_ref,
            obj_name=f'TWFC_SM_{src_name}_{src_ref}',
            object_flags=0x000F000400000000,
            data=bytes(out),
        )
        self.sm_cache[src_ref] = dst_ref
        return dst_ref

    # ------------------------------------------------------------------
    # Raw Triangle Soup -> TFOC StaticMesh + kDOPTree (for BSP & BlockingVolumes)
    # ------------------------------------------------------------------
    def build_static_mesh_from_tris(
        self,
        name: str,
        verts: List[Tuple[float, float, float]],
        uvs: List[Tuple[float, float]],
        tris: List[Tuple[int, int, int]],
        mat_ref: int,
    ) -> Optional[int]:
        if not verts or not tris or self.cls_sm is None:
            return None
        nv = len(verts)
        nt = len(tris)
        min_x = min(v[0] for v in verts); max_x = max(v[0] for v in verts)
        min_y = min(v[1] for v in verts); max_y = max(v[1] for v in verts)
        min_z = min(v[2] for v in verts); max_z = max(v[2] for v in verts)
        ox = (min_x + max_x) * 0.5; oy = (min_y + max_y) * 0.5; oz = (min_z + max_z) * 0.5
        ex_ = (max_x - min_x) * 0.5; ey_ = (max_y - min_y) * 0.5; ez_ = (max_z - min_z) * 0.5
        rad = math.sqrt(ex_ * ex_ + ey_ * ey_ + ez_ * ez_)

        out = bytearray()
        out.extend(struct.pack('<i', 0))
        bounds_sub = bytearray()
        bounds_sub.extend(write_prop_struct(self.dst, 'Origin', 'Vector', struct.pack('<3f', ox, oy, oz)))
        bounds_sub.extend(write_prop_struct(self.dst, 'BoxExtent', 'Vector', struct.pack('<3f', ex_, ey_, ez_)))
        bounds_sub.extend(write_prop_float(self.dst, 'SphereRadius', rad))
        bounds_sub.extend(write_prop_none(self.dst))
        out.extend(write_prop_struct(self.dst, 'Bounds', 'BoxSphereBounds', bytes(bounds_sub)))
        out.extend(write_prop_none(self.dst))

        # Single-leaf kDOPTree covering all triangles
        out.extend(struct.pack('<2I', 32, 1))
        out.extend(struct.pack('<6f2I', min_x, min_y, min_z, max_x, max_y, max_z, nt, 0))
        out.extend(struct.pack('<2I', 8, nt))
        for i0, i1, i2 in tris:
            out.extend(struct.pack('<4H', i0 & 0xFFFF, i1 & 0xFFFF, i2 & 0xFFFF, 0))

        # LODModels (Num=1)
        out.extend(struct.pack('<I', 1))
        out.extend(struct.pack('<IiiiI', 0, 0, 0, 0, 0))
        # Elements (Num=1)
        out.extend(struct.pack('<I', 1))
        out.extend(struct.pack('<i8Ii2i', mat_ref, 1, 1, 1, 0, nt, 0, nv - 1, 0, 1, 0, nt))
        # PositionVertexBuffer
        out.extend(struct.pack('<4I', 12, nv, 12, nv))
        for x, y, z in verts:
            out.extend(struct.pack('<3f', x, y, z))
        # VertexBuffer (1 UV, full precision float2, Stride = 8 + 8 = 16)
        out.extend(struct.pack('<6I', 1, 16, nv, 1, 16, nv))
        for u, v in uvs:
            out.extend(struct.pack('<4B4B2f', 255, 127, 127, 0, 127, 127, 255, 255, u, v))
        # Empty ColorVertexBuffer + NumVertices
        out.extend(struct.pack('<5I', 0, 0, 4, 0, nv))
        # IndexBuffer
        out.extend(struct.pack('<2I', 2, nt * 3))
        for i0, i1, i2 in tris:
            out.extend(struct.pack('<3H', i0 & 0xFFFF, i1 & 0xFFFF, i2 & 0xFFFF))
        # WireframeIndexBuffer + Edges + 0 + tail
        out.extend(struct.pack('<4I', 2, 0, 0, 0))
        guid = hashlib.md5(f'TWFC_RAW_{name}'.encode()).digest()
        out.extend(struct.pack('<2I4f', 1, 0, ox, oy, oz, rad))
        out.extend(guid)

        return self.dst.add_export(
            class_index=self.cls_sm,
            super_index=0,
            outer_index=self.twfc_group_ref,
            obj_name=name,
            object_flags=0x000F000400000000,
            data=bytes(out),
        )
