#!/usr/bin/env python3
"""DUDE PBR material classifier for Prey (2006) (docs/pbr-materials.md, docs/prey-port.md P7).

Reads every material of a retail Prey install straight from its pk4s (base/*.pk4, a later pk4
wins per file, the last definition of a name wins as in pbr_classify.py), gives each LIT one a
class of the shared PBR vocabulary (tools/pbr_classes.py) and writes the table the renderer
loads when it runs Prey:

    prey/base/pbr/pbr_materials.cfg      "<name> * * <class> * *   # (provenance)"

installed as ~/.local/share/dude/prey/base/pbr/pbr_materials.cfg (Prey's own user folder: its
game folder is named base/ like Doom 3's, so nothing of it may go into Doom 3's base/pbr).
Every row is class-tagged with '*' numbers, so it tracks its class's live "@cat" preset; the
preset rows start from Doom 3's tuning (Prey's art was made for the same renderer) and are kept
when the table is regenerated, as are rows tagged "baked from live overrides".

Signals, strongest first (each row's comment says which one decided):
  1. heads and eyes under models/ (a word starting with head/face, eye/teeth): skin / eyes;
     blood, gore and gibs anywhere: flesh
  2. the material's own matter_* keyword (Human Head's impact type, on 2,700 of 3,400 lit
     materials), refined by its name: matter_metal is the default impact sound and sits on
     painted panels as often as on bare steel, so the name decides bare (solidmetal), painted
     (hollowmetal), rusted (rust), Sphere biotech (monstermetal: a metal-sounding surface
     whose name is organic) or bone / chitin plating (armor); a name that plainly says another material (wood, glass, tile,
     rock, cloth...) wins over matter_metal. matter_flesh / stone / wood / glass / tile /
     cardboard / liquid / pipe are deliberate and stand (stone split by name)
  3. name words alone (most hits wins, ties by family order)
  4. folder priors (textures/organic_* flesh, textures/tech_* painted metal, ...)
Lit materials no signal reaches are appended commented out, ready to edit; weapons
(viewmodels), decals, particles, effects and editor surfaces get no row, as in the Doom 3 and
Quake 4 tables.

Usage:
    python3 tools/pbr_classify_prey.py                       # PREYDIR or the usual install paths
    python3 tools/pbr_classify_prey.py --preydir /path/to/Prey --out /tmp/prey_table.cfg
"""

import argparse
import math
import os
import re
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, HERE)
from pbr_classes import CLASS_ORDER, split_stone  # noqa: E402  the shared class vocabulary
from pbr_classify import strip_comments, iter_materials  # noqa: E402  the .mtr reader

DEFAULT_OUT = os.path.join(REPO, "prey", "base", "pbr", "pbr_materials.cfg")
PRESET_SOURCE = os.path.join(REPO, "base", "pbr", "pbr_materials.cfg")	# Doom 3's @cat tuning

# Prey's impact types -> class ("metal" is refined by the name, below)
MATTER = {
    "matter_metal": "metal", "matter_altmetal": "metal", "matter_pipe": "pipe",
    "matter_flesh": "flesh", "matter_stone": "stone", "matter_wood": "wood",
    "matter_glass": "glass", "matter_cardboard": "cardboard", "matter_tile": "ceramic",
    "matter_liquid": "water",
}

