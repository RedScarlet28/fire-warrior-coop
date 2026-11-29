# Writes <game>\FireWarrior_coop.exe = FireWarrior.exe + co-op patches.
# The original FireWarrior.exe is never modified. Every patch checks the original bytes first.
# Usage: python -I make_patched_exe.py <game folder> [--splitscreen] [--out <exe name>]
import hashlib, struct, sys, os

game = sys.argv[1]
args = sys.argv[2:]
src = os.path.join(game, 'FireWarrior.exe')
dst = os.path.join(game, args[args.index('--out') + 1] if '--out' in args else 'FireWarrior_coop.exe')
EXPECTED_SHA256 = '31ab1bad278cf953e5eedce18b25a4a12683ce23c540e37873e5c2968f9dc3b2'
BASE = 0x400000

d = bytearray(open(src, 'rb').read())
if hashlib.sha256(d).hexdigest() != EXPECTED_SHA256:
    sys.exit('FireWarrior.exe is not the analysed GOG build; patch addresses would be wrong.')

pe = struct.unpack_from('<I', d, 0x3c)[0]
sec = pe + 24 + struct.unpack_from('<H', d, pe + 20)[0]
secs = [struct.unpack_from('<8sIIII', d, sec + i * 40) for i in range(struct.unpack_from('<H', d, pe + 6)[0])]
def off(va):
    if BASE <= va < BASE + 0x1000:
        return va - BASE                      # PE header
    for name, vsize, rva, rsize, raw in secs:
        if rva <= va - BASE < rva + rsize:
            return raw + va - BASE - rva
    raise ValueError(hex(va))
def u32(va): return struct.unpack_from('<I', d, off(va))[0]

def patch(va, old, new, why, quiet=False):
    o = off(va)
    if bytes(d[o:o + len(old)]) != old:
        sys.exit('unexpected bytes at 0x%x (%s): %s' % (va, why, d[o:o + len(old)].hex()))
    d[o:o + len(new)] = new
    if not quiet:
        print('patched 0x%x  %s -> %s  %s' % (va, old.hex(), new.hex(), why))

# --- 1. DEP fix: retire the removed-DRM call stubs ------------------------------------
# 91 API calls go through a stub (0x400140 in the PE header, or its copy at 0x401000).
# The stub finds its return address in a table at 0x40093C (entries 8 bytes apart, walked
# downwards: [ret] at A, import slot at A-4) and jumps to that import. The exe is
# NX_COMPAT, so executing the header copy is a DEP violation (crash at 0x400140, e.g. in the
# "connecting" window proc 0x42DCE0). Each call site is pointed at a "jmp [import]" thunk in
# the zero-filled RWX section .iexvkk (0x7E3000). Same semantics as the stub, no header code.
CAVE = 0x7e3000
assert bytes(d[off(CAVE):off(CAVE) + 0x1000]) == bytes(0x1000), 'code cave is not empty'
thunks, cave_next, sites = {}, CAVE, 0
a = 0x40093c
while u32(a) != 0:
    ret, slot = u32(a), u32(a - 4)
    site = ret - 5
    o = off(site)
    tgt = site + 5 + struct.unpack_from('<i', d, o + 1)[0]
    if d[o] != 0xe8 or tgt not in (0x400140, 0x401000):
        sys.exit('stub table entry 0x%x: site 0x%x is not a call to the stub' % (a, site))
    if slot not in thunks:
        thunks[slot] = cave_next
        patch(cave_next, bytes(8), b'\xff\x25' + struct.pack('<I', slot) + b'\xcc\xcc', 'thunk', quiet=True)
        cave_next += 8
    rel = thunks[slot] - (site + 5)
    patch(site, bytes(d[o:o + 5]), b'\xe8' + struct.pack('<i', rel), 'stub call', quiet=True)
    sites += 1
    a -= 8
print('DEP fix: %d stub calls -> %d import thunks at 0x%x-0x%x' % (sites, len(thunks), CAVE, cave_next))
# no call to either stub may remain in .text
name, vsize, rva, rsize, raw = secs[0]
left = [BASE + rva + i - raw for i in range(raw, raw + rsize - 5) if d[i] == 0xe8 and
        BASE + rva + i - raw + 5 + struct.unpack_from('<i', d, i + 1)[0] in (0x400140, 0x401000)]
if left:
    sys.exit('stub calls not in table: %s' % [hex(x) for x in left])

# --- 2. client binds any free local port ------------------------------------------------
# FUN_004feb00 creates the game socket as sprintf(":%d", netgame+0x14) (0x4FEB7F). -port only
# sets the port the client connects TO (0x42D964), so a client on the same PC as the host
# tried to bind the host's port and quit. In boot mode 10 (-client) bind ":0" instead.
CLIENT_CAVE = 0x7e3200
site, back = 0x4feb7f, 0x4feb8a
cave = (b'\x8b\x55\x14'                              # mov edx,[ebp+14h]
        b'\x83\x3d\xd0\xe8\x7b\x00\x0a'              # cmp dword [7BE8D0h],10 (boot mode -client)
        b'\x75\x02'                                  # jne +2
        b'\x33\xd2'                                  # xor edx,edx  -> port 0
        b'\x52'                                      # push edx
        b'\x8d\x84\x24\x98\x00\x00\x00')             # lea eax,[esp+98h]
