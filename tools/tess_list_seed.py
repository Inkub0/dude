#!/usr/bin/env python3
"""DUDE tessellation hard list: seed, check and fold (docs/tessellation.md "Hard list").

The renderer tessellates a surface only when its material is named in a tess/*.cfg list (and the
entity is an animated md5 model). This tool writes those lists from the retail pk4s, and it is the
ONLY place the old guesswork survives: the engine used to decide at runtime from the model's folder
(monsters/, characters/, chars/, heads/, lipsync/) and a list of skip words, which smoothed rigid
things that happen to live in those folders (issue #38: Quake 4's air-defense cannon, RoE's locker).

    seed   Collect every material of every md5 mesh the old folder rule admitted (plus the materials
           skins swap onto them), classify each one and write the list. Organic classes (skin, flesh
           in the PBR table) are listed; rigid classes, unlit and GUI materials, and the old skip
           words are written commented out with the reason ("# - name  (reason)"); anything else is
           written "#? name  (class)" for a hand decision. The written file is then curated by hand
           and becomes the source of truth: seed refuses to overwrite it without --force.
    check  Report candidate materials the list does not mention at all (neither listed nor commented
           out), e.g. after new content lands. Exit status 1 when there are any.
    fold   Fold the in-game edits (tessListAdd / tessListRemove write <dude folder>/<game>/tess/user.cfg)
           into a shipped list: an added name is listed (uncommenting its "# - " / "#? " line if it has
           one), a removed name is commented out ("# - name  (removed in game)"), or written "!name" when
           another file lists it.

Titles (the pk4s read are the retail ones only: pakNNN.pk4, plus lm_pak.pk4 for the Lost Mission):
    d3    Doom 3                     base/                    -> base/tess/doom3.cfg
    roe   Resurrection of Evil       base/ + d3xp/            -> d3xp/tess/roe.cfg       (what doom3.cfg doesn't cover)
    lm    The Lost Mission           base/ + d3xp/ + d3le/    -> d3le/tess/lostmission.cfg (what doom3 + roe don't)
    q4    Quake 4                    <Q4>/q4base/             -> q4base/tess/quake4.cfg
    prey  Prey (2006)                <Prey>/base/             -> prey/base/tess/prey.cfg

Usage:
    python3 tools/tess_list_seed.py seed --title d3 [--force] [--out PATH]
    python3 tools/tess_list_seed.py check --title q4 [--q4dir "/path/to/Quake 4"]
    python3 tools/tess_list_seed.py fold --user ~/.local/share/dude/q4base/tess/user.cfg --into q4base/tess/quake4.cfg [--clear-user]
"""

import argparse
import os
import re
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, HERE)
from pbr_classify import strip_comments, iter_materials  # noqa: E402  the .mtr reader

DEFAULT_Q4DIR = "/mnt/linux-data/SteamLibrary/steamapps/common/Quake 4"
DEFAULT_PREYDIR = "/mnt/linux-data/Games/Prey"


def default_d3dir():
    """the folder holding base/pak000.pk4: $D3DIR, the source tree, or the main checkout of a git worktree"""
    cands = [os.environ.get("D3DIR", ""), REPO]
    common = os.path.join(REPO, ".git")
    if os.path.isfile(common):			# a worktree: .git is "gitdir: <main>/.git/worktrees/<name>"
        gitdir = open(common).read().split(":", 1)[1].strip()
        cands.append(os.path.dirname(os.path.dirname(os.path.dirname(gitdir))))
    for c in cands:
        if c and os.path.isfile(os.path.join(c, "base", "pak000.pk4")):
            return c
    return REPO

# the runtime rule this list replaces, kept here only to find the candidates
OLD_MODEL_WORDS = ("monsters/", "characters/", "chars/", "heads/", "lipsync/")
OLD_SKIP_WORDS = ("eye", "teeth", "tongue", "mouth", "jaw", "lashes", "characters/common/",
                  "gog", "zsechead", "marsec", "helmet", "glasses", "models/weapons/")

LISTED_CLASSES = {"skin", "flesh"}
RIGID_CLASSES = {"solidmetal", "hollowmetal", "glass", "bpglass", "electronics", "plastic", "rubber",
                 "concrete", "ceramic", "rock", "dirt", "sand", "gravel", "water", "oil", "wood",
                 "rust", "tile", "cardboard", "paper"}