# name word families: (exact words, substrings for compounds). Order = tie-break priority.
FAMILIES = (
    ("glass",        ({"lens", "bottle", "bottles", "window", "windows", "beerbottle"},
                      {"glass", "crystal"})),
    ("water",        ({"water"}, {"liquid"})),
    ("rubber",       ({"rubber", "tire", "tires", "tyre", "hose", "sponge", "foam"}, set())),
    ("plastic",      ({"vinyl", "plastic"}, set())),
    ("cloth",        ({"cloth", "rug", "shirt", "pants", "jeans", "jacket", "blanket", "flag"},
                      {"fabric", "canvas", "curtain", "carpet", "leather", "mattress"})),
    ("cardboard",    (set(), {"cardboard", "carton", "paper"})),
    ("wood",         ({"wood", "log", "logs", "bark", "plank", "planks", "branch", "stick"},
                      {"wooden", "timber"})),
    # glazed: porcelain fixtures and tile (the Cherokee village's clay pots are unglazed: stone, below)
    ("ceramic",      ({"tile", "tiles", "toilet", "sink", "urinal"},
                      {"ceramic", "porcelain", "ceilingtile", "floortile", "walltile"})),
    ("stone",        ({"rock", "rocks", "sand", "dirt", "mud", "cliff", "cave", "stone", "brick",
                       "cement", "adobe", "clay", "asteroid", "earth", "ground", "pebble", "pot", "pottery"},
                      {"concrete", "marble", "plaster", "asphalt", "gravel", "boulder", "granite",
                       "darkrock", "cobble"})),
    # the Sphere's living architecture: flesh, gut, bone and chitin walls, goo
    ("flesh",        ({"org", "meat", "vein", "veins", "gut", "guts", "gak", "ooze", "bone",
                       "bones", "chitin", "neuron", "cilia", "brain", "heart", "belly", "muscle",
                       "skin", "orgwall", "orgwallb", "abdowall", "abdowallb", "shellwall"},
                      {"organic", "flesh", "tissue", "wound", "tongue", "intestin", "sinew", "insect",
                       "membrane", "tendon", "orglight", "orgtrim", "bonewall", "bonetrim",
                       "chitin", "gakdrip", "fleshy"})),
    # Sphere biotech: metal grown or fused with the organic
    ("monstermetal", ({"bio", "harv", "harvwall"},
                      {"biotech", "biomech", "harvester", "harvwall"})),
    ("rust",         (set(), {"rust", "oxid", "corro"})),
    # bare metal at the surface
    ("solidmetal",   ({"iron", "copper", "brass", "tin", "pipe", "pipes", "hpipe", "grate",
                       "grates", "mesh", "vent", "vents", "duct", "rail", "railing", "bolt",
                       "rivet", "tread", "wire", "wires", "chain", "chains", "cage", "strut",
                       "struts", "girder", "keg", "beertap", "tap"},
                      {"metal", "steel", "chrome", "aluminum", "grating", "girder"})),
    # painted / coated tech: the Sphere's and Earth's machinery, panelling and doors
    ("hollowmetal",  ({"tech", "panel", "panels", "hull", "tank", "plate", "plates", "mech",
                       "server", "hatch", "door", "doors", "console", "machine", "locker",
                       "elevator", "circuit", "shuttle", "truck", "car", "droid"},
                      {"techpanel", "techwall", "techtrim", "techfloor", "techlight",
                       "techdoor", "circuitwall", "machine", "locker", "elevator", "console"})),
)
FAMILY_ORDER = {f: i for i, (f, _) in enumerate(FAMILIES)}
METALS = ("solidmetal", "hollowmetal", "rust", "monstermetal")
# hard organic shells: a matter_metal one (it rings when hit) is natural plating - armor, mostly
# dielectric with a slight sheen - not metal; tagged flesh or untagged, it stays flesh
HARD_ORGANIC = ("bone", "chitin", "shell", "scale")

# textures/<dir> priors, used when neither a matter keyword nor a name word decides
TEXTURE_PRIORS = {
    "organic_wall": "flesh", "organic_trim": "flesh", "organic_floor": "flesh",
    "organic_light": "flesh",
    "tech_wall": "hollowmetal", "tech_trim": "hollowmetal", "tech_floor": "hollowmetal",
    "tech_light": "hollowmetal", "tech_door": "hollowmetal", "biolab": "hollowmetal",
    "harvesters": "monstermetal", "feedingtower": "monstermetal", "keepers": "monstermetal",
    "dreamworld": "rock", "lota": "rock",
}
# models/<dir> and models/mapobjects/<dir> priors
MODEL_PRIORS = {"monsters": "flesh", "characters": "flesh"}
MAPOBJECT_PRIORS = {"lota": "rock", "skybox": "rock", "gibs": "flesh"}

# namespaces that never take a PBR row
SKIP_TEXTURE_DIRS = {"sfx", "particles", "decals", "skies", "sky", "common", "gui", "guis",
                     "special", "editor", "fogs", "lights", "shaderdemos"}
SKIP_TOP = {"textures", "models"}	# anything outside textures/ and models/ is out of scope

WORD_SPLIT = re.compile(r"[/_.\-\s]+")
PATHISH = re.compile(r"[A-Za-z0-9_\-]+(?:/[A-Za-z0-9_.\-]+)+")
LIT_WORDS = ("diffusemap", "bumpmap", "specularmap")


