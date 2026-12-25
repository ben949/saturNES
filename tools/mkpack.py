#!/usr/bin/env python3
"""Build GAMES.PAK: every game in roms/ and in the folders in it, as deep as
they go. The console's game list shows the same folders. Cartridge games are
.nes files, Famicom Disk System disks .fds files (these need the BIOS dump,
8 KB, at bios/disksys.rom: without it they are left out). There is no limit to
the number of games or folders, only the room on the disc.

Layout (big-endian, everything on a 2048-byte sector boundary):
  sector 0: "NESPAK3\\0"
  8   u32 number of entries (games and folders)
  12  u32 offset of the FDS BIOS (8 KB; 0: none)
  16  u32 number of entries in roms/ itself: these come first
  20  u32 offset of the save names
  24  u32 number of save names
  sector 1 on: the entries, 128 bytes each. Those of one folder are together,
  folders first, each kind by name:
      name[48] (NUL-terminated), u32 offset, u32 size, u32 crc32, u32 kind,
      save_key[48], u32 parent, 12 bytes unused
    kind 0 cartridge, 1 FDS disk, 2 folder
    a folder: offset = its first entry, size = how many it has, crc32 0
    save_key: the name save files are named after (older versions' display name)
    parent: the entry of the folder it is in (0xFFFFFFFF: roms/ itself)
  the save names, 64 bytes each: the save file's name without "NES" (12 bytes),
      u32 unused, the game's name (48 bytes). For the list of saves.
  ROM data, each file from a sector's start.

Usage: mkpack.py out.pak [--name "file.nes=display name"] [rom.nes ...]
The files given are only needed when they are outside roms/.
"""
import hashlib, os, re, struct, sys, zlib

SECTOR = 2048
ENTRY = 128
ROOT_FOLDER = 0xFFFFFFFF
CARTRIDGE, DISK, FOLDER = 0, 1, 2
DISC_MAX = 700 << 20    # an 80-minute CD: more may not work everywhere
REGIONS = r"(usa|europe|japan|world|u|e|j|jue|ue|prg\d|rev ?\w+|v\d+(\.\d+)?|!)"

def legacy_name(path):
    """The tidy lowercase name earlier versions showed. Save files are named
    after it, so saves made before keep working."""
    name = path.rsplit("/", 1)[-1].rsplit(".", 1)[0]
    name = re.sub(r"^[0-9a-f]{8}-", "", name)            # upload prefix
    name = re.sub(r"[\(\[][^\)\]]*[\)\]]", " ", name)      # (USA) [!] tags
    name = name.replace("__", ", ").replace("_", " ")
    name = " ".join(name.split())
    while True:
        m = re.fullmatch(r"(.*?)[\s,]+" + REGIONS, name, re.I)
        if not m:
            break
        name = m.group(1)
    name = name.strip(" ,-")
    m = re.fullmatch(r"(.*?),\s*(the|a|an)", name, re.I)   # "legend of zelda, the"
    if m:
        name = m.group(2) + " " + m.group(1)
    return name.lower()[:47]


def tidy(path):
    """The ROM's file name as given (without the .nes extension), exactly."""
    name = path.rsplit("/", 1)[-1]
    name = re.sub(r"^[0-9a-f]{8}-", "", name)            # upload prefix only
    if name.lower().endswith((".nes", ".fds")):
        name = name[:-4]
    return name[:47]


def raw(s):
    return s.encode("utf-8", "surrogateescape")[:47]


def save_name(key):
    """save_file_name() in save.c, without the "NES" in front."""
    h = 0
    for c in key:
        h = (h * 31 + c) & 0xFFFFFFFF
    if key[:4] == b"the ":
        key = key[4:]
    letters = [c for c in key.upper() if 48 <= c <= 57 or 65 <= c <= 90]
    return bytes(letters[:6]) + b"%02X" % (h & 0xFF)


ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ROMS = os.path.join(ROOT, "roms")
FDS_SIDE = 65500

def fds_disk(data):
    """The number of sides of an .fds image (with or without its 16-byte
    "FDS" header), or 0 if it is not one."""
    body = data[16:] if data[:4] == b"FDS\x1a" else data
    if len(body) < FDS_SIDE or body[0] != 1 or body[1:15] != b"*NINTENDO-HVC*":
        return 0
    return len(body) // FDS_SIDE


class Folder:
    def __init__(self, name, path):
        self.name, self.path = name, path
        self.folders, self.games = [], []
        self.first = self.index = 0

    def count(self):
        return len(self.folders) + len(self.games)


class Game:
    def __init__(self, path, name, key, kind, data):
        self.path, self.name, self.key, self.kind = path, raw(name), raw(key), kind
        self.size, self.crc = len(data), zlib.crc32(data) & 0xFFFFFFFF
        self.digest = hashlib.sha1(data).digest()
        self.offset = 0


def by_name(x):
    return (x.name.lower(), x.name)


