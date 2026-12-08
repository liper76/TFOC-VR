"""
TWFC (UE3 Ver 511/144-145, LE/BE, None/Zlib/LZO1X) & TFOC (UE3 Ver 846/181, LE, None/Zlib)
Unreal Engine 3 High Moon Studios UPK (.xxx) binary reader and TFOC Ver 846/181 writer.
"""
import struct
import zlib
import os
import ctypes
from dataclasses import dataclass, field
from typing import List, Tuple, Optional, Dict

_LZO_DLL = None
_LZO_FN = None
def _init_lzo():
    global _LZO_DLL, _LZO_FN
    if _LZO_FN is not None:
        return
    dll_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'lzo_fast.dll')
    if os.path.exists(dll_path):
        _LZO_DLL = ctypes.CDLL(dll_path)
        _LZO_FN = _LZO_DLL.lzo1x_decomp
        _LZO_FN.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_int]
        _LZO_FN.restype = ctypes.c_int

def lzo1x_decompress_fast(src: bytes, out_len: int) -> bytes:
    _init_lzo()
    if _LZO_FN is not None:
        buf = ctypes.create_string_buffer(out_len)
        got = _LZO_FN(src, len(src), buf, out_len)
        if got < 0:
            raise ValueError(f'lzo1x_decomp failed: {got}')
        return buf.raw[:got]
    return lzo1x_decompress(src, out_len)

UPK_MAGIC = 0x9E2A83C1
UPK_MAGIC_BE = 0xC1832A9E
PKG_STORE_COMPRESSED = 0x02000000


def lzo1x_decompress(src: bytes, out_len: int = 0) -> bytes:
    """Pure-Python LZO1X decompressor (verified against TWFC LZO1X chunks)."""
    out = bytearray()
    ip = 0
    n = len(src)

    def copy_match(m_pos: int, m_len: int):
        for _ in range(m_len):
            out.append(out[m_pos])
            m_pos += 1

    if ip >= n:
        return bytes(out)
    t = src[ip]
    if t > 17:
        ip += 1
        t -= 17
        if t < 4:
            out.extend(src[ip:ip + t])
            ip += t
            t = src[ip]; ip += 1
            goto_match = True
        else:
            out.extend(src[ip:ip + t])
            ip += t
            t = src[ip]; ip += 1
            if t >= 16:
                goto_match = True
            else:
                m_pos = len(out) - (1 + 0x0800) - (t >> 2) - (src[ip] << 2)
                ip += 1
                copy_match(m_pos, 3)
                t = src[ip - 2] & 3
                if t == 0:
                    t = src[ip]; ip += 1
                    goto_match = False
                else:
                    out.extend(src[ip:ip + t])
                    ip += t
                    t = src[ip]; ip += 1
                    goto_match = True
    else:
        t = src[ip]; ip += 1
        goto_match = False

    while ip < n:
        if not goto_match:
            if t < 16:
                if t == 0:
                    while src[ip] == 0:
                        t += 255
                        ip += 1
                    t += 15 + src[ip]
                    ip += 1
                out.extend(src[ip:ip + t + 3])
                ip += t + 3
                t = src[ip]; ip += 1
                if t < 16:
                    m_pos = len(out) - (1 + 0x0800) - (t >> 2) - (src[ip] << 2)
                    ip += 1
                    copy_match(m_pos, 3)
                    t = src[ip - 2] & 3
                    if t:
                        out.extend(src[ip:ip + t])
                        ip += t
                    t = src[ip]; ip += 1
        goto_match = False
        while True:
            if t >= 64:
                m_pos = len(out) - 1 - ((t >> 2) & 7) - (src[ip] << 3)
                ip += 1
                m_len = (t >> 5) - 1 + 2
                copy_match(m_pos, m_len)
            elif t >= 32:
                m_len = t & 31
                if m_len == 0:
                    while src[ip] == 0:
                        m_len += 255
                        ip += 1
                    m_len += 31 + src[ip]
                    ip += 1
                m_pos = len(out) - 1 - ((src[ip] >> 2) + (src[ip + 1] << 6))
                ip += 2
                copy_match(m_pos, m_len + 2)
            elif t >= 16:
                m_pos = len(out) - ((t & 8) << 11)
                m_len = t & 7
                if m_len == 0:
                    while src[ip] == 0:
                        m_len += 255
                        ip += 1
                    m_len += 7 + src[ip]
                    ip += 1
                m_pos -= (src[ip] >> 2) + (src[ip + 1] << 6)
                ip += 2
                if m_pos == len(out):
                    return bytes(out)
                m_pos -= 0x4000
                copy_match(m_pos, m_len + 2)
            else:
                m_pos = len(out) - 1 - (t >> 2) - (src[ip] << 2)
                ip += 1
                copy_match(m_pos, 2)
            t = src[ip - 2] & 3
            if t == 0:
                if ip < n:
                    t = src[ip]; ip += 1
                break
            out.extend(src[ip:ip + t])
            ip += t
            if ip < n:
                t = src[ip]; ip += 1
    return bytes(out)


