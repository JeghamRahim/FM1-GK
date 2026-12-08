# Groove Keystone: the boot-loop guard's download mode (app/board/gk_guard.c) in a built firmware.
# Finds what the guard looks for in the firmware's code (the instructions that load UPDATA_BEG and the
# "usb_update_mode" string, then the PMU reset), and checks it is exactly one place: the engine's
# nvram_set_boot_state, from the link map.     python3 tests/gk/guard_check.py build/dx7/sdk.elf build/dx7/sdk.map
import re, struct, sys
elf, mapfile = sys.argv[1], sys.argv[2]
d = open(elf, 'rb').read()
shoff, = struct.unpack_from('<I', d, 0x20); shentsize, shnum, shstrndx = struct.unpack_from('<HHH', d, 0x2e)
secs = [struct.unpack_from('<IIIIIIIIII', d, shoff + i * shentsize) for i in range(shnum)]
names = secs[shstrndx]
name = lambda s: d[names[4] + s[0]:].split(b'\0')[0].decode()
text = next(s for s in secs if name(s) == '.text')
mp = open(mapfile).read()
sym = lambda n: int(re.search(r'^\s+0x([0-9a-f]+)\s+' + re.escape(n) + r'\b', mp, re.M).group(1), 16)
updata = sym('UPDATA_BEG')
fn = re.search(r'^nvram_set_boot_state:|\.text\.nvram_set_boot_state\s*\n?\s*0x([0-9a-f]+)', mp, re.M)
base, body = text[3], d[text[4]:text[4] + text[5]]
tail = bytes([0x10, 0x8f, 0x12, 0x07, 0x82, 0x07, 0x68, 0x20, 0x41, 0x24, 0x42, 0x21, 0x43, 0x21, 0x80, 0xff])
found = []
for i in range(0, len(body) - 28, 2):
    p = body[i:i + 28]
    if p[:2] != b'\xc0\xff' or struct.unpack_from('<I', p, 2)[0] != updata or p[6:8] != b'\xc1\xff' or p[12:] != tail: continue
    s = struct.unpack_from('<I', p, 8)[0] - base
    if 0 <= s and body[s:s + 16] == b'usb_update_mode\0': found.append(base + i)
want = int(fn.group(1), 16) if fn and fn.group(1) else None
ok = len(found) == 1 and (want is None or found[0] == want)
print('guard: download mode at %s (nvram_set_boot_state %s): %s' % ([hex(a) for a in found], hex(want) if want else '?', 'ok' if ok else 'NOT FOUND ONCE'))
# the free-heap reading: the guard takes the allocator's state from malloc's first instructions (cd ff + address)
symtab = next(s for s in secs if s[1] == 2); strtab = secs[symtab[6]]
syms = {}
for o in range(symtab[4], symtab[4] + symtab[5], 16):
    nm, val, size, info = struct.unpack_from('<IIIB', d, o)
    syms.setdefault(d[strtab[4] + nm:].split(b'\0')[0].decode('latin1'), val)
m = syms.get('malloc'); gm = syms.get('_gm_'); got = None
if m is not None:
    code = body[m - base:m - base + 64]
    for i in range(0, 64, 2):
        if code[i:i + 2] == b'\xcd\xff': got = struct.unpack_from('<I', code, i + 2)[0]; break
heap_ok = gm is not None and got == gm
print('guard: heap state read at %s (_gm_ %s): %s' % (hex(got) if got else None, hex(gm) if gm else None, 'ok' if heap_ok else 'WRONG'))
sys.exit(0 if ok and heap_ok else 1)