def _words(sources):
    out = set()
    for src in sources:
        for w in WORD_SPLIT.split(src):
            w = re.sub(r"\d+", "", w)
            if len(w) > 1:
                out.add(w)
    return out


def words_of(name, body):
    """(the words of the material's own name, those of the image files its body names): leaf
    names only, digits dropped. Folders speak through the folder priors; environment cubemaps
    (env/roadhouseglass on a brass rail) say nothing about the surface and are left out."""
    body_str = " ".join(body).replace("(", " ").replace(")", " ").replace(",", " ")
    images = [p.lower() for p in PATHISH.findall(body_str) if not p.lower().startswith("env/")]
    return _words([name.split("/")[-1]]), _words([p.split("/")[-1] for p in images])


def lit_image_words(body):
    """the words of the images the material is lit with: diffusemap / bumpmap / specularmap at its top level, and
    the maps of its stages blended as one of those. An overlay stage (fodder's glowing eyes, fodder_eyes.tga under
    "blend add") says nothing about the surface it is drawn over."""
    toks = [t for t in body]
    low = [t.lower() for t in toks]
    paths, depth, stage = [], 0, []
    for i, t in enumerate(low):
        if t == "{":
            depth += 1
            stage = []
        elif t == "}":
            if depth > 0 and "blend" in stage:
                j = stage.index("blend")
                if j + 1 < len(stage) and stage[j + 1] in LIT_WORDS:
                    paths += [stage[k + 1] for k in range(len(stage) - 1) if stage[k] == "map"]
            depth = max(0, depth - 1)
            stage = []
        elif depth > 0:
            stage.append(t)
        elif t in LIT_WORDS and i + 1 < len(low):
            paths.append(low[i + 1])
    body_str = " ".join(paths).replace("(", " ").replace(")", " ").replace(",", " ")
    images = [q for q in PATHISH.findall(body_str) if not q.startswith("env/")]
    return _words([q.split("/")[-1] for q in images])


def specular_exp_roughness(body):
    """-> (roughness, exponent) from the material's specularExp, or (None, None).
    Retail lights a specular map as pow(N.H, exponent) * brightness (exponent 22, brightness 1.4 unless the stage's
    "specularExp <exponent>, <brightness>" says otherwise; openPREY docs/dev/retail-prey-decl-audit.md). The exponent
    becomes the row's roughness: the Blinn-Phong exponent n as GGX alpha = sqrt(2 / (n + 2)), perceptual roughness
    sqrt(alpha) (22 -> 0.54, 100 -> 0.37, 400 -> 0.27). Only a stage of the normal lighting counts, not a
    shaderLevel one (dropped, decision 3). The brightness stays the class's: Human Head raised it as they tightened
    the highlight, keeping about the same light."""
    low = [t.lower() for t in body]
    depth, stage = 0, []
    for t in low:
        if t == "{":
            depth += 1
            stage = []
        elif t == "}":
            if depth > 0 and "specularexp" in stage and not any(x.startswith("shaderlevel") for x in stage):
                j = stage.index("specularexp")
                if j + 1 < len(stage) and "specularmap" in stage:
                    try:
                        n = float(stage[j + 1].rstrip(","))
                    except ValueError:
                        n = None
                    if n is not None and n > 0:
                        return round(math.sqrt(math.sqrt(2.0 / (n + 2.0))), 3), n
            depth = max(0, depth - 1)
            stage = []
        elif depth > 0:
            stage.append(t)
    return None, None


def name_family(words):
    """-> (family, hits) for the name words, or (None, 0)"""
    best, best_hits = None, 0
    for fam, (exact, subs) in FAMILIES:
        hits = len(words & exact)
        for w in words - exact:
            if fam == "hollowmetal" and ("biotech" in w or w.startswith("bio")):
                continue		# "biotech..." is the Sphere's, not painted panelling
            if any(s in w for s in subs):
                hits += 1
        if hits > best_hits:
            best, best_hits = fam, hits
    return best, best_hits


def stone_class(name):
    cls = split_stone(name)
    return cls