cave += b'\xe9' + struct.pack('<i', back - (CLIENT_CAVE + len(cave) + 5))
patch(CLIENT_CAVE, bytes(len(cave)), cave, 'client local-port cave')
patch(site, bytes.fromhex('8b5514528d842498000000'),
      b'\xe9' + struct.pack('<i', CLIENT_CAVE - (site + 5)) + b'\x90' * 6, '-client binds :0')

# --- 3. allow a second copy on the same PC -----------------------------------------------
# FUN_00401800 (startup): FindWindowExA(0,0,"Heracles","Fire Warrior"); if a game window
# exists it focuses it and calls _exit(0). No arguments, cdecl -> ret at entry skips it.
patch(0x401800, b'\x81\xec', b'\xc3\xec', 'skip single-instance check')

# --- 4. -client skips GameSpy NAT negotiation ------------------------------------------
# FUN_00501040 (-client) queues a NAT negotiation (cookie, callback 0x4FE2B0). FUN_005016d0
# then calls NNBeginNegotiation (0x517BE0, cdecl: socket, cookie, index, progress, complete,
# entry), which needs natneg1/2.gamespy.com (offline): it times out and calls a NULL
# callback (crash at eip=0). In boot mode 10 the cave reports instant success instead:
# FUN_005015f0(0, socket, &sockaddr_in{AF_INET, htons(-port), inet_addr(-client ip)}, entry),
# which dequeues the entry and calls 0x4FE2B0 -> FUN_00500680 (gt2 connect to that address).
NN_CAVE = 0x7e3240
cave = bytearray()
cave += b'\x83\x3d\xd0\xe8\x7b\x00\x0a'                 # cmp dword [7BE8D0h],10
cave += b'\x74\x05'                                     # je client
cave += b'\xe9' + struct.pack('<i', 0x517be0 - (NN_CAVE + len(cave) + 5))   # jmp original
cave += b'\x83\xec\x10'                                 # client: sub esp,10h (sockaddr_in)
cave += b'\x66\xc7\x04\x24\x02\x00'                     # mov word [esp],AF_INET
cave += b'\x0f\xb7\x05\x74\xfc\x69\x00'                 # movzx eax,word [69FC74h] (-port)
cave += b'\x86\xc4'                                     # xchg ah,al (htons)
cave += b'\x66\x89\x44\x24\x02'                         # mov [esp+2],ax
cave += b'\xff\x35\x28\x44\x71\x00'                     # push dword [714428h] (-client ip string)
cave += b'\xff\x15\xf0\x02\x65\x00'                     # call [inet_addr]
cave += b'\x89\x44\x24\x04'                             # mov [esp+4],eax
cave += b'\xc7\x44\x24\x08\x00\x00\x00\x00'             # mov dword [esp+8],0
cave += b'\xc7\x44\x24\x0c\x00\x00\x00\x00'             # mov dword [esp+0Ch],0
cave += b'\x8b\xc4'                                     # mov eax,esp
cave += b'\xff\x74\x24\x28'                             # push dword [esp+28h] (entry)
cave += b'\x50'                                         # push eax (sockaddr_in*)
cave += b'\xff\x74\x24\x1c'                             # push dword [esp+1Ch] (socket)
cave += b'\x6a\x00'                                     # push 0 (success)
cave += b'\xe8' + struct.pack('<i', 0x5015f0 - (NN_CAVE + len(cave) + 5))   # call 0x5015F0
cave += b'\x83\xc4\x20'                                 # add esp,20h
cave += b'\x33\xc0'                                     # xor eax,eax
cave += b'\xc3'                                         # ret
patch(NN_CAVE, bytes(len(cave)), bytes(cave), 'natneg bypass cave')
patch(0x50170c, b'\xe8' + struct.pack('<i', 0x517be0 - 0x501711),
      b'\xe8' + struct.pack('<i', NN_CAVE - 0x501711), '-client: no GameSpy NAT negotiation')

# --- 5. split-screen fixes (only with --splitscreen; that route is parked) --------------
if '--splitscreen' in args:
    # "ss_hud" texture is not shipped on PC -> point the 3 name pointers at "h_hud3".
    ss_hud = struct.pack('<I', 0x67a6f8)
    h_hud3 = bytes(d[off(0x6a4e0c):off(0x6a4e0c) + 4])
    for va in (0x6a4e44, 0x6a4e60, 0x6a4e7c):
        patch(va, ss_hud, h_hud3, 'ss_hud -> h_hud3 texture name')
    # gun-arm loader: split-screen keeps campaign gun arms (MP_ arms exist for 8 weapons only).
    patch(0x49936e, b'\x75\x12', b'\xeb\x12', 'split-screen uses campaign gun arms')

open(dst, 'wb').write(d)
print('wrote', dst)
