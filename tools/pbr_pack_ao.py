#!/usr/bin/env python3
"""Copy baked AO maps (generated/aomaps/...) from a published baked AO pack into a PBR sidecar pack's
staging folder, so one download per game carries both (docs/pbr-texture-maps.md, "Packs").

The engine reads baked AO from generated/aomaps/<model path without extension>_s<surface>.tga in any
mounted pk4, so the maps keep their paths and bytes; nothing is re-baked.

  pbr_pack_ao.py --ao z_baked_ao.pk4 --dest STAGE
      every map in the pack (Quake 4: one game, one pack)

  pbr_pack_ao.py --ao z_baked_ao.pk4 --dest STAGE --chain base d3xp d3le --owner d3xp
      only the maps of models the OWNER folder's retail pk4s bring in (Doom 3 family: the merged AO
      pack covers all three games, the sidecar packs are one per game). A map belongs to the FIRST
      folder in the chain that ships its model, so a model Doom 3 and RoE both ship stays in Doom 3's
      pack and nothing is duplicated: RoE players install the Doom 3 pack too, LM players Doom 3's
      and RoE's. Maps whose model no folder ships are left out and counted.

Retail pk4s = every *.pk4 in the folder except z*.pk4 (DUDE's own packs and widescreen GUI mods).
Prints one summary line; exits 1 when nothing was copied.
"""
import argparse
import os
import re
import sys
import zipfile

PREFIX = "generated/aomaps/"
SURF = re.compile(r"_s\d+\.tga$", re.IGNORECASE)


def shipped_models(folder):
    """Model paths (lower case, no extension) in a game folder's retail pk4s."""
    models = set()
    for name in sorted(os.listdir(folder)):
        if not name.lower().endswith(".pk4") or name.lower().startswith("z"):
            continue
        with zipfile.ZipFile(os.path.join(folder, name)) as z:
            for n in z.namelist():
                if n.lower().startswith("models/") and "." in n.rsplit("/", 1)[-1]:
                    models.add(n.lower().rsplit(".", 1)[0])
    return models


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ao", required=True, help="the baked AO pack (pk4)")
    ap.add_argument("--dest", required=True, help="staging folder; maps land in DEST/generated/aomaps/...")
    ap.add_argument("--chain", nargs="+", metavar="FOLDER", help="game folders in mount order (base first)")
    ap.add_argument("--owner", help="the folder of the pack being built (one of --chain)")
    args = ap.parse_args()
    if bool(args.chain) != bool(args.owner):
        ap.error("--chain and --owner go together")
    owner = None
    if args.chain:
        chain = [os.path.realpath(f) for f in args.chain]
        owner = os.path.realpath(args.owner)
        if owner not in chain:
            ap.error(f"--owner {args.owner} is not in --chain")
        shipped = [(f, shipped_models(f)) for f in chain if os.path.isdir(f)]

    with zipfile.ZipFile(args.ao) as z:
        maps = [n for n in z.namelist() if n.lower().startswith(PREFIX) and n.lower().endswith(".tga")]
        taken = unowned = 0
        for n in maps:
            if owner:
                stem = SURF.sub("", n[len(PREFIX):]).lower()
                first = next((f for f, models in shipped if stem in models), None)
                if first is None:
                    unowned += 1
                    continue
                if first != owner:
                    continue
            out = os.path.join(args.dest, n)
            os.makedirs(os.path.dirname(out), exist_ok=True)
            with open(out, "wb") as f:
                f.write(z.read(n))
            taken += 1
    note = f", {unowned} left out (no game folder ships the model)" if unowned else ""
    print(f"baked AO: {taken} of {len(maps)} maps from {os.path.basename(args.ao)}{note}")
    return 0 if taken else 1


if __name__ == "__main__":
    sys.exit(main())
