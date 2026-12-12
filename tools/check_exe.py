"""Fails when a built exe could load a DLL planted in its folder (often Downloads), or has grown past a size limit.

Windows takes KnownDLLs and API sets (api-ms-win-crt-*) from System32 only. It reads the import table itself, because
the standalone exe carries other programs whose import names are in the file too.
Usage: python tools/check_exe.py canvas-led.exe [max KB]
"""
import os, struct, sys, winreg

def imports(b):
    pe = struct.unpack_from("<I", b, 0x3C)[0]
    assert b[pe:pe + 4] == b"PE\0\0" and struct.unpack_from("<H", b, pe + 24)[0] == 0x20B, "not a 64-bit exe"
    nsec, opt = struct.unpack_from("<H", b, pe + 6)[0], struct.unpack_from("<H", b, pe + 20)[0]
    secs = [struct.unpack_from("<4I", b, pe + 24 + opt + 40 * i + 8) for i in range(nsec)]   # virtual size, address, raw size, offset
    at = lambda rva: next(rva - va + off for vs, va, rs, off in secs if va <= rva < va + max(vs, rs))
    assert not struct.unpack_from("<I", b, pe + 24 + 112 + 8 * 13)[0], "delay-loaded DLLs are not checked here"
    d = at(struct.unpack_from("<I", b, pe + 24 + 112 + 8)[0])
    while name := struct.unpack_from("<I", b, d + 12)[0]:
        n = at(name); yield b[n:b.index(b"\0", n)].decode().lower(); d += 20

exe, limit = sys.argv[1], float(sys.argv[2]) if len(sys.argv) > 2 else 1e9
with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet\Control\Session Manager\KnownDLLs") as k:
    known = {str(winreg.EnumValue(k, i)[1]).lower() for i in range(winreg.QueryInfoKey(k)[1])}
with open(exe, "rb") as f: dlls = list(imports(f.read()))
kb = os.path.getsize(exe) / 1024
print(f"{exe}: {kb:.0f} KB, imports {' '.join(dlls)}")
bad = [d for d in dlls if d not in known and not d.startswith("api-ms-win-crt-")]
if bad or not dlls: sys.exit(f"FAIL: not a KnownDLL or a C runtime API set: {bad or 'no imports found'}")
if kb > limit: sys.exit(f"FAIL: {kb:.0f} KB is over the limit of {limit:.0f} KB")
