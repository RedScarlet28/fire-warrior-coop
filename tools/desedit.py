# desedit.py - writes a co-op copy of a campaign level descriptor (.des).
# The original file is only read. Output goes to CoopMod\levels\<level>.des; the proxy
# (dinput8.dll) serves that copy instead of Data\levels\<level>\<level>.des in network games.
#
# Adds what the MP maps have and campaign levels lack:
#   - Player001..Player00<n-1>: clones of the type-7 "Player" actor record (MP maps carry 8)
#   - MP Spawn 1..n: type-189 cMPSpawnPoint records (48 bytes) placed around the campaign
#     player's start position, facing the same way
# New records are appended after the last record so existing record indices do not move.
# New strings go at the end of the string table; records hold string-table offsets, not file
# offsets, so only the header's records offset changes.
#
# .des layout (see desdump.py): u32 ver=1, u32 strtab_off=0x10, u32 records_off, u32 count;
# record = u32 type, u16 size, u16 flags, payload.
#   type 7   (actor, 112 bytes): +8 name, +0x10 x y z, +0x24 yaw (deg), +0x50 weapon, ...
#   type 189 (MP spawn, 48 bytes): +8 name, +0xC -1, +0x10 x y z, +0x1C 1.0, +0x20 0,
#            +0x24 yaw (deg), +0x28 0, +0x2C 1.0   (layout copied from M_DM1.des)
#
# Usage: python -I desedit.py <game folder> <level> [players=8] [spacing=1.5]
import os, struct, sys, math

game, level = sys.argv[1], sys.argv[2]
players = int(sys.argv[3]) if len(sys.argv) > 3 else 8   # MP maps have 8 player actors
spacing = float(sys.argv[4]) if len(sys.argv) > 4 else 1.5
src = os.path.join(game, 'Data', 'levels', level, level + '.des')
out_dir = os.path.join(game, 'CoopMod', 'levels')
dst = os.path.join(out_dir, level + '.des')

d = open(src, 'rb').read()
ver, so, ro, cnt = struct.unpack_from('<4I', d, 0)
assert ver == 1 and so == 0x10, 'unexpected .des header'
strtab = bytearray(d[so:ro])
records = []
o = ro
for i in range(cnt):
    t, sz = struct.unpack_from('<IH', d, o)
    records.append(bytearray(d[o:o + sz]))
    o += sz
assert o == len(d), 'records do not end at end of file'

def s(off):
    e = strtab.find(b'\0', off)
    return strtab[off:e].decode('latin1')

# string table: strings may be followed by zero padding; append after the last non-zero byte
end = len(strtab)
while end > 0 and strtab[end - 1] == 0:
    end -= 1
end += 1                                   # keep the last string's terminator
new_strings = bytearray()
def add_string(text):
    existing = strtab.find(b'\0' + text.encode('latin1') + b'\0')
    if existing >= 0:
        return existing + 1
    off = end + len(new_strings)
    new_strings.extend(text.encode('latin1') + b'\0')
    return off

names = {}
for i, r in enumerate(records):
    t = struct.unpack_from('<I', r, 0)[0]
    if t in (7, 189):
        names.setdefault(t, {})[s(struct.unpack_from('<I', r, 8)[0])] = i
player_idx = names.get(7, {}).get('Player')
if player_idx is None:
    sys.exit('no type-7 "Player" record in %s' % src)
if 189 in names:
    sys.exit('%s already has MP spawn points: %s' % (src, sorted(names[189])))
player = records[player_idx]
px, py, pz = struct.unpack_from('<3f', player, 0x10)
yaw = struct.unpack_from('<f', player, 0x24)[0]
print('Player record #%d at (%.2f, %.2f, %.2f) yaw %.1f, weapon %s, base %s' % (
    player_idx, px, py, pz, yaw, s(struct.unpack_from('<I', player, 0x50)[0]),
    s(struct.unpack_from('<I', player, 0x6c)[0])))