PK4_RE = re.compile(r"^(pak\d+|lm_pak)\.pk4$", re.I)

# Hand decisions, made once while seeding and kept here so a re-seed reproduces them. They win over every
# rule above. The written lists stay the source of truth afterwards (edited in game, folded with `fold`).
L, S = "list", "skip"
BODY = (L, "character body")
RIGID = (S, "rigid part")
IMPLICIT = (S, "no material decl: the engine generates an unlit one and refuses it")
MANUAL = {
    "d3": {
        # bodies the PBR table pins (class none) or tags armor: the soft suits and monster hides they are
        "models/characters/male_npc/labcoat/labcoat": BODY,
        "models/characters/male_npc/jumpsuit/jumpsuit": BODY,
        "models/characters/male_npc/marine/marine": BODY,
        "models/characters/male_npc/marine/mp1": BODY, "models/characters/male_npc/marine/mp2": BODY,
        "models/characters/male_npc/marine/mp3": BODY, "models/characters/male_npc/marine/mp4": BODY,
        "models/characters/male_npc/marine/h_mp1": BODY, "models/characters/male_npc/marine/h_mp2": BODY,
        "models/characters/male_npc/marine/h_mp3": BODY, "models/characters/male_npc/marine/h_mp4": BODY,
        "models/monsters/imp/imp": BODY,
        "models/monsters/mancubus/mancubus": BODY,
        "models/monsters/sabaoth/sabaoth": BODY,
        "models/monsters/vagary/vagary": BODY,
        "models/monsters/vagary/sac": BODY,
        "models/monsters/skeleton/skeleton02_d": BODY,
        "models/monsters/cherub/wing": (L, "wing on a tessellated body"),
        "models/monsters/cherub/wingfx": (L, "wing on a tessellated body"),
        "models/monsters/lost/lostfx": (L, "fx layer on a tessellated body"),
        # rigid things the old folder rule smoothed
        "models/characters/swann/frame": (S, "Swann's glasses frame"),
        "models/characters/swann/lense": (S, "Swann's glasses lens"),
        "models/characters/male_npc/hazmat/visor": (S, "hazmat visor"),
        "models/characters/male_npc/hazmat/dvisor": (S, "hazmat visor"),
        "models/monsters/sentry/sentry": (L, "sentry body: smoothed (user, in game)"),
        "models/monsters/sentry/sentry1": (S, "sentry robot"),
        "models/monsters/sentry/sentry2": (S, "sentry robot"),
        "models/monsters/sentry/sentry3": (S, "sentry robot"),
        "models/monsters/sentry/sflap_d": (S, "sentry robot"),
        "models/monsters/sentry/spiston_d": (S, "sentry robot"),
        "models/items/flashlight/beam1": RIGID, "models/items/flashlight/bulb": RIGID,
        "models/items/flashlight/flare": RIGID,
        "models/items/lantern/lantern": RIGID, "models/items/lantern/lanternflare": RIGID,
        "models/items/lantern/lanternglow": RIGID,
        "models/items/dufflebag/dufflebag": RIGID,
        "models/mapobjects/filler/monkeywrench": RIGID,
        # the user's in-game calls (tessListAdd, 2026-11-23)
        "models/characters/sarge2/helmet": (L, "Sarge / LM player helmet (user, in game)"),
        "models/monsters/zsecurity/zsechead4": (L, "zombie security head (user, in game)"),
        "models/items/powerups/atom": (S, "powerup fx"), "models/items/powerups/berserker": (S, "powerup fx"),
        "models/items/powerups/berserkerflame1": (S, "powerup fx"), "models/items/powerups/berserkerfx": (S, "powerup fx"),
        "models/items/powerups/blite1": (S, "powerup fx"), "models/items/powerups/blite2": (S, "powerup fx"),
        "models/items/powerups/blite3": (S, "powerup fx"),
    },
    "roe": {
        "models/mapobjects/base/chairs/chair3": (S, "McNeil's chair"),
        # names a mesh or skin uses with no decl behind them: the engine generates an unlit material for
        # them (SetDefaultText) and the list refuses it, so listing one only prints a warning
        **{m: IMPLICIT for m in (
            "models/characters/player_character/body/rotbody", "models/characters/player_character/body/belt2",
            "models/monsters/hunter_berzerk/berzerker2_heart", "models//characters/scientist/head02/scihead02",
            "models/characters/male_npc/labcoat/dlabcoat_harvest_burn", "models/monsters/zombie/zombie_hazmat_head")},
        "texture/smf/skeleton": BODY,
        **{"models/characters/male_npc/marine2/" + h + "mp" + n: BODY for h in ("", "h_") for n in "678"},
        "models/monsters/hunter_berzerk/bhunter_enrage": BODY,
        "models/monsters/hunter_berzerk/bhunter_enrage_burn": BODY,
    },
    "lm": {
        "models/characters/male_npc/marine/marine.001": IMPLICIT,
    },
    "q4": {
        # issue #38 and the rest of Quake 4's machines in models/monsters/
        "models/monsters/air_defense_cannon/cannon": (S, "air-defense cannon, issue #38"),
        "models/monsters/air_defense_cannon/cannon_decal": (S, "air-defense cannon, issue #38"),
        "models/monsters/heavyhovertank/hh_lo": (S, "hover tank"), "models/monsters/heavyhovertank/hh_lo_b": (S, "hover tank"),
        "models/monsters/heavyhovertank/hh_lo_ring": (S, "hover tank"),
        "models/monsters/light_tank/lt": (L, "light tank: smoothed (user, in game)"),
        "models/monsters/convoy_ground_creature/arm_leg": (S, "convoy walker"),
        "models/monsters/convoy_ground_creature/body": (S, "convoy walker"),
        "models/monsters/harvester/harv": (S, "harvester walker"),
        "models/monsters/harvester/harv_can1": (S, "harvester walker"), "models/monsters/harvester/harv_can2": (S, "harvester walker"),
        "models/monsters/harvester/harv_lg1": (S, "harvester walker"), "models/monsters/harvester/harv_lg2": (S, "harvester walker"),
        "models/monsters/harvester/harv_lg3": (S, "harvester walker"), "models/monsters/harvester/harv_lg4": (S, "harvester walker"),
        "models/monsters/harvester/harv_sm1": (S, "harvester walker"), "models/monsters/harvester/harv_sm2": (S, "harvester walker"),
        "models/monsters/network_guardian/ng_lo": (S, "network guardian mech"),
        "models/monsters/stream_protector/sp_lo": (S, "stream protector mech"),
        "models/monsters/teleport_dropper/teldrop": (S, "teleport dropper machine"),
        "models/monsters/turret_flying/tf_base": (S, "flying turret"),
        "models/monsters/turret_flying/tf_glow_horz": (S, "flying turret"),
        "models/monsters/turret_flying/tf_glow_stationary": (S, "flying turret"),
        "models/monsters/sentry/sentry": (L, "sentry body: smoothed (user, in game)"), "models/monsters/sentry/sentry_glass": (S, "sentry robot"),
        "models/monsters/q2_makron/q2_makron_paired": (S, "Quake 2 Makron mech, cinematic"),
        "models/monsters/makron/makron_legs": (L, "Makron legs: smoothed (user, in game)"),
        # guns, blades and shields grown onto Strogg
        "models/monsters/gladiator/glad_arms_gun_lo": (S, "gladiator gun arm"),
        "models/monsters/gladiator/glad_railgun": (S, "gladiator railgun"),
        "models/monsters/gladiator/shield": (S, "gladiator shield"),
        "models/monsters/gunner_arml_base": (S, "gunner gun arm"), "models/monsters/gunner_armr_base": (S, "gunner gun arm"),
        "models/monsters/gunner_gundoors_base": (S, "gunner gun doors"),
        "models/monsters/strogg_marine/machinegunarm_lo": (S, "strogg marine gun arm"),
        "models/monsters/strogg_marine/shotgunarm_lo": (S, "strogg marine gun arm"),
        "models/monsters/strogg_marine/smv_blaster_lo": (S, "strogg marine blaster"),
        "models/monsters/scientist/sci_blade": (S, "scientist blade"),
        "models/monsters/iron_maiden/wrist_spike": (S, "iron maiden wrist spike"),
        "models/characters/bodies_parts/hook_bodies/hook1": (S, "meat hook"),
        "models/monsters/maya_texture/maya_surface": (S, "test placeholder material"),
        "models/monsters/maya_texture/maya_surface3": (S, "test placeholder material"),
        "models/characters/marine/helmet": (L, "marine helmet (user, in game)"),
        # Strogg and marine bodies the PBR table tags armor / monstermetal / cloth
        "models/characters/marine/body": BODY, "models/characters/marine/bodymarine_mp": BODY,
        "models/characters/marine/bodymarine_bright_mp": BODY,
        "models/characters/marine/medic": BODY, "models/characters/marine/medic_mp": BODY,
        "models/characters/marine/medic_wounded": BODY,
        "models/characters/marine/tech": BODY, "models/characters/marine/tech_mp": BODY,
        "models/characters/marine_officer/officer2": BODY, "models/characters/marine_officer/officer2_mp": BODY,
        "models/characters/marine/fatigues5": BODY, "models/characters/marine/fatigues5_arms": BODY,
        "models/characters/marine/fatigues5_armsb": BODY, "models/characters/marine/fatigues6": BODY,
        "models/characters/marine/fatigues7": BODY, "models/characters/marine/fatigues5_arms_mp": BODY,
        "models/characters/marine/fatigues5_mp": BODY,
        "models/characters/kane_strogg/kane_stroggified_body": BODY,
        "models/characters/kane_strogg/kane_stroggified_body_mp": BODY,
        "models/characters/kane_strogg/tactical_command": BODY, "models/characters/kane_strogg/tactical_elite": BODY,
        "models/monsters/tactical/tt_body": BODY, "models/monsters/tactical/tt_body_mp": BODY,
        "models/monsters/tactical/tt_body_bright_mp": BODY,
        "models/monsters/strogg_marine/smv_arms_lo2": BODY,
        "models/monsters/strogg_marine/smv_bodylegs2_lo": BODY, "models/monsters/strogg_marine/smv_bodylegs3_lo": BODY,
        "models/monsters/gladiator/glad_head_lo": BODY,
        "models/monsters/iron_maiden/base": BODY,
        "models/monsters/makron/makron_torso": BODY,
        "models/characters/doctor/doctor_npc_lo_bloody": BODY,
        "models/characters/tube_marine/tm_arms_base_bloody": BODY, "models/characters/tube_marine/tm_arms_base_dead": BODY,
        "models/characters/tube_marine/tm_body_base_bloody": BODY, "models/characters/tube_marine/tm_body_base_dead": BODY,
        "models/characters/tube_marine/tm_head_base_bloody": BODY, "models/characters/tube_marine/tm_head_base_dead": BODY,
        # translucent cards on a tessellated body or head: they must curve with it, or the body swallows them
        **{m: (L, "decal on a tessellated body") for m in (
            "models/characters/doctor/decal_doctor", "models/characters/bodies_parts/half2_bl_decal",
            "models/characters/marine/decal_raven2_cine", "models/characters/marine/fatiguesdecal5",
            "models/characters/marine/fatiguesdecal6", "models/characters/marine/fatiguesdecal7",
            "models/characters/marine_officer/generaldecal", "models/characters/marine/medic_decal_1",
            "models/characters/marine/medic_decal_2", "models/characters/marine/tech_decal_1",
            "models/characters/marine/tech_decal_2", "models/monsters/bossbuddy/bbdecal",
            "models/monsters/bossbuddy/bbdecal2", "models/monsters/bossbuddy/bbdecal3",
            "models/monsters/bossbuddy/bbdecal4", "models/monsters/bossbuddy/bbdecal5")},
        **{"models/characters/marine/decal_" + s + v: (L, "squad badge on a tessellated body")
           for s in ("badger", "cobra", "eagle", "kodiak", "raven", "rhino", "viper", "warthog", "wolf") for v in ("", "2")},
        **{m: (L, "hair card on a tessellated head") for m in (
            "models/characters/marine/hair", "models/characters/marine_heads/hhair_lo",
            "models/characters/marine_heads/strausshair", "models/characters/marine_heads/dchair_lo",
            "models/characters/marine/hair_mp", "models/characters/marine/hairlight")},
    },
    "prey": {
        # bodies the PBR classifier tagged eyes, and the frozen / melting skins of tessellated creatures
        # (a skin swap mid-fight must not change the silhouette)
        **{m: BODY for m in (
            "models/monsters/girl/alien", "models/monsters/girl_liquid/girl_liquid",
            "models/monsters/girl_liquid/girl_liquid2", "models/monsters/girl_liquid/girl_liquid_blond",
            "models/monsters/girl_liquid/girl_liquid_redhead", "models/monsters/boy/alien",
            "models/monsters/boy/boy", "models/monsters/boy/boy_b", "models/monsters/fodder/fodder",
            "models/monsters/fodder/fodder_hidermelt", "models/monsters/fodder/fodder_frozen",
            "models/monsters/harvester/harvester_frozen", "models/monsters/harvester/harvesterhead_frozen",
            "models/monsters/hound/houndbody_frozen", "models/monsters/hound/houndhead_frozen",
            "models/monsters/hunter/hunter_frozen", "models/monsters/jetpack/jetpack_frozen",
            "models/monsters/jetpack/jetpackhead_frozen", "models/monsters/mutate/alienhead_frozen",
            "models/monsters/mutate/humanhead_frozen", "models/monsters/mutate/mutatebody_frozen",
            "models/monsters/mutilated/mutilated_frozen", "models/monsters/mutilated/mutilated_guts_frozen",
            "models/monsters/mutilated/mutilated_dome_hidermelt")},
        "models/monsters/creature_x/creature_x_guns": (S, "creature x guns"),
        "models/monsters/creature_x/creature_x_guns_blink": (S, "creature x guns"),
        "models/monsters/creature_x/creature_x_guns_l": (S, "creature x guns"),
        "models/monsters/creature_x/creature_x_guns_r": (S, "creature x guns"),
        "models/monsters/harvester/harvesterguns": (S, "harvester guns"),
        "models/monsters/hunter/hunter_rifle": (S, "hunter rifle"),
        "models/characters/girlfriend/earring/earring": (S, "earring"),
        "models/monsters/sphere_boss/sphereboss_machine/sphereboss_machine": (S, "sphere boss machine"),
    },
}