def read_fstring(buf: bytes, pos: int, e: str = '<') -> Tuple[str, int]:
    n = struct.unpack_from(e + 'i', buf, pos)[0]
    pos += 4
    if n > 0:
        return buf[pos:pos + n].rstrip(b'\x00').decode('latin1', 'replace'), pos + n
    if n < 0:
        return buf[pos:pos + (-n) * 2].decode('utf-16le', 'replace').rstrip('\x00'), pos + (-n) * 2
    return '', pos


def write_fstring(s: str) -> bytes:
    if not s:
        return struct.pack('<i', 0)
    b = s.encode('latin1', 'replace') + b'\x00'
    return struct.pack('<i', len(b)) + b


@dataclass
class UPKImport:
    class_pkg: Tuple[int, int]
    class_name: Tuple[int, int]
    outer_index: int
    object_name: Tuple[int, int]


@dataclass
class UPKExport:
    class_index: int
    super_index: int
    outer_index: int
    object_name: Tuple[int, int]
    archetype_index: int
    object_flags: int
    serial_size: int
    serial_offset: int
    export_flags: int
    has_pkg_data: int = 0
    net_objects: List[int] = field(default_factory=list)
    pkg_guid: bytes = b'\x00' * 16
    pkg_flags: int = 0
    data: bytes = b''
    bulk_patch_offsets: List[Tuple[int, int]] = field(default_factory=list)