added = []
for k in range(1, players):
    name = 'Player%03d' % k
    if name in names.get(7, {}):
        continue
    r = bytearray(player)
    struct.pack_into('<I', r, 8, add_string(name))
    added.append(r)
    print('+ type 7   %s (clone of Player)' % name)

# spawn points: a row across the facing direction, centred on the campaign start
rad = math.radians(yaw)
side = (math.cos(rad), -math.sin(rad))     # perpendicular to the facing in the x/z plane
for k in range(players):
    lateral = (k - (players - 1) / 2.0) * spacing
    x, z = px + side[0] * lateral, pz + side[1] * lateral
    r = bytearray(48)
    struct.pack_into('<IHH', r, 0, 189, 48, 1)
    struct.pack_into('<Ii3ff f f f f', r, 8, add_string('MP Spawn %d' % (k + 1)), -1,
                     x, py, z, 1.0, 0.0, yaw, 0.0, 1.0)
    added.append(r)
    print('+ type 189 MP Spawn %d at (%.2f, %.2f, %.2f) yaw %.1f' % (k + 1, x, py, z, yaw))

# rebuild: header, string table (+ new strings, padded to 16), records (+ appended)
tab = bytearray(strtab[:end]) + new_strings
tab += bytes((-(so + len(tab))) % 16)
if len(tab) < len(strtab):                 # never shrink the original table
    tab += bytes(len(strtab) - len(tab))
new_ro = so + len(tab)
# The loader walks each record type as one contiguous block (first record of the type, then
# while the type repeats; e.g. 0x44B207), so records appended after the end are never created.
# Network games also give net player N the N-th type-7 actor (FUN_00450420: actor index ==
# local net slot), and MP maps list only player actors. So: the type-7 block becomes
# [Player, Player001.., the campaign actors in their original order]; type-189 spawn points
# are a new block at the end. Records after the type-7 block shift by the number of clones.
clones = [r for r in added if struct.unpack_from('<I', r, 0)[0] == 7]
spawns = [r for r in added if struct.unpack_from('<I', r, 0)[0] != 7]
actor_idx = [i for i, r in enumerate(records) if struct.unpack_from('<I', r, 0)[0] == 7]
first7, last7 = actor_idx[0], actor_idx[-1]
assert actor_idx == list(range(first7, last7 + 1)), 'type-7 records are not one block'
block = [records[player_idx]] + clones + [records[i] for i in actor_idx if i != player_idx]
allrec = records[:first7] + block + records[last7 + 1:] + spawns
print('type-7 block #%d..#%d: Player + %d clones moved to the front; records after it shift by %d'
      % (first7, last7, len(clones), len(clones)))
# map new index -> source record, for the self-check
srcmap = list(range(first7)) + [player_idx] + [('c', k) for k in range(len(clones))] +          [i for i in actor_idx if i != player_idx] + list(range(last7 + 1, cnt)) +          [('s', k) for k in range(len(spawns))]
body = b''.join(bytes(r) for r in allrec)
outd = struct.pack('<4I', ver, so, new_ro, cnt + len(added)) + bytes(tab) + body

# self-check: re-parse and confirm every original record is byte-identical
ver2, so2, ro2, cnt2 = struct.unpack_from('<4I', outd, 0)
o = ro2
for i in range(cnt2):
    t, sz = struct.unpack_from('<IH', outd, o)
    src_i = srcmap[i]
    if isinstance(src_i, int):
        assert outd[o:o + sz] == records[src_i], 'record %d changed' % i
    else:
        assert outd[o:o + sz] == (clones if src_i[0] == 'c' else spawns)[src_i[1]], 'added %d' % i
    o += sz
assert o == len(outd)
assert outd[so2:so2 + end] == strtab[:end], 'original strings changed'

os.makedirs(out_dir, exist_ok=True)
open(dst, 'wb').write(outd)
print('wrote %s: %d records (+%d), records offset 0x%x -> 0x%x' % (dst, cnt2, len(added), ro, new_ro))
