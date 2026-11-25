#!/usr/bin/env python3
"""Camera viewpoints for retail Prey comparisons (docs/prey-port.md 6.1): where to stand to look at a map entity.

For each entity (by name, or by a point) it tries camera positions around the target and keeps the first that is
inside the map (in one of the .proc file's areas, not in the void between them, where the game draws black), with a
clear line of sight to the target through the world geometry (the .proc areas' triangles), some room around the
camera and a floor below it. It prints the console lines for retail and DUDE:

    map game/<map>   setviewpos x y z yaw      (look down / up by the given angle: retail's setviewpos has no pitch)

Usage:
    python3 tools/prey/viewpoints.py salvage monster_gasbag_2 monster_gasbag_3
    python3 tools/prey/viewpoints.py feedingtowera ftaExitPortal2 --prefer 180 --height 40
    python3 tools/prey/viewpoints.py spherebrain 564,-6414,26          # a point instead of an entity
    python3 tools/prey/viewpoints.py salvage --list gasbag             # entities whose class or name holds a word

Entity models (func_static and the rest) are not part of the line-of-sight test: a map whose ground is all models
(the deathwalks) finds no floor; step aside in game if a prop is in the way. PREYDIR points at another install.
"""

import argparse
import math
import os
import re
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE)))
import pbr_extract_maps as X  # noqa: E402  the pk4 file system

NUM = r'-?\d+(?:\.\d+)?(?:e[-+]?\d+)?'


def prey_base():
    for c in (os.environ.get('PREYDIR'), '/mnt/linux-data/Games/Prey', os.path.expanduser('~/Games/Prey')):
        if c and os.path.isfile(os.path.join(c, 'base', 'pak000.pk4')):
            return os.path.join(c, 'base')
    sys.exit('no Prey install found: set PREYDIR')