def title_setup(args):
    """(game dirs in load order, list file path, earlier list files of the same family)."""
    # the retail Doom 3 pk4s (dev tree: base/ d3xp/ d3le/ next to the sources); the lists go to the repo
    base, d3xp, d3le = (os.path.join(args.d3dir, g) for g in ("base", "d3xp", "d3le"))
    rbase, rd3xp, rd3le = (os.path.join(REPO, g) for g in ("base", "d3xp", "d3le"))
    if args.title == "d3":
        return [base], os.path.join(rbase, "tess", "doom3.cfg"), [], ["base/pbr/pbr_materials.cfg"]
    if args.title == "roe":
        return ([base, d3xp], os.path.join(rd3xp, "tess", "roe.cfg"),
                [os.path.join(rbase, "tess", "doom3.cfg")],
                ["base/pbr/pbr_materials.cfg", "d3xp/pbr/pbr_game.cfg"])
    if args.title == "lm":
        return ([base, d3xp, d3le], os.path.join(rd3le, "tess", "lostmission.cfg"),
                [os.path.join(rbase, "tess", "doom3.cfg"), os.path.join(rd3xp, "tess", "roe.cfg")],
                ["base/pbr/pbr_materials.cfg", "d3xp/pbr/pbr_game.cfg"])
    if args.title == "q4":
        return ([os.path.join(args.q4dir, "q4base")], os.path.join(REPO, "q4base", "tess", "quake4.cfg"), [],
                ["q4base/pbr/pbr_materials.cfg"])
    if args.title == "prey":
        return ([os.path.join(args.preydir, "base")], os.path.join(REPO, "prey", "base", "tess", "prey.cfg"), [],
                ["prey/base/pbr/pbr_materials.cfg"])
    sys.exit("unknown title " + args.title)