def classify(name, body):
    """-> (class, provenance) or (None, reason)"""
    parts = name.split("/")
    if parts[0] not in SKIP_TOP:
        return None, "out-of-scope"
    low_body = [t.lower() for t in body]
    if not any(t in LIT_WORDS for t in low_body):
        return None, "unlit"
    leaf_words, image_words = words_of(name, body)
    words = leaf_words | image_words

    if parts[0] == "models" and len(parts) > 1 and parts[1] == "weapons":
        return None, "skip-dir"		# viewmodels, bloodied ones too
    if any(t in name for t in ("blood", "gore", "gib")):
        return "flesh", "blood"
    if parts[0] == "textures" and len(parts) > 1 and parts[1] in SKIP_TEXTURE_DIRS:
        return None, "skip-dir"

    matter = next((t for t in low_body if t in MATTER), None)
    mcls = MATTER.get(matter)

    if parts[0] == "models":
        # the name and the lit images only (lit_image_words): not an overlay drawn over the surface
        surface_words = leaf_words | lit_image_words(body)
        if any(w.startswith(("eye", "teeth", "tongue")) for w in surface_words) and mcls not in ("metal", "solidmetal", "glass"):
            return "eyes", "name: eyes"
        if any(w.startswith(("head", "face")) for w in surface_words) and mcls not in ("metal", "solidmetal", "glass"):
            return "skin", "name: head"

    # the material's own name first; its images' names only when the name says nothing
    fam, hits = name_family(leaf_words)
    if fam is None:
        fam, hits = name_family(image_words)

    if mcls == "pipe":
        # an impact sound like matter_metal's: bare metal, unless the name plainly says another material
        if fam is not None and fam not in METALS and fam not in ("flesh", "monstermetal"):
            return (stone_class(name) if fam == "stone" else fam), "name over %s" % matter
        return "solidmetal", matter
    if mcls == "metal":
        if fam in METALS:
            return fam, "%s + name: %s" % (matter, fam)
        if fam == "flesh" and any(any(s in w for s in HARD_ORGANIC) for w in words):
            return "armor", "%s + name: bone / chitin" % matter
        if fam == "flesh":
            return "monstermetal", "%s + organic name" % matter
        if fam == "stone":
            return stone_class(name), "name over %s" % matter
        if fam is not None:
            return fam, "name over %s" % matter
        prior = folder_prior(parts)
        if prior in METALS:
            return prior, "%s + folder" % matter
        if prior == "flesh":
            return "monstermetal", "%s + organic folder" % matter
        return "hollowmetal", matter
    if mcls == "stone":
        if fam == "ceramic":
            return "ceramic", "%s + name: tile" % matter
        return stone_class(name), matter
    if mcls is not None:
        return mcls, matter

    if fam == "stone":
        return stone_class(name), "name"
    if fam is not None:
        return fam, "name"
    prior = folder_prior(parts)
    if prior == "stone":
        return stone_class(name), "folder"
    if prior is not None:
        return prior, "folder"
    return None, "unclassified"


def folder_prior(parts):
    if parts[0] == "textures" and len(parts) > 1:
        return TEXTURE_PRIORS.get(parts[1])
    if parts[0] == "models" and len(parts) > 2 and parts[1] == "mapobjects":
        return MAPOBJECT_PRIORS.get(parts[2])
    if parts[0] == "models" and len(parts) > 1:
        return MODEL_PRIORS.get(parts[1])
    return None


def find_prey(arg):
    cands = [arg] if arg else []
    if os.environ.get("PREYDIR"):
        cands.append(os.environ["PREYDIR"])
    cands += ["/mnt/linux-data/Games/Prey", os.path.expanduser("~/Games/Prey"),
              os.path.expanduser("~/GOG Games/Prey")]
    for c in cands:
        if c and os.path.isfile(os.path.join(c, "base", "pak000.pk4")):
            return c
    sys.exit("no Prey install found (a folder with base/pak000.pk4): pass --preydir or set PREYDIR")


def load_mtr_text(base):
    files = {}
    for pk4 in sorted((f for f in os.listdir(base) if f.lower().endswith(".pk4")), key=str.lower):
        with zipfile.ZipFile(os.path.join(base, pk4)) as z:
            for entry in z.namelist():
                low = entry.lower()
                if low.startswith("materials/") and low.endswith(".mtr"):
                    files[low] = z.read(entry).decode("utf-8", "replace")	# a later pk4 wins
    return "\n".join(files[k] for k in sorted(files))


