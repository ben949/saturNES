#!/usr/bin/env python3
"""Build GAMES.PAK: every .nes file given, named by its file name, and the
Famicom Disk System's disks and BIOS, found here by itself (the Makefile
passes roms/*.nes only): roms/*.fds, and bios/disksys.rom (the BIOS
dump, 8 KB: without it the disks are left out).

Layout (big-endian):
  0   "NESPAK2\\0"
  8   u32 count
  12  u32 offset of the FDS BIOS (8 KB; 0: none)
  16  count x 112-byte entries: name[48] (NUL-terminated), u32 offset,
      u32 size, u32 crc32, u32 kind (0 cartridge, 1 FDS disk), save_key[48]
      (the name save files are named after; older versions' display name)
  ROM data, each starting on a 2048-byte sector boundary.

Usage: mkpack.py out.pak [--name "file.nes=display name"] rom.nes ...
"""
import glob, hashlib, os, re, struct, sys, zlib

SECTOR = 2048
MAX_GAMES = 200        # the game list's size: the same as MAX_GAMES in main.c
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

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FDS_SIDE = 65500

def fds_disk(data):
    """The number of sides of an .fds image (with or without its 16-byte
    "FDS" header), or 0 if it is not one."""
    body = data[16:] if data[:4] == b"FDS\x1a" else data
    if len(body) < FDS_SIDE or body[0] != 1 or body[1:15] != b"*NINTENDO-HVC*":
        return 0
    return len(body) // FDS_SIDE

def main(argv):
    out, rest, names = argv[0], argv[1:], {}
    roms = []
    i = 0
    while i < len(rest):
        if rest[i] == "--name":
            k, v = rest[i + 1].split("=", 1)
            names[k] = v
            i += 2
            continue
        roms.append(rest[i])
        i += 1
    games = []
    for p in roms:
        data = open(p, "rb").read()
        if data[:4] != b"NES\x1a":
            print("skipping (not an iNES file):", p)
            continue
        games.append((names.get(p.rsplit("/", 1)[-1]) or tidy(p), data, legacy_name(p), 0))
    # the Famicom Disk System: the BIOS, then the disks (none without it)
    bios = None
    bios_path = os.path.join(ROOT, "bios", "disksys.rom")
    disks = sorted(glob.glob(os.path.join(ROOT, "roms", "*.fds")))
    if os.path.isfile(bios_path):
        bios = open(bios_path, "rb").read()
        if len(bios) != 0x2000:
            print("skipping the FDS BIOS (not 8 KB):", bios_path)
            bios = None
    if disks and bios is None:
        print("FDS disks left out: no BIOS at bios/disksys.rom")
        disks = []
    for p in disks:
        data = open(p, "rb").read()
        sides = fds_disk(data)
        if not sides:
            print("skipping (not an FDS disk image):", p)
            continue
        # (its own save files: "Super Mario Bros. 2" is a cartridge too)
        games.append((names.get(p.rsplit("/", 1)[-1]) or tidy(p), data, legacy_name(p)[:43] + " fds", 1))
    if len(games) > MAX_GAMES:
        fds = sum(g[3] for g in games)
        sys.exit("error: too many games: %d (%d cartridge, %d disk), but the game list holds %d.\n"
                 "Take at least %d out of roms/ and run make again."
                 % (len(games), len(games) - fds, fds, MAX_GAMES, len(games) - MAX_GAMES))
    games.sort(key=lambda g: g[0])
    header = 16 + 112 * len(games)
    off = (header + SECTOR - 1) // SECTOR * SECTOR
    entries, blobs = b"", b""
    for name, data, key, kind in games:
        entries += struct.pack(">48sIIII48s", name.encode()[:47], off, len(data),
                               zlib.crc32(data) & 0xFFFFFFFF, kind, key.encode()[:47])
        pad = (len(data) + SECTOR - 1) // SECTOR * SECTOR - len(data)
        blobs += data + b"\0" * pad
        off += len(data) + pad
    bios_off = 0
    if bios is not None and any(g[3] == 1 for g in games):
        bios_off = off
        blobs += bios + b"\0" * ((len(bios) + SECTOR - 1) // SECTOR * SECTOR - len(bios))
        off += (len(bios) + SECTOR - 1) // SECTOR * SECTOR
    head = b"NESPAK2\0" + struct.pack(">II", len(games), bios_off) + entries
    head += b"\0" * ((len(head) + SECTOR - 1) // SECTOR * SECTOR - len(head))
    open(out, "wb").write(head + blobs)
    for name, data, key, kind in games:
        print("  %-40s %7d bytes%s" % (name, len(data), "  (FDS)" if kind else ""))
    if bios_off:
        print("  FDS BIOS (MD5 %s)" % hashlib.md5(bios).hexdigest())

if __name__ == "__main__":
    main(sys.argv[1:])