class UPKPackage:
    def __init__(self):
        self.path: str = ''
        self.big_endian: bool = False
        self.file_ver: int = 846
        self.lic_ver: int = 181
        self.pre_folder_extra: bytes = b''   # 20 bytes in TFOC (between lv and TotalHeaderSize), 4 bytes in TWFC
        self.total_header_size: int = 0
        self.folder_name: str = 'None'
        self.pkg_flags: int = 0x008A0049
        self.extra_before_guid: bytes = b'\x00\x00\x00\x00'
        self.guid: bytes = b'\x00' * 16
        self.generations: List[Tuple[int, int, int]] = []
        self.engine_ver: int = 3428
        self.cooker_ver: int = 196
        self.comp_flags: int = 0
        self.post_chunks_extra: bytes = b''  # PackageSource(4) + AdditionalPackagesToCook + TextureAllocations etc.
        self.names: List[Tuple[str, int]] = []  # (name, flags_u64)
        self.imports: List[UPKImport] = []
        self.exports: List[UPKExport] = []
        self.depends_raw: bytes = b''
        self.name_to_idx: Dict[str, int] = {}

    def rebuild_name_index(self):
        self.name_to_idx = {n: i for i, (n, _) in enumerate(self.names)}

    def add_name(self, name: str, flags: int = 0x0007001000000000) -> int:
        idx = self.name_to_idx.get(name)
        if idx is not None:
            return idx
        idx = len(self.names)
        self.names.append((name, flags))
        self.name_to_idx[name] = idx
        return idx

    def obj_name(self, ref: int) -> str:
        if ref == 0:
            return 'None'
        if ref < 0:
            imp = self.imports[-ref - 1]
            return self.names[imp.object_name[0]][0]
        exp = self.exports[ref - 1]
        return self.names[exp.object_name[0]][0]

    def export_class_name(self, exp: UPKExport) -> str:
        if exp.class_index == 0:
            return 'Class'
        return self.obj_name(exp.class_index)

    def find_export(self, name: str, cls: Optional[str] = None, outer: Optional[int] = None) -> Optional[int]:
        for i, e in enumerate(self.exports):
            if self.names[e.object_name[0]][0] != name:
                continue
            if cls is not None and self.export_class_name(e) != cls:
                continue
            if outer is not None and e.outer_index != outer:
                continue
            return i + 1
        return None

    def find_import(self, name: str, cls: Optional[str] = None) -> Optional[int]:
        for i, imp in enumerate(self.imports):
            if self.names[imp.object_name[0]][0] != name:
                continue
            if cls is not None and self.names[imp.class_name[0]][0] != cls:
                continue
            return -(i + 1)
        return None

    def add_import(self, class_pkg: str, class_name: str, outer_index: int, obj_name: str, obj_num: int = 0) -> int:
        cp = (self.add_name(class_pkg), 0)
        cn = (self.add_name(class_name), 0)
        on = (self.add_name(obj_name), obj_num)
        for i, imp in enumerate(self.imports):
            if imp.class_pkg == cp and imp.class_name == cn and imp.outer_index == outer_index and imp.object_name == on:
                return -(i + 1)
        self.imports.append(UPKImport(cp, cn, outer_index, on))
        return -len(self.imports)

    def add_export(
        self,
        class_index: int,
        super_index: int,
        outer_index: int,
        obj_name: str,
        obj_num: int = 0,
        archetype_index: int = 0,
        object_flags: int = 0x000F000400000000,
        data: bytes = b'',
        export_flags: int = 0,
        bulk_patch_offsets: Optional[List[Tuple[int, int]]] = None,
    ) -> int:
        on = (self.add_name(obj_name), obj_num)
        exp = UPKExport(
            class_index=class_index,
            super_index=super_index,
            outer_index=outer_index,
            object_name=on,
            archetype_index=archetype_index,
            object_flags=object_flags,
            serial_size=0,
            serial_offset=0,
            export_flags=export_flags,
            data=data,
            bulk_patch_offsets=list(bulk_patch_offsets) if bulk_patch_offsets else [],
        )
        self.exports.append(exp)
        return len(self.exports)

    @classmethod
    def load(cls, path: str, load_export_data: bool = True) -> 'UPKPackage':
        pkg = cls()
        pkg.path = path
        with open(path, 'rb') as f:
            raw = f.read()

        magic = struct.unpack_from('<I', raw, 0)[0]
        if magic == UPK_MAGIC:
            be = False
        elif magic == UPK_MAGIC_BE:
            be = True
        else:
            raise ValueError(f'Invalid UPK magic {magic:#x} in {path}')

        pkg.big_endian = be
        e = '>' if be else '<'
        fv, lv = struct.unpack_from(e + 'HH', raw, 4)
        # Note: in BE TWFC DLC (ver 511/144), the two uint16s are swapped as (lv, fv)
        if be and fv < 200 and lv == 511:
            fv, lv = lv, fv
        pkg.file_ver, pkg.lic_ver = fv, lv

        needle = b'\x00\x00\x00\x05None\x00' if be else b'\x05\x00\x00\x00None\x00'
        idx = raw.find(needle, 8, 64)
        if idx < 0:
            raise ValueError(f'Could not locate FolderName "None" in {path}')
        # TotalHeaderSize is the 4 bytes immediately before FolderName
        pkg.pre_folder_extra = raw[8:idx - 4]
        pkg.total_header_size = struct.unpack_from(e + 'I', raw, idx - 4)[0]
        pkg.folder_name = 'None'
        pos = idx + len(needle)

        pkg.pkg_flags, ncnt, noff, ecnt, eoff, icnt, ioff, depoff = struct.unpack_from(e + '8I', raw, pos)
        pos += 32
        if fv >= 800:
            pkg.extra_before_guid = raw[pos:pos + 4]
            pos += 4
        pkg.guid = raw[pos:pos + 16]
        pos += 16
        gencnt = struct.unpack_from(e + 'I', raw, pos)[0]
        pos += 4
        pkg.generations = [struct.unpack_from(e + '3I', raw, pos + i * 12) for i in range(gencnt)]
        pos += gencnt * 12
        pkg.engine_ver, pkg.cooker_ver, pkg.comp_flags, chunk_cnt = struct.unpack_from(e + '4I', raw, pos)
        pos += 16

        chunks = [struct.unpack_from(e + '4I', raw, pos + i * 16) for i in range(chunk_cnt)]
        pos += chunk_cnt * 16

        if pkg.comp_flags == 0 or chunk_cnt == 0:
            pkg.post_chunks_extra = raw[pos:min(noff, ioff, eoff)] if min(noff, ioff, eoff) > pos else b''
            buf = raw
        else:
            # Capture any bytes between chunk table and first compressed chunk
            first_co = min(c[2] for c in chunks)
            pkg.post_chunks_extra = raw[pos:first_co] if first_co > pos else b''
            max_end = max(uo + us for uo, us, _, _ in chunks)
            out = bytearray(max_end)
            for uo, us, co, cs in chunks:
                cpos = co
                sig, blk_sz, comp_tot, uncomp_tot = struct.unpack_from(e + '4I', raw, cpos)
                cpos += 16
                if sig != UPK_MAGIC:
                    raise ValueError(f'Bad chunk sig {sig:#x} in {path}')
                nblk = (uncomp_tot + blk_sz - 1) // blk_sz
                blks = [struct.unpack_from(e + '2I', raw, cpos + i * 8) for i in range(nblk)]
                cpos += nblk * 8
                wo = uo
                for bcs, bus in blks:
                    cdata = raw[cpos:cpos + bcs]
                    if bcs == bus:
                        dec = cdata
                    elif pkg.comp_flags == 1:
                        dec = zlib.decompress(cdata)
                    elif pkg.comp_flags == 2:
                        dec = lzo1x_decompress_fast(cdata, bus)
                    else:
                        raise ValueError(f'Unsupported compression {pkg.comp_flags} in {path}')
                    out[wo:wo + len(dec)] = dec
                    wo += len(dec)
                    cpos += bcs
            buf = bytes(out)

        # Parse NameTable
        pos = noff
        for _ in range(ncnt):
            s, pos = read_fstring(buf, pos, e)
            fl = struct.unpack_from(e + 'Q', buf, pos)[0]
            pos += 8
            pkg.names.append((s, fl))
        pkg.rebuild_name_index()

        # Parse ImportTable
        pos = ioff
        for _ in range(icnt):
            cp, cpn, cn, cnn, outer, on, onn = struct.unpack_from(e + '7i', buf, pos)
            pos += 28
            pkg.imports.append(UPKImport((cp, cpn), (cn, cnn), outer, (on, onn)))

        # Parse ExportTable
        pos = eoff
        for _ in range(ecnt):
            cls_i, sup_i, out_i, on_i, on_n, arch_i, oflags, ssz, soff, eflags = struct.unpack_from(e + '6iQiiI', buf, pos)
            pos += 44
            b = buf[pos]
            pos += 1
            net_objs = []
            pguid = b'\x00' * 16
            pflags_e = 0
            if b != 0:
                nc = struct.unpack_from(e + 'i', buf, pos)[0]
                pos += 4
                net_objs = list(struct.unpack_from(e + f'{nc}i', buf, pos))
                pos += nc * 4
                pguid = buf[pos:pos + 16]
                pos += 16
                pflags_e = struct.unpack_from(e + 'I', buf, pos)[0]
                pos += 4
            data = buf[soff:soff + ssz] if (load_export_data and ssz > 0 and soff + ssz <= len(buf)) else b''
            pkg.exports.append(UPKExport(
                cls_i, sup_i, out_i, (on_i, on_n), arch_i, oflags, ssz, soff, eflags,
                b, net_objs, pguid, pflags_e, data
            ))

        # Preserve DependsTable (between depoff and total_header_size)
        if depoff and pkg.total_header_size > depoff and pkg.total_header_size <= len(buf):
            pkg.depends_raw = buf[depoff:pkg.total_header_size]
        else:
            pkg.depends_raw = struct.pack('<I', 0) * ecnt

        return pkg

    def save_tfoc(self, out_path: str, compress: bool = False) -> None:
        """
        Serialize this package as a valid TFOC Ver 846/181 Little-Endian .xxx file.
        When compress=False, writes an uncompressed package (fast & directly loaded by TFOC.exe).
        """
        # 1. Build NameTable
        name_blob = bytearray()
        for s, fl in self.names:
            name_blob.extend(write_fstring(s))
            name_blob.extend(struct.pack('<Q', fl))

        # 2. Build ImportTable
        imp_blob = bytearray()
        for imp in self.imports:
            imp_blob.extend(struct.pack('<7i',
                imp.class_pkg[0], imp.class_pkg[1],
                imp.class_name[0], imp.class_name[1],
                imp.outer_index,
                imp.object_name[0], imp.object_name[1]
            ))

        # 3. Compute exact header size (for uncompressed layout: summary + post_chunks_extra, then NameTable, ImportTable, ExportTable, DependsTable)
        def build_summary(tot_hdr, pflags, noff, eoff, ioff, depoff, comp_fl, chunks_blob):
            h = bytearray()
            h.extend(struct.pack('<IHH', UPK_MAGIC, 846, 181))
            extra = self.pre_folder_extra if len(self.pre_folder_extra) == 20 else (
                b'\x00\x00\x00\x00\xb5\x00\x00\x00\xae\x00\x00\x00\xa9\x00\x00\x00\xfc\xae\x15\x50'
            )
            h.extend(extra)
            h.extend(struct.pack('<I', tot_hdr))
            h.extend(write_fstring(self.folder_name))
            h.extend(struct.pack('<8I', pflags, len(self.names), noff, len(self.exports), eoff, len(self.imports), ioff, depoff))
            h.extend(self.extra_before_guid if len(self.extra_before_guid) == 4 else b'\x00\x00\x00\x00')
            h.extend(self.guid if len(self.guid) == 16 else b'\x00' * 16)
            gens = self.generations if self.generations else [(len(self.exports), len(self.names), 0)]
            h.extend(struct.pack('<I', len(gens)))
            for g in gens:
                h.extend(struct.pack('<3I', g[0], g[1], g[2]))
            h.extend(struct.pack('<4I', self.engine_ver, self.cooker_ver, comp_fl, len(chunks_blob) // 16))
            h.extend(chunks_blob)
            h.extend(self.post_chunks_extra)
            return bytes(h)

        # Place NameTable/ImportTable/ExportTable/DependsTable at the END of the file
        # so every existing donor export keeps its EXACT original SerialOffset (preserving all internal FUntypedBulkData offsets!).
        dummy_hdr = build_summary(0, self.pkg_flags & ~PKG_STORE_COMPRESSED, 0, 0, 0, 0, 0, b'')
        first_exp_off = min((ex.serial_offset for ex in self.exports if ex.serial_offset > 0), default=len(dummy_hdr))
        if first_exp_off < len(dummy_hdr):
            first_exp_off = len(dummy_hdr)

        # Build body buffer starting at offset 0 (header reserved up to first_exp_off)
        max_existing_end = first_exp_off
        for ex in self.exports:
            if ex.serial_offset >= first_exp_off and ex.serial_size == len(ex.data):
                end = ex.serial_offset + len(ex.data)
                if end > max_existing_end:
                    max_existing_end = end

        body = bytearray(max_existing_end)
        append_cursor = max_existing_end
        for ex in self.exports:
            if ex.serial_offset >= first_exp_off and ex.serial_size == len(ex.data) and not ex.bulk_patch_offsets:
                if ex.data:
                    body[ex.serial_offset:ex.serial_offset + len(ex.data)] = ex.data
            else:
                ex.serial_offset = append_cursor
                ex.serial_size = len(ex.data)
                if ex.data:
                    if ex.bulk_patch_offsets:
                        patched = bytearray(ex.data)
                        for field_rel, data_rel in ex.bulk_patch_offsets:
                            struct.pack_into('<i', patched, field_rel, ex.serial_offset + data_rel)
                        body.extend(patched)
                    else:
                        body.extend(ex.data)
                    append_cursor += len(ex.data)

        noff = len(body)
        body.extend(name_blob)
        ioff = len(body)
        body.extend(imp_blob)
        eoff = len(body)

        exp_blob = bytearray()
        for exp in self.exports:
            exp_blob.extend(struct.pack('<6iQiiI',
                exp.class_index, exp.super_index, exp.outer_index,
                exp.object_name[0], exp.object_name[1], exp.archetype_index,
                exp.object_flags, exp.serial_size, exp.serial_offset, exp.export_flags
            ))
            exp_blob.append(exp.has_pkg_data)
            if exp.has_pkg_data:
                exp_blob.extend(struct.pack('<i', len(exp.net_objects)))
                if exp.net_objects:
                    exp_blob.extend(struct.pack(f'<{len(exp.net_objects)}i', *exp.net_objects))
                exp_blob.extend(exp.pkg_guid)
                exp_blob.extend(struct.pack('<I', exp.pkg_flags))
        body.extend(exp_blob)

        depoff = len(body)
        need_dep = len(self.exports) * 4
        if len(self.depends_raw) >= need_dep:
            dep_blob = self.depends_raw[:need_dep]
        else:
            dep_blob = self.depends_raw + (b'\x00' * (need_dep - len(self.depends_raw)))
        body.extend(dep_blob)
        tot_hdr = first_exp_off

        pflags = (self.pkg_flags & ~PKG_STORE_COMPRESSED)
        final_hdr = build_summary(tot_hdr, pflags, noff, eoff, ioff, depoff, 0, b'')
        body[0:len(final_hdr)] = final_hdr

        os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
        with open(out_path, 'wb') as f:
            f.write(body)