def norm(name):
    return name.strip().strip('"').replace("\\", "/").lower()


def read_title(game_dirs, extra_pk4s):
    """md5 mesh -> materials, skins, material bodies; a later pk4 (and a later game dir) wins per file."""
    files = {}
    for game in game_dirs:
        if not os.path.isdir(game):
            sys.exit("missing game folder " + game)
        for pk4 in sorted(f for f in os.listdir(game) if PK4_RE.match(f)):
            z = zipfile.ZipFile(os.path.join(game, pk4))
            for n in z.namelist():
                files[n.lower()] = (z, n)
    for pk4 in extra_pk4s:
        z = zipfile.ZipFile(pk4)
        for n in z.namelist():
            files[n.lower()] = (z, n)

    shader_re = re.compile(r'shader\s+"([^"]+)"', re.I)
    meshes, skins, mtr = {}, [], []
    for key, (z, n) in sorted(files.items()):
        if key.endswith(".md5mesh"):
            text = z.read(n).decode("latin-1")
            meshes[key] = sorted(set(norm(m) for m in shader_re.findall(text)))
        elif (key.startswith("skins/") and key.endswith(".skin")) or (key.startswith("def/") and key.endswith(".def")):
            # skin decls live in skins/*.skin and, as often, next to the entity in def/*.def
            skins += parse_skins(strip_comments(z.read(n).decode("latin-1")))
        elif key.startswith("materials/") and key.endswith(".mtr"):
            mtr.append(z.read(n).decode("latin-1"))
    mats = {}
    for name, body in iter_materials(strip_comments("\n".join(mtr))):
        mats[norm(name)] = [t.lower() for t in body]	# last definition wins, like the engine's reload order
    return meshes, skins, mats