class Map:
    def __init__(self, fs, name):
        self.name = name
        self.proc = fs.read('maps/game/%s.proc' % name).decode('latin-1')
        self.mapt = fs.read('maps/game/%s.map' % name).decode('latin-1')
        self.tris = self._world_tris()
        self.nodes = self._nodes()

    def _world_tris(self):
        t, tris = self.proc, []
        for mm in re.finditer(r'\bmodel\s*\{\s*(?:/\*[^*]*\*/\s*)?"(_area\d+)"', t):
            start = mm.end()
            end = t.find('\nmodel', start)
            body = t[start:len(t) if end < 0 else end]
            for sm in re.finditer(r'\{\s*(?:/\*[^*]*\*/\s*)?"[^"]+"\s*(?:/\*[^*]*\*/\s*)?(\d+)\s*(?:/\*[^*]*\*/\s*)?(\d+)', body):
                nv, ni = int(sm.group(1)), int(sm.group(2))
                pos, verts = sm.end(), []
                for _ in range(nv):
                    vm = re.compile(r'\(([^)]*)\)').search(body, pos)
                    verts.append([float(x) for x in re.findall(NUM, vm.group(1))[:3]])
                    pos = vm.end()
                idx = [int(x) for x in re.findall(r'-?\d+', body[pos:pos + ni * 8])[:ni]]
                v = np.array(verts)
                for k in range(0, len(idx) - 2, 3):
                    tris.append((v[idx[k]], v[idx[k + 1]], v[idx[k + 2]]))
        return np.array(tris) if tris else np.zeros((0, 3, 3))

    def _nodes(self):
        t = self.proc
        i = t.index('nodes')
        body = t[t.index('{', i) + 1:]
        body = re.sub(r'/\*.*?\*/', ' ', body[:body.index('\n}')], flags=re.S)
        toks = re.findall(r'\(|\)|' + NUM, body)
        n, k, out = int(toks[0]), 1, []
        for _ in range(n):
            a, b, c, d = map(float, toks[k + 1:k + 5])
            out.append((a, b, c, d, int(toks[k + 6]), int(toks[k + 7])))
            k += 8
        return out

    def area(self, p):
        """the .proc area a point is in, or -1 in the void / in solid"""
        i = 0
        while True:
            a, b, c, d, pos, neg = self.nodes[i]
            nxt = pos if a * p[0] + b * p[1] + c * p[2] + d > 0 else neg
            if nxt <= 0:
                return -1 - nxt if nxt < 0 else -1
            i = nxt

    def hit(self, p, q):
        """the fraction of p->q where it first meets the world, or None"""
        T = self.tris
        if not len(T):
            return None
        d = q - p
        v0, e1, e2 = T[:, 0], T[:, 1] - T[:, 0], T[:, 2] - T[:, 0]
        h = np.cross(d, e2)
        a = np.einsum('ij,ij->i', e1, h)
        ok = np.abs(a) > 1e-9
        f = np.where(ok, 1.0 / np.where(ok, a, 1), 0)
        s = p - v0
        u = f * np.einsum('ij,ij->i', s, h)
        qv = np.cross(s, e1)
        v = f * (qv @ d)
        t = f * np.einsum('ij,ij->i', e2, qv)
        m = ok & (u >= 0) & (v >= 0) & (u + v <= 1) & (t > 1e-4) & (t < 1)
        return float(t[m].min()) if m.any() else None

    def entities(self):
        for blk in re.findall(r'// entity \d+\s*\{(.*?)\n\}', self.mapt, re.S):
            yield dict(re.findall(r'^\s*"([^"]+)"\s+"([^"]*)"', blk, re.M))

    def viewpoint(self, target, prefer=None, dists=(140, 180, 110, 220, 90, 260), heights=(24, 8, 48)):
        target = np.asarray(target, float)
        yaws = list(range(0, 360, 15))
        if prefer is not None:
            yaws.sort(key=lambda y: abs(((y - prefer) + 180) % 360 - 180))
        dirs = np.array([[1, 0, 0], [-1, 0, 0], [0, 1, 0], [0, -1, 0], [0, 0, 1], [0, 0, -1]], float)
        for dist in dists:
            for hz in heights:
                for y in yaws:
                    eye = target + np.array([math.cos(math.radians(y)) * dist, math.sin(math.radians(y)) * dist, hz])
                    if self.area(eye) < 0:
                        continue
                    if self.hit(eye, target) is not None:
                        continue
                    if any(self.hit(eye, eye + d * 24) is not None for d in dirs):
                        continue
                    if self.hit(eye, eye + np.array([0, 0, -2048.0])) is None:
                        continue
                    look = target - eye
                    yaw = math.degrees(math.atan2(look[1], look[0])) % 360
                    pitch = -math.degrees(math.atan2(look[2], math.hypot(look[0], look[1])))
                    return eye, yaw, pitch, dist
        return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('map', help='map name under maps/game/, e.g. salvage')
    ap.add_argument('targets', nargs='*', help='entity names, or x,y,z points')
    ap.add_argument('--prefer', type=float, default=None, help='camera side around the target, degrees (0 = +x)')
    ap.add_argument('--height', type=float, default=24.0, help='aim this far above an entity origin (default 24)')
    ap.add_argument('--list', metavar='WORD', help='list entities whose classname or name holds WORD')
    args = ap.parse_args()
    fs = X.GameFS([prey_base()])
    m = Map(fs, args.map)
    if args.list:
        for kv in m.entities():
            if args.list.lower() in (kv.get('classname', '') + ' ' + kv.get('name', '')).lower():
                o = kv.get('origin', '0 0 0')
                p = [float(v) for v in o.split()]
                print('%-32s %-28s origin %-24s area %3d %s' % (kv.get('name'), kv.get('classname'), o, m.area(p),
                      ' '.join('%s=%s' % (k, kv[k]) for k in ('hide', 'startActive', 'target') if k in kv)))
        return 0
    ents = {kv.get('name', '').lower(): kv for kv in m.entities()}
    for t in args.targets:
        if re.fullmatch(r'[-0-9.eE]+,[-0-9.eE]+,[-0-9.eE]+', t):
            p, label = [float(v) for v in t.split(',')], t
        else:
            kv = ents.get(t.lower())
            if kv is None:
                print('%-30s no such entity in %s' % (t, args.map))
                continue
            p = [float(v) for v in kv.get('origin', '0 0 0').split()]
            p[2] += args.height
            label = '%s (%s)' % (t, kv.get('classname'))
        a = m.area(p)
        vp = m.viewpoint(p, args.prefer)
        if vp is None:
            print('%-40s target area %d: no clear viewpoint (the void, or the ground is models)' % (label, a))
            continue
        eye, yaw, pitch, dist = vp
        print('%-40s map game/%s   setviewpos %.0f %.0f %.0f %.0f   (%.0f units away, look %s %.0f deg; target area %d, camera area %d)'
              % (label, args.map, eye[0], eye[1], eye[2], yaw, dist, 'down' if pitch > 0 else 'up', abs(pitch), a, m.area(eye)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
