"""Writes the running TFOC.exe's image (decrypted by the Steam stub) as a PE file dumpbin can disassemble.
Usage: python -I codedump.py <out.exe>
Then: dumpbin /nologo /disasm /range:<va>,<va> <out.exe> (VAs: the base the game ran at, 0xBD0000, + rva).
Read-only on the game process."""
import ctypes as C, ctypes.wintypes as W, struct, sys

k32 = C.WinDLL('kernel32', use_last_error=True)
k32.OpenProcess.restype = W.HANDLE
k32.CreateToolhelp32Snapshot.restype = W.HANDLE


class PROCESSENTRY32W(C.Structure):
    _fields_ = [('dwSize', W.DWORD), ('cntUsage', W.DWORD), ('th32ProcessID', W.DWORD),
                ('th32DefaultHeapID', C.c_void_p), ('th32ModuleID', W.DWORD), ('cntThreads', W.DWORD),
                ('th32ParentProcessID', W.DWORD), ('pcPriClassBase', C.c_long), ('dwFlags', W.DWORD),
                ('szExeFile', C.c_wchar * 260)]


class MODULEENTRY32W(C.Structure):
    _fields_ = [('dwSize', W.DWORD), ('th32ModuleID', W.DWORD), ('th32ProcessID', W.DWORD),
                ('GlblcntUsage', W.DWORD), ('ProccntUsage', W.DWORD), ('modBaseAddr', C.c_void_p),
                ('modBaseSize', W.DWORD), ('hModule', W.HMODULE), ('szModule', C.c_wchar * 256),
                ('szExePath', C.c_wchar * 260)]


def find_pid(name):
    snap = k32.CreateToolhelp32Snapshot(2, 0)
    e = PROCESSENTRY32W(); e.dwSize = C.sizeof(e)
    ok = k32.Process32FirstW(snap, C.byref(e))
    while ok:
        if e.szExeFile.lower() == name.lower():
            k32.CloseHandle(snap); return e.th32ProcessID
        ok = k32.Process32NextW(snap, C.byref(e))
    k32.CloseHandle(snap); return None


def main_module(pid, name):
    snap = k32.CreateToolhelp32Snapshot(0x18, pid)
    m = MODULEENTRY32W(); m.dwSize = C.sizeof(m)
    ok = k32.Module32FirstW(snap, C.byref(m))
    while ok:
        if m.szModule.lower() == name.lower():
            k32.CloseHandle(snap); return m.modBaseAddr, m.modBaseSize
        ok = k32.Module32NextW(snap, C.byref(m))
    k32.CloseHandle(snap); return None, None


def main():
    pid = find_pid('TFOC.exe')
    if not pid: sys.exit('TFOC.exe is not running')
    base, size = main_module(pid, 'TFOC.exe')
    h = k32.OpenProcess(0x410, False, pid)
    img = bytearray(size)
    page = 0x1000
    got = C.c_size_t()
    buf = C.create_string_buffer(page)
    for o in range(0, size, page):
        if k32.ReadProcessMemory(h, C.c_void_p(base + o), buf, page, C.byref(got)):
            img[o:o + page] = buf.raw
    k32.CloseHandle(h)
    pe = struct.unpack_from('<I', img, 0x3C)[0]
    nsec = struct.unpack_from('<H', img, pe + 6)[0]
    optsz = struct.unpack_from('<H', img, pe + 20)[0]
    struct.pack_into('<I', img, pe + 24 + 60, page)               # FileAlignment
    sec = pe + 24 + optsz
    for i in range(nsec):
        s = sec + i * 40
        vsize, va = struct.unpack_from('<II', img, s + 8)
        struct.pack_into('<II', img, s + 16, (vsize + page - 1) & ~(page - 1), va)   # raw data = the image itself
    open(sys.argv[1], 'wb').write(img)
    print('base %08X size %X, %d sections -> %s' % (base, size, nsec, sys.argv[1]))


main()