def parse_skins(text):
    """[(skin name, [model paths], [(from, to)])]"""
    out = []
    toks = text.replace("{", " { ").replace("}", " } ").split()
    i = 0
    while i < len(toks):
        if toks[i].lower() == "skin" and i + 2 < len(toks) and toks[i + 2] == "{":
            name, i = toks[i + 1], i + 3
            body = []
            while i < len(toks) and toks[i] != "}":
                body.append(toks[i])
                i += 1
            models, pairs, j = [], [], 0
            while j + 1 < len(body):
                if body[j].lower() == "model":
                    models.append(norm(body[j + 1]))
                else:
                    pairs.append((norm(body[j]), norm(body[j + 1])))
                j += 2
            out.append((name, models, pairs))
        i += 1
    return out


def candidates(meshes, skins):
    """material -> [md5 meshes it is drawn on]: the old folder rule's admissions, plus skin swaps onto them."""
    cand = {}
    for mesh, mats in meshes.items():
        char = any(w in mesh for w in OLD_MODEL_WORDS)
        cine = "cinematics/" in mesh
        for m in mats:
            if char or (cine and (m.startswith("models/characters/") or m.startswith("models/monsters/"))):
                cand.setdefault(m, []).append(mesh)
    # a skin swaps a surface's material: the swapped-in one is what the renderer sees and must be listed
    changed = True
    while changed:
        changed = False
        for _name, models, pairs in skins:
            on_char = [m for m in models if m.endswith(".md5mesh") and any(w in m for w in OLD_MODEL_WORDS)]
            for frm, to in pairs:
                if to in ("*", "nothing", "_default") or to.startswith("textures/common/"):
                    continue
                src = cand.get(frm) or ([m for m in on_char if frm in meshes.get(m, [])] if on_char else None)
                if src and to not in cand:
                    cand[to] = list(src)
                    changed = True
    return cand


