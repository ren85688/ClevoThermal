"""Applies the PawnIO conversion patches to a ClevoFanControl Windows cfc.exe.

Patches:
  1. UTF-16 "WinRing0x64.sys" (the driver the exe insists on finding) -> "cfc.exe"
     so the file-existence check passes without shipping the vulnerable driver.
  2. The portio init sequence
         mov r8d, 0xf003f ; xor edx,edx ; xor ecx,ecx ; call [OpenSCManagerW]
     becomes a NULL SCM handle, which makes the code take its "service
     unavailable" branch and go straight to loading the DLL.
  3. The user-visible backend name "WinRing0x64" -> "PawnIO" (probe dialog),
     NUL padded in place.
  4. The DLL name "WinRing0x64.dll" -> "PawnIO64.dll" (UTF-16 constant and the
     ASCII fragments in the error messages, space padded), so the package does
     not ship anything called WinRing0.
  5. The inline construction of the global std::string g_backend in
     portio::init:
         movabs rax, "WinRing0" ; mov [rdx],rax ; mov dword [rdx+7], "0x64"
         ...
         mov qword [g_backend+8], 11
         mov qword [rsp+0x100], 11        ; string_view length passed to the logger
     The immediates and both length fields become "PawnIO" / 6, so the log lines
     read "port I/O ready through PawnIO" and "control started (PawnIO backend)"
     while the program's "simulation" backend still prints correctly.

Usage: apply_pawnio.py <cfc.exe> [--check]
"""
import re
import sys

PATTERN = bytes([0x41, 0xB8, 0x3F, 0x00, 0x0F, 0x00, 0x31, 0xD2, 0x31, 0xC9, 0xFF, 0x15])
NEW_CALL = bytes([0x31, 0xC0, 0x90, 0x90, 0x90, 0x90])

BACKEND_MOVABS = (b'\x48\xb8WinRing0'
                  b'\x48\x89\x02'
                  b'\xc7\x42\x07\x30\x78\x36\x34')
SIZE_RIP = re.compile(rb'\x48\xc7\x05....\x0b\x00\x00\x00', re.S)
SIZE_RSP = re.compile(rb'\x48\xc7\x84\x24....\x0b\x00\x00\x00', re.S)


def main(path, check_only):
    data = bytearray(open(path, 'rb').read())
    changed = False

    ksys = 'WinRing0x64.sys'.encode('utf-16le') + b'\x00\x00'
    hits = [m.start() for m in re.finditer(re.escape(ksys), data)]
    print(f'kSysName hits: {[hex(h) for h in hits]}')
    if len(hits) == 1 and not check_only:
        new = 'cfc.exe'.encode('utf-16le')
        off = hits[0]
        data[off:off + len(ksys)] = new + b'\x00' * (len(ksys) - len(new))
        changed = True

    hits = [m.start() for m in re.finditer(re.escape(PATTERN), data)]
    print(f'OpenSCManager sequence hits: {[hex(h) for h in hits]}')
    if len(hits) == 1 and not check_only:
        # The pattern ends with "ff 15" (call [rip+disp32]); replace the whole
        # 6-byte call with "xor eax,eax" + 4 nops.
        off = hits[0] + len(PATTERN) - 2
        data[off:off + 6] = NEW_CALL
        changed = True

    hits = [m.start() for m in re.finditer(re.escape(b'WinRing0x64\x00'), data)]
    print(f'display name hits: {[hex(h) for h in hits]}')
    if not check_only:
        for off in hits:
            data[off:off + 12] = b'PawnIO' + b'\x00' * 6
            changed = True

    kdll = 'WinRing0x64.dll'.encode('utf-16le') + b'\x00\x00'
    hits = [m.start() for m in re.finditer(re.escape(kdll), data)]
    print(f'kDllName hits: {[hex(h) for h in hits]}')
    if len(hits) == 1 and not check_only:
        new = 'PawnIO64.dll'.encode('utf-16le')
        off = hits[0]
        data[off:off + len(kdll)] = new + b'\x00' * (len(kdll) - len(new))
        changed = True

    hits = [m.start() for m in re.finditer(re.escape(b'WinRing0x64.dll'), data)]
    print(f'ASCII dll name hits: {[hex(h) for h in hits]}')
    if not check_only:
        for off in hits:
            data[off:off + 15] = b'PawnIO64.dll   '  # same length, space padded
            changed = True

    off = data.find(BACKEND_MOVABS)
    print(f'g_backend movabs: {hex(off) if off >= 0 else "absent"}')
    if off >= 0 and not check_only:
        data[off + 2:off + 10] = b'PawnIO\x00\x00'
        data[off + 16:off + 20] = b'\x00\x00\x00\x00'
        window = bytes(data[off:off + 0x200])
        for rx, name, imm_at in ((SIZE_RIP, 'g_backend size', 7),
                                 (SIZE_RSP, 'string_view size', 8)):
            ms = list(rx.finditer(window))
            print(f'  {name}: {len(ms)} hit(s)')
            if len(ms) == 1:
                pos = off + ms[0].start() + imm_at
                data[pos:pos + 4] = b'\x06\x00\x00\x00'
        changed = True

    if check_only:
        print('check only, nothing written')
        return 0
    if changed:
        open(path, 'wb').write(data)
        print(f'patched {path}')
    return 0


if __name__ == '__main__':
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    main(args[0], '--check' in sys.argv)
