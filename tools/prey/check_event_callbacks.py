#!/usr/bin/env python3
"""Do the Prey game's event callbacks take what their events pass? (docs/prey-port.md 3.10, P5.4)

The game's events carry their arguments type-erased; the callback table (game/gamesys/Callbacks.cpp)
calls a handler with a signature chosen from the event's format string. On 32-bit x86 every argument
went on the stack, so a handler whose C++ parameters disagreed with the format still got the right
bits. On x86-64 a float travels in an XMM register and an integer or pointer in a general one, so a
handler declared with an int where the event passes a float (or the reverse) reads another register.
openPR06 found such handlers in the same game code (its docs/dev/retail-script-parity.md); this lists
them for DUDE's build.

It reads the game repository's sources: every idEventDef with its format, every EVENT( def, Class::Handler )
table entry, and the handler's declaration in its class (or the nearest class that declares a method of
that name). Format letters: d (int), f (float), v (vector, by reference), s (string), e / E (entity),
t (trace). A handler parameter of float or double is the float class, anything else the integer class.

Usage: check_event_callbacks.py [game source root]     (default ~/dude-prey-game/src)
Exit status 1 when a handler mismatches.
"""
import os
import re
import sys

ROOT = os.path.expanduser(sys.argv[1] if len(sys.argv) > 1 else '~/dude-prey-game/src')

EVENTDEF = re.compile(r'\bidEventDef\s+(\w+)\s*\(\s*"([^"]*)"\s*(?:,\s*(?:"([^"]*)"|NULL|0))?')
EVENT = re.compile(r'\bEVENT\s*\(\s*(\w+)\s*,\s*(\w+)::(\w+)\s*\)')
CLASS = re.compile(r'\bclass\s+(\w+)\s*(?::\s*([^{;]*))?\{')


def read(path):
    with open(path, encoding='latin-1') as f:
        text = f.read()
    text = re.sub(r'//[^\n]*', '', text)
    return re.sub(r'/\*.*?\*/', '', text, flags=re.S)


def class_bodies(text):
    for m in CLASS.finditer(text):
        depth, i = 0, m.end() - 1
        while i < len(text):
            if text[i] == '{':
                depth += 1
            elif text[i] == '}':
                depth -= 1
                if depth == 0:
                    break
            i += 1
        bases = re.findall(r'(?:public|protected|private)?\s*(\w+)', m.group(2) or '')
        yield m.group(1), [b for b in bases if b not in ('public', 'protected', 'private')], text[m.end():i]


def param_classes(params):
    params = params.strip()
    if params in ('', 'void'):
        return []
    out = []
    depth, cur = 0, ''
    for c in params:
        if c in '<(':
            depth += 1
        elif c in '>)':
            depth -= 1
        if c == ',' and depth == 0:
            out.append(cur)
            cur = ''
        else:
            cur += c
    out.append(cur)
    classes = []
    for p in out:
        p = p.split('=')[0]
        is_ptr = '*' in p or '&' in p
        words = re.findall(r'\w+', p)
        is_float = not is_ptr and any(w in ('float', 'double') for w in words)
        classes.append(('F' if is_float else 'I', p.strip()))
    return classes


def main():
    sources = []
    for d in ('game', 'Prey'):
        for r, _, fs in os.walk(os.path.join(ROOT, d)):
            sources += [os.path.join(r, f) for f in fs if f.endswith(('.cpp', '.h'))]
    formats, tables, classes = {}, [], {}
    for path in sources:
        text = read(path)
        for m in EVENTDEF.finditer(text):
            formats[m.group(1)] = m.group(3) or ''
        for m in EVENT.finditer(text):
            tables.append((m.group(1), m.group(2), m.group(3), os.path.relpath(path, ROOT)))
        for name, bases, body in class_bodies(text):
            # the definition is the largest body by that name (a .cpp can match a stray "class X ... {")
            if name not in classes or len(body) > len(classes[name][1]):
                classes[name] = (bases, body)

    def find_decl(cls, method, seen=None):
        seen = seen or set()
        if cls in seen or cls not in classes:
            return None
        seen.add(cls)
        bases, body = classes[cls]
        m = re.search(r'\b' + re.escape(method) + r'\s*\(([^)]*)\)', body)
        if m:
            return cls, m.group(1)
        for b in bases:
            r = find_decl(b, method, seen)
            if r:
                return r
        return None

    bad = unresolved = checked = 0
    for evdef, cls, method, where in tables:
        if evdef not in formats:
            unresolved += 1
            continue
        decl = find_decl(cls, method)
        if decl is None:
            unresolved += 1
            print(f'?    {where}: {cls}::{method} for {evdef}: declaration not found')
            continue
        checked += 1
        fmt = formats[evdef]
        params = param_classes(decl[1])
        problems = []
        if len(params) > len(fmt):
            problems.append(f'{len(params)} parameters for {len(fmt)} arguments')
        for i, (pc, ptext) in enumerate(params[:len(fmt)]):
            want = 'F' if fmt[i] == 'f' else 'I'
            if pc != want:
                problems.append(f'argument {i + 1} is \'{fmt[i]}\' but the parameter is "{ptext}"')
        if problems:
            bad += 1
            print(f'BAD  {where}: {decl[0]}::{method}( {decl[1].strip()} ) for {evdef} "{fmt}": ' + '; '.join(problems))
    print(f'{checked} handlers checked, {bad} mismatched, {unresolved} not resolved')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