def pbr_classes(tables):
    cls = {}
    for t in tables:
        path = os.path.join(REPO, t)
        if not os.path.isfile(path):
            continue
        for line in open(path, encoding="latin-1"):
            p = line.split()
            if len(p) >= 4 and not p[0].startswith(("#", "@")):
                cls[p[0].lower()] = p[3].lower()
    return cls


def stage_facts(body):
    """facts the seed rules read from a material body's tokens (None = no decl)"""
    if body is None:
        return None
    f = {"lit": False, "translucent": "translucent" in body, "gui": "guisurf" in body,
         "deform": None, "ambient": 0, "additive": 0}
    depth, stage = 0, []
    for i, t in enumerate(body):
        if t == "{":
            depth += 1
            stage = []
            continue
        if t == "}":
            depth -= 1
            blend = " ".join(stage[stage.index("blend") + 1:stage.index("blend") + 4]) if "blend" in stage else ""
            blend = blend.replace(" ,", ",").replace(", ", ",")
            if blend.split(" ")[0] in ("diffusemap", "bumpmap", "specularmap"):
                f["lit"] = True
            else:
                f["ambient"] += 1
                if blend.startswith("add") or blend.startswith("gl_one,gl_one ") or blend == "gl_one,gl_one":
                    f["additive"] += 1
            continue
        if depth == 0:
            if t in ("diffusemap", "bumpmap", "specularmap"):
                f["lit"] = True
            elif t == "deform" and i + 1 < len(body):
                f["deform"] = body[i + 1]
        else:
            stage.append(t)
    return f


