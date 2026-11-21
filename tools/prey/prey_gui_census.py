#!/usr/bin/env python3
"""Prey (2006) GUI census: what DUDE's GUI parser does not accept in Prey's GUIs.

Reuses the Quake 4 census (tools/quake4/q4_gui_census.py) on Prey's paks, after the
preprocessing idParser does for real: #include (Prey's menus are split into .guifragment
files), object-like #define (colour lists such as MAIN_FORECOLOR_COMMA expand to four
comma-separated values) and #if / #else / #endif (an undefined name is 0). Reports, per
window type, the properties and event blocks the parser does not know: Prey's own window
types (buttonDef, superWindowDef, tabContainerDef, tabDef, creditDef, splineDef, keyDef,
bindKeyDef) are the P4 list; while they are drawn as plain windowDefs (P1), every property
of theirs is unknown here.

Usage:  PREYBASE=/path/to/Prey/base python3 tools/prey/prey_gui_census.py [--unknown-only] [gui ...]
        (default: every .gui; name files, e.g. guis/mainmenu.gui, to census only those)
"""
import os
import re
import sys
import zipfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "quake4"))
import q4_gui_census as q4  # noqa: E402

PREY = os.environ.get("PREYBASE", "/mnt/linux-data/Games/Prey/base")

# Prey's window types (docs/prey-port.md 3, P4). P1 draws them as windowDefs.
PREY_WINDOW_TYPES = {"buttondef", "superwindowdef", "tabcontainerdef", "tabdef", "creditdef",
                     "splinedef", "keydef", "bindkeydef"}
q4.WINDOW_TYPES |= PREY_WINDOW_TYPES

DIRECTIVE_RE = re.compile(r"^\s*#\s*(\w+)\s*(.*)$")


def load_vfs():
    """{lowercased path: (name, bytes)}, later paks overriding earlier, as the engine's VFS."""
    files = {}
    for pak in sorted(p for p in os.listdir(PREY) if p.lower().endswith(".pk4")):
        with zipfile.ZipFile(os.path.join(PREY, pak)) as z:
            for n in z.namelist():
                if n.lower().endswith((".gui", ".guifragment")) and not n.startswith("__MACOSX"):
                    files[n.lower()] = (n, z.read(n))
    return files


def preprocess(name, vfs, defines, stack=()):
    """idParser-like: returns the expanded text and the list of missing includes."""
    if name.lower() in stack:
        return "", [f"{name} (recursive)"]
    entry = vfs.get(name.lower())
    if entry is None:
        return "", [name]
    text = q4.strip_comments(entry[1].decode("latin-1"))
    out, missing = [], []
    active = [True]          # one entry per open #if
    taken = [True]
    lines = text.split("\n")
    li = 0
    while li < len(lines):
        line = lines[li]
        li += 1
        m = DIRECTIVE_RE.match(line)
        if m:
            # a directive continues over lines that end with a backslash; a macro body keeps
            # those line breaks (CREDIT_DEFINITION_TITLE is one property per line)
            while line.rstrip().endswith("\\") and li < len(lines):
                line = line.rstrip()[:-1] + "\n" + lines[li]
                li += 1
            m = DIRECTIVE_RE.match(line.split("\n", 1)[0])
            m = (m.group(1), (m.group(2) + ("\n" + line.split("\n", 1)[1] if "\n" in line else "")))
        if m:
            d, rest = m[0].lower(), m[1].strip()
            if d == "if":
                value = defines.get(rest.split()[0], rest.split()[0]) if rest else "0"
                cond = active[-1] and value not in ("0", "")
                active.append(cond)
                taken.append(cond)
            elif d == "ifdef" or d == "ifndef":
                cond = (rest.split()[0] in defines) == (d == "ifdef")
                active.append(active[-1] and cond)
                taken.append(active[-1])
            elif d == "else":
                prev = active.pop()
                active.append(active[-1] and not taken[-1])
                taken[-1] = taken[-1] or prev
            elif d == "endif":
                active.pop()
                taken.pop()
            elif not active[-1]:
                pass
            elif d == "include":
                inc = rest.strip().strip('"')
                body, miss = preprocess(inc, vfs, defines, stack + (name.lower(),))
                out.append(body)
                missing += miss
            elif d == "define":
                parts = rest.split(None, 1)
                if parts:
                    body = parts[1].strip() if len(parts) > 1 else ""
                    defines[parts[0]] = q4.strip_comments(body)
            elif d == "undef":
                defines.pop(rest.split()[0], None)
            continue
        if not active[-1]:
            continue
        for _ in range(16):     # nested macros (THREEDREALMS_Y -> CREDITS_Y+1240 -> 390+1240)
            expanded = re.sub(r"\b[A-Za-z_][A-Za-z0-9_]*\b",
                              lambda w: defines.get(w.group(0), w.group(0)), line)
            if expanded == line:
                break
            line = expanded
        out.append(line)
    return "\n".join(out), missing


def main():
    unknown_only = "--unknown-only" in sys.argv
    wanted = [a for a in sys.argv[1:] if not a.startswith("--")]
    vfs = load_vfs()
    guis = sorted(v[0] for k, v in vfs.items() if k.endswith(".gui"))
    if wanted:
        guis = [g for g in guis if g.lower() in {w.lower() for w in wanted}]
    c = q4.Census()
    missing_all = []
    for g in guis:
        text, missing = preprocess(g, vfs, {})
        missing_all += [(g, m) for m in missing]
        c.file(g, text)
    print(f"GUIs: {len(guis)} (+ {sum(1 for k in vfs if k.endswith('.guifragment'))} .guifragment files in the paks)")
    if missing_all:
        print("missing includes:", missing_all)

    risky = {k: v for k, v in c.unknown.items()
             if any(shape not in ("1 item(s)", "1 item(s) quoted") for shape in v)}
    for title, keys in (
            ("Doom 3 window types: unknown properties / event blocks that DESYNCHRONISE the parser",
             [k for k in risky if k[0] not in PREY_WINDOW_TYPES]),
            ("Doom 3 window types: unknown single-value properties (harmless, unused user variables)",
             [k for k in c.unknown if k not in risky and k[0] not in PREY_WINDOW_TYPES]),
            ("Prey window types (P4): properties / event blocks that DESYNCHRONISE a windowDef stand-in",
             [k for k in risky if k[0] in PREY_WINDOW_TYPES]),
            ("Prey window types (P4): single-value properties (harmless on a windowDef stand-in)",
             [k for k in c.unknown if k not in risky and k[0] in PREY_WINDOW_TYPES])):
        print(f"\n== {title}: {len(keys)}")
        for key in sorted(keys, key=lambda k: (k[0], -sum(c.unknown[k].values()))):
            shapes = c.unknown[key]
            print(f"  {key[0]:15s} {key[1]:24s} {sum(shapes.values()):5d}  {dict(shapes)}"
                  f"  files={len(c.unknown_files[key])}  e.g. {c.samples.get(key, '')!r}")
    if unknown_only:
        return
    print("\n== events:", dict(c.events.most_common()))
    print("== onTime forms:", dict(c.ontime))
    print("== script commands DUDE does not implement:", dict(c.unknown_commands.most_common()))


if __name__ == "__main__":
    main()