def read_kept(path):
    """@cat rows and hand-baked rows to carry over from an existing table"""
    cats, baked = [], []
    if os.path.isfile(path):
        for line in open(path, encoding="utf-8"):
            if line.startswith("@cat"):
                cats.append(line.rstrip("\n"))
            elif "baked from live overrides" in line and not line.startswith("#"):
                baked.append(line.rstrip("\n"))
    return cats, baked


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--preydir", default=None, help="the Prey install (the folder holding base/)")
    ap.add_argument("--out", default=DEFAULT_OUT)
    args = ap.parse_args()

    prey = find_prey(args.preydir)
    text = strip_comments(load_mtr_text(os.path.join(prey, "base")))
    entries, stats = {}, {}
    for name, body in iter_materials(text):
        cls, why = classify(name, body)
        if cls is None:
            entries.pop(name, None)
            stats[why] = stats.get(why, 0) + 1
            if why == "unclassified":
                entries[name] = (None, why)
        else:
            rough, exp = specular_exp_roughness(body)
            entries[name] = (cls, why, rough, exp)

    cats, baked = read_kept(args.out)
    if not cats:
        cats = [l for l in read_kept(PRESET_SOURCE)[0]]
        cat_src = "seeded from Doom 3's table (base/pbr/pbr_materials.cfg)"
    else:
        cat_src = "kept from the previous table"
    baked_names = {l.split()[0].lower() for l in baked}

    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    counts = {}
    with open(args.out, "w", encoding="utf-8") as f:
        f.write("# DUDE PBR material config for Prey (2006) (docs/pbr-materials.md) - the main table.\n#\n")
        f.write("# GENERATED by tools/pbr_classify_prey.py from the retail Prey pk4s (base/*.pk4). Regenerate with\n")
        f.write("#   python3 tools/pbr_classify_prey.py [--preydir /path/to/Prey]\n")
        f.write("# which rewrites this whole file (deterministic) but KEEPS the @cat preset rows and every row\n")
        f.write("# tagged \"baked from live overrides\". Installed as ~/.local/share/dude/prey/base/pbr/ (Prey's\n")
        f.write("# user folder: never Doom 3's base/pbr). Tune in-game with the material editor; fold the\n")
        f.write("# dude folder's pbr/pbr_overrides.cfg in with tools/pbr_bake_inplace.py --table <this file>.\n#\n")
        f.write("# Columns: <material> <metalness> <roughness> <class> <wetness> <env>; '*' = track the\n")
        f.write("# class's @cat preset. Classes: tools/pbr_classes.py. Each row says why (provenance):\n")
        f.write("#   matter_<t> (+ name ...)  Prey's own impact type, refined by the name\n")
        f.write("#   name / folder            the name's words / the folder alone\n")
        f.write("#   specularExp N            a roughness from retail's specular exponent (specular_exp_roughness)\n#\n")
        f.write("# @cat presets %s:\n" % cat_src)
        for c in cats:
            f.write(c + "\n")
        f.write("\n")
        if baked:
            f.write("# rows baked from live overrides (kept)\n")
            for l in baked:
                f.write(l + "\n")
            f.write("\n")
        unclassified = []
        spec_rows = 0
        for name in sorted(entries):
            if name in baked_names:
                continue
            cls, why = entries[name][:2]
            if cls is None:
                unclassified.append(name)
                continue
            counts[cls] = counts.get(cls, 0) + 1
            rough, exp = entries[name][2:] if len(entries[name]) > 2 else (None, None)
            if rough is not None:
                spec_rows += 1
                f.write("%-60s *  %.3f  %-13s *  *   # (%s; specularExp %g)\n" % (name, rough, cls, why, exp))
            else:
                f.write("%-60s *  *  %-13s *  *   # (%s)\n" % (name, cls, why))
        f.write("\n# lit materials no signal reaches (global defaults): set a class and uncomment\n")
        for name in unclassified:
            f.write("# %-58s *  *  none          *  *\n" % name)

    print("wrote %s: %d rows, %d unclassified (commented), %d with their roughness from specularExp"
          % (args.out, sum(counts.values()), len(unclassified), spec_rows))
    for cls in sorted(counts, key=lambda c: CLASS_ORDER.get(c, 99)):
        print("  %-14s %5d" % (cls, counts[cls]))
    print("  no row: %s" % ", ".join("%d %s" % (v, k) for k, v in sorted(stats.items()) if k != "unclassified"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