def decide(m, body, cls, manual):
    """('list' | 'skip' | 'review', reason)"""
    if m in manual:
        return manual[m]
    for w in OLD_SKIP_WORDS:
        if w in m:
            return "skip", "old skip word '%s'" % w.rstrip("/")
    if m.endswith("_collision"):
        return "skip", "collision hull"
    f = stage_facts(body)
    if f is None:
        return "review", "no material decl (implicit)"
    if f["gui"]:
        return "skip", "gui surface"
    if f["deform"] and f["deform"] not in ("particle", "particle2"):
        # rebuilt per view on the CPU, so the engine refuses them too; a particle deform only emits
        # particles from the surface, which itself draws as it is
        return "skip", "deform " + f["deform"]
    if not f["lit"] and f["ambient"] and f["additive"] == f["ambient"]:
        return "skip", "additive glow"
    if not f["lit"] and not f["translucent"]:
        return "skip", "no lit stage"
    c = cls.get(m, "-")
    if c in LISTED_CLASSES:
        return "list", c
    if c in RIGID_CLASSES:
        return "skip", "rigid: " + c
    return "review", ("translucent " if f["translucent"] else "") + "class " + c


def mentioned(path):
    """every material name a list file lists, excludes ('# - '), defers ('#? ') or removes ('!')"""
    names = set()
    if not os.path.isfile(path):
        return names
    for line in open(path, encoding="utf-8"):
        s = line.strip()
        if s.startswith("# - ") or s.startswith("#? "):
            s = s[3:].strip()
        elif s.startswith("#") or not s:
            continue
        s = s.split("#")[0].split()
        if s:
            names.add(norm(s[0].lstrip("!")))
    return names


HEADER = """\
# DUDE tessellation hard list for {title} (docs/tessellation.md "Hard list").
#
# The Vulkan renderer tessellates (PN-smooths and displaces) a surface of an animated md5 model only
# when its material is named here. Nothing else decides: no folder names, no skip words.
#
#   name                      tessellated
#   !name                     not tessellated, even if a file loaded earlier lists it
#   # - name  (reason)        considered and left flat (a comment; delete "# - " to list it)
#   #? name  (reason)         not decided yet (a comment)
#
# Every tess/*.cfg the game can see is loaded and merged, lowest search-path priority first, and the
# dude folder's tess/user.cfg last, so it wins. In game: tessListAdd / tessListRemove (the material under
# the crosshair, "model" = every material of the md5 under the crosshair, or a name) edit tess/user.cfg;
# fold those edits in here with
#   python3 tools/tess_list_seed.py fold --user <dude folder>/{game}/tess/user.cfg --into {rel}
# Name the material the renderer draws, i.e. after a skin swap. Grouped by the md5 mesh that carries it.
"""


def write_list(path, title_key, title, game, cand, mats, cls, skip_names):
    groups = {}
    for m, ms in cand.items():
        if m in skip_names:
            continue
        groups.setdefault(sorted(ms)[0], []).append(m)
    out = [HEADER.format(title=title, game=game, rel=os.path.relpath(path, REPO))]
    counts = {"list": 0, "skip": 0, "review": 0}
    for mesh in sorted(groups):
        out.append("\n# " + mesh)
        for m in sorted(groups[mesh]):
            verdict, why = decide(m, mats.get(m), cls, MANUAL.get(title_key, {}))
            counts[verdict] += 1
            also = len(set(cand[m])) - 1
            tail = "  (also on %d more)" % also if also > 0 else ""
            if verdict == "list":
                out.append("%-64s # %s%s" % (m, why, tail))
            elif verdict == "skip":
                out.append("# - %-60s (%s)%s" % (m, why, tail))
            else:
                out.append("#? %-61s (%s)%s" % (m, why, tail))
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(out) + "\n")
    print("%s: %d listed, %d left flat, %d to decide -> %s" % (title, counts["list"], counts["skip"],
                                                             counts["review"], os.path.relpath(path, REPO)))


