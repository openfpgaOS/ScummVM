#!/usr/bin/env python3
"""build_comi_iso.py -- join the two CDs of The Curse of Monkey Island in one image.

The port cannot swap discs, so comi.iso has to hold the files of both CDs. The
engine looks files up by name, so they all go into the root of the new image.
Files that are on both CDs are taken once; the script stops if they differ.
Installers and other files the game does not read are left out.

Usage:
  build_comi_iso.py <disc 1> <disc 2> [-o comi.iso]

Each disc is an ISO image (2048-byte sectors) or a folder: a mounted CD, or for
the Steam and GOG versions the game's folder given twice.
"""
import sys
sys.dont_write_bytecode = True

import argparse
import hashlib
import os
import shutil
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lib_iso9660

NEEDED = ["COMI.LA0", "COMI.LA1", "COMI.LA2", "LANGUAGE.TAB", "OPENING.SAN", "FONT0.NUT",
          "MUSDISK1.BUN", "MUSDISK2.BUN", "VOXDISK1.BUN", "VOXDISK2.BUN"]


def wanted(name):
    n = name.upper()
    return n.startswith("COMI.LA") or n == "LANGUAGE.TAB" or n.endswith((".SAN", ".NUT", ".BUN"))


def digest(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.digest()


def files_of(disc, tmp):
    """Yield (NAME, path) for the game files of an image or folder."""
    if os.path.isdir(disc):
        for root, _, names in os.walk(disc):
            for n in names:
                if wanted(n):
                    yield n.upper(), os.path.join(root, n)
        return
    try:
        entries = lib_iso9660.read_iso(disc)
    except ValueError as e:
        sys.exit("ERROR: %s (a raw .bin image has to be converted to .iso first)" % e)
    with open(disc, "rb") as f:
        for e in entries:
            if not wanted(e["name"]):
                continue
            path = os.path.join(tmp, e["path"].replace("/", "_"))
            f.seek(e["lba"] * lib_iso9660.SECTOR)
            left = e["size"]
            with open(path, "wb") as o:
                while left:
                    chunk = f.read(min(1 << 20, left))
                    if not chunk:
                        sys.exit("ERROR: %s ends inside %s" % (disc, e["path"]))
                    o.write(chunk)
                    left -= len(chunk)
            yield e["name"].upper(), path


def main():
    ap = argparse.ArgumentParser(description="Join both CDs of The Curse of Monkey Island in one image.")
    ap.add_argument("disc1")
    ap.add_argument("disc2")
    ap.add_argument("-o", "--out", default="comi.iso")
    a = ap.parse_args()
    for d in (a.disc1, a.disc2):
        if not os.path.exists(d):
            sys.exit("ERROR: %s does not exist" % d)
        if os.path.exists(a.out) and os.path.samefile(d, a.out):
            sys.exit("ERROR: the new image would overwrite %s" % d)
    tmp = tempfile.mkdtemp(prefix="comi-", dir=os.path.dirname(os.path.abspath(a.out)))
    try:
        found = {}
        for i, disc in enumerate((a.disc1, a.disc2)):
            sub = os.path.join(tmp, str(i))
            os.mkdir(sub)
            for name, path in files_of(disc, sub):
                if name not in found:
                    found[name] = path
                elif (os.path.getsize(path) != os.path.getsize(found[name])
                      or digest(path) != digest(found[name])):
                    sys.exit("ERROR: %s differs between the discs; are both from the same edition?" % name)
        missing = [n for n in NEEDED if n not in found]
        if missing:
            sys.exit("ERROR: not found: %s" % ", ".join(missing))
        lib_iso9660.build_iso(a.out, sorted(found.items()), volid="COMI")
        print("wrote %s: %d files, %d bytes" % (a.out, len(found), os.path.getsize(a.out)))
    finally:
        shutil.rmtree(tmp)


if __name__ == "__main__":
    main()