def main(argv):
    out, rest, names = argv[0], argv[1:], {}
    extra = []
    i = 0
    while i < len(rest):
        if rest[i] == "--name":
            k, v = rest[i + 1].split("=", 1)
            names[k] = v
            i += 2
            continue
        # (what is in roms/ is found below; "roms/*.nes" itself comes when only
        # its folders have games)
        if os.path.isfile(rest[i]) and \
           not os.path.realpath(rest[i]).startswith(os.path.realpath(ROMS) + os.sep):
            extra.append(rest[i])
        i += 1

    bios = None
    bios_path = os.path.join(ROOT, "bios", "disksys.rom")
    if os.path.isfile(bios_path):
        bios = open(bios_path, "rb").read()
        if len(bios) != 0x2000:
            print("skipping the FDS BIOS (not 8 KB):", bios_path)
            bios = None
    left_out = [0]

    def add_game(folder, path):
        with open(path, "rb") as f:
            data = f.read()
        base = path.rsplit("/", 1)[-1]
        name, key = names.get(base) or tidy(path), legacy_name(path)
        if path.lower().endswith(".fds"):
            if bios is None:
                left_out[0] += 1
                return
            if not fds_disk(data):
                print("skipping (not an FDS disk image):", path)
                return
            # (its own save files: "Super Mario Bros. 2" is a cartridge too)
            folder.games.append(Game(path, name, key[:43] + " fds", DISK, data))
        elif data[:4] != b"NES\x1a":
            print("skipping (not an iNES file):", path)
        else:
            folder.games.append(Game(path, name, key, CARTRIDGE, data))

    def scan(folder, above):
        """Everything in folder.path; above: the folders it is in (a link back
        to one of them would never end)."""
        here = above + [os.path.realpath(folder.path)]
        for e in sorted(os.listdir(folder.path)):
            path = folder.path + "/" + e
            if e.startswith("."):
                continue
            if os.path.isdir(path):
                if os.path.realpath(path) in here:
                    print("skipping (a link to a folder it is in):", path)
                    continue
                sub = Folder(raw(e), path)
                scan(sub, here)
                if sub.count():
                    folder.folders.append(sub)
                else:
                    print("skipping (no games in this folder):", path)
            elif e.lower().endswith((".nes", ".fds")) and os.path.isfile(path):
                add_game(folder, path)
        folder.folders.sort(key=by_name)
        folder.games.sort(key=by_name)

    root = Folder(b"", ROMS)
    for p in extra:
        add_game(root, p)
    if os.path.isdir(ROMS):
        scan(root, [])
    if left_out[0]:
        print("%d FDS disk(s) left out: no BIOS at bios/disksys.rom" % left_out[0])

    # the folders one after the other: the entries of each are together
    order, total = [root], 0
    for f in order:
        f.first = total
        for k, sub in enumerate(f.folders):
            sub.index = total + k
        total += f.count()
        order += f.folders
    games = [g for f in order for g in f.games]

    # the save names: one line for each, though a game may be in two folders
    saves, clash = {}, []
    for g in games:
        s = save_name(g.key)
        if s not in saves:
            saves[s] = g
        elif (saves[s].key, saves[s].crc) != (g.key, g.crc):
            clash.append((saves[s], g))

    def up(n):
        return (n + SECTOR - 1) // SECTOR * SECTOR
    saves_at = SECTOR + up(total * ENTRY)
    off = saves_at + up(len(saves) * 64)
    placed, stored = {}, []
    for g in games:
        # (the same file in two folders is stored once: one game, one state)
        same = (g.digest, g.key, g.kind)
        if same not in placed:
            placed[same] = off
            stored.append(g)
            off += up(g.size)
        g.offset = placed[same]
    bios_off = 0
    if any(g.kind == DISK for g in games):
        bios_off = off
        off += up(len(bios))

    with open(out, "wb") as f:
        def fill():
            f.write(b"\0" * (up(f.tell()) - f.tell()))
        f.write(b"NESPAK3\0" + struct.pack(">IIIII", total, bios_off, root.count(),
                                            saves_at, len(saves)))
        fill()
        for d in order:
            parent = ROOT_FOLDER if d is root else d.index
            for s in d.folders:
                f.write(struct.pack(">48sIIII48sI12x", s.name, s.first, s.count(), 0,
                                    FOLDER, b"", parent))
            for g in d.games:
                f.write(struct.pack(">48sIIII48sI12x", g.name, g.offset, g.size, g.crc,
                                    g.kind, g.key, parent))
        fill()
        for s in sorted(saves):
            f.write(struct.pack(">12s4x48s", s, saves[s].name))
        fill()
        for g in stored:
            with open(g.path, "rb") as r:
                data = r.read()
            if len(data) != g.size:
                sys.exit("error: this file changed while the pack was made: " + g.path)
            f.write(data)
            fill()
        if bios_off:
            f.write(bios)
            fill()

    def show(s):
        return s.decode("utf-8", "replace")

    def listing(d, depth):
        for s in d.folders:
            print("  " * depth + show(s.name) + "/")
            listing(s, depth + 1)
        for g in d.games:
            print("  " * depth + "%-40s %7d bytes%s"
                  % (show(g.name), g.size, "  (FDS)" if g.kind == DISK else ""))
    listing(root, 1)
    print("  %d games, %d folders, %.1f MB" % (len(games), len(order) - 1, off / 1048576.0))
    if bios_off:
        print("  FDS BIOS (MD5 %s)" % hashlib.md5(bios).hexdigest())
    if clash:
        print("warning: %d pair(s) of games have the same save file: playing one overwrites the\n"
              "  saves and state of the other. To keep both, change one file's name (outside\n"
              "  of brackets; its old saves then stay behind under the old name):" % len(clash))
        for a, b in clash[:20]:
            print("    %s\n      and %s" % (show(a.name), show(b.name)))
        if len(clash) > 20:
            print("    ... and %d more" % (len(clash) - 20))
    if off > DISC_MAX:
        print("warning: %.0f MB of games are more than a CD holds (700 MB): it may not work"
              % (off / 1048576.0))

if __name__ == "__main__":
    main(sys.argv[1:])