TITLES = {"d3": ("Doom 3", "base"), "roe": ("Resurrection of Evil", "d3xp"), "lm": ("The Lost Mission", "d3le"),
          "q4": ("Quake 4", "q4base"), "prey": ("Prey (2006)", "base")}


def cmd_seed_or_check(args):
    dirs, path, earlier, tables = title_setup(args)
    if args.out:
        path = args.out
    meshes, skins, mats = read_title(dirs, args.extra or [])
    cand = candidates(meshes, skins)
    earlier_names = set()
    for e in earlier:
        earlier_names |= mentioned(e)
    if args.cmd == "check":
        have = mentioned(path) | earlier_names
        missing = sorted(m for m in cand if m not in have)
        for m in missing:
            verdict, why = decide(m, mats.get(m), pbr_classes(tables), MANUAL.get(args.title, {}))
            print("%-64s %-6s (%s) <- %s" % (m, verdict, why, sorted(cand[m])[0]))
        print("%d candidate materials not mentioned in %s" % (len(missing), os.path.relpath(path, REPO)))
        return 1 if missing else 0
    if os.path.exists(path) and not args.force:
        sys.exit("%s exists and is hand-curated; use check, or --force to regenerate it" % path)
    title, game = TITLES[args.title]
    write_list(path, args.title, title, game, cand, mats, pbr_classes(tables), earlier_names)
    return 0


def cmd_fold(args):
    adds, removes = [], []
    for line in open(args.user, encoding="utf-8"):
        s = line.split("#")[0].strip()
        if not s:
            continue
        (removes if s.startswith("!") else adds).append(norm(s.lstrip("!")))
    lines = open(args.into, encoding="utf-8").read().split("\n")

    def find(name):
        """index of the line naming `name`, and its kind: 'list' / 'flat' / 'remove'"""
        for i, line in enumerate(lines):
            s = line.strip()
            kind = "list"
            if s.startswith("# - ") or s.startswith("#? "):
                s, kind = s[3:].strip(), "flat"
            elif s.startswith("#") or not s:
                continue
            word = s.split("#")[0].split()
            if word and word[0].startswith("!"):
                kind, word = "remove", [word[0][1:]]
            if word and norm(word[0]) == name:
                return i, kind
        return -1, None

    tail, changed = [], 0
    for name in adds:
        i, kind = find(name)
        if kind == "list":
            continue
        if i >= 0:
            lines[i] = "%-64s # added in game" % name
        else:
            tail.append("%-64s # added in game" % name)
        changed += 1
    for name in removes:
        i, kind = find(name)
        if kind in ("flat", "remove"):
            continue
        if i >= 0:
            lines[i] = "# - %-60s (removed in game)" % name
        else:
            tail.append("!%s" % name)		# listed by another file: remove it from there at load
        changed += 1
    while lines and lines[-1] == "":
        lines.pop()
    if tail:
        lines += ["", "# ---- edits folded from the game (tessListAdd / tessListRemove)"] + tail
    with open(args.into, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("folded %d of %d edits into %s" % (changed, len(adds) + len(removes), args.into))
    if args.clear_user:
        open(args.user, "w").close()
        print("cleared " + args.user)
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("seed", "check"):
        p = sub.add_parser(name)
        p.add_argument("--title", required=True, choices=sorted(TITLES))
        p.add_argument("--q4dir", default=os.environ.get("Q4DIR", DEFAULT_Q4DIR))
        p.add_argument("--preydir", default=os.environ.get("PREYDIR", DEFAULT_PREYDIR))
        p.add_argument("--d3dir", default=default_d3dir(), help="folder with base/ d3xp/ d3le/ (retail pk4s)")
        p.add_argument("--extra", action="append", help="another pk4 to read last (a texture pack or mod)")
        p.add_argument("--out", help="write here instead of the title's list file")
        if name == "seed":
            p.add_argument("--force", action="store_true", help="overwrite a curated list")
    p = sub.add_parser("fold")
    p.add_argument("--user", required=True, help="the dude folder's tess/user.cfg")
    p.add_argument("--into", required=True, help="the shipped list to fold the edits into")
    p.add_argument("--clear-user", action="store_true", help="empty user.cfg afterwards")
    args = ap.parse_args()
    return cmd_fold(args) if args.cmd == "fold" else cmd_seed_or_check(args)


if __name__ == "__main__":
    sys.exit(main())
