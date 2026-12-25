#!/usr/bin/env python3
"""The overlay's controller icon: an S-type pad built from hand-entered
profile tables (millimetres, rounded) and simple solids. x right, y towards
the player, z out of the face; written as X = x, Y = -y, Z = z.
The dimensions were read off Wesk's 3D scans of a Controller S (2020,
https://bitbuilt.net/forums/threads/xbox-s-oem-controller-scan.3829/); none
of the scans' mesh is in here.
Usage: padmodel.py out.ovi [preview.png]   (out.obj: for a 3D viewer)
Needs numpy and scipy (and pillow for the preview)."""
import struct
import sys
import numpy as np
from scipy.interpolate import PchipInterpolator as P

# --- body: sections across x (right half; the left is its mirror) ------------
X = [0, 12, 24, 36, 44, 52, 60, 68, 72, 76]
Y = [-60, -50, -40, -30, -20, -10, 0, 10, 20, 30, 40, 50]
FACE = [
    [17, 20, 19, 18, 18, 17.5, 16, 11.5, 3, 0, 0, 0],
    [17, 20, 19, 18, 18, 18, 16, 12, 3, 0, 0, 0],
    [19, 20, 20, 19.5, 19, 18, 16.5, 12, 4, 0, 0, 0],
    [17, 19.5, 20, 19, 18, 17, 15, 12, 6, 2, 0, 0],
    [9, 18, 19, 18, 17, 16, 14, 11, 7, 3, -3, -8],
    [6, 14, 17, 17, 16, 14, 12.5, 10, 7, 4, -1.5, -10],
    [4, 8, 12, 13, 13, 11.5, 10.5, 8.5, 6, 3, -2, -12],
    [0, 1, 3, 5, 6, 6, 6, 5, 3, 0, -5, -15],
    [-1, -1, -1, 0, 0, 0.5, 1, 1, -1, -3.5, -8.5, -17],
    [-9, -9, -9, -9, -9, -9, -8, -7, -7.5, -11, -15, -17]]
UNDER = [
    [-20, -26, -31, -33, -30, -22, -13, -9, -4, -4, -4, -4],
    [-19, -24, -27, -28, -26, -20, -13, -11, -5, -5, -5, -5],
    [-18, -21, -22, -22, -20, -16, -14, -12, -7, -8, -8, -8],
    [-12, -15, -18, -19, -19, -19, -19, -18, -14, -14, -14, -14],
    [-10, -15, -16.5, -19, -23, -26.5, -29, -31, -31, -27, -19, -18],
    [-6, -12, -16, -20, -24, -28, -32, -35, -36, -34.5, -30, -19],
    [0, -4, -10, -17, -22, -27, -32, -36, -37, -36.5, -33, -26],
    [-1, -1, -2, -7, -13, -22, -28.5, -33.5, -35.5, -35.5, -33, -25],
    [-5, -5, -5, -6, -9, -15, -24.5, -31, -33, -33, -30, -23],
    [-17, -17, -17, -17, -17, -18, -21, -25, -27, -27, -24, -21]]
# outline (front edge, rear edge) and the seam's height along it
OX = [0, 12, 24, 28, 36, 44, 52, 60, 64, 68, 72, 76, 77.3]
FRONT = [-56.5, -58, -62, -64.3, -61, -58, -54, -46, -37, -25.5, -13, 2, 15]
REAR_X = [0, 12, 24, 32, 36, 38, 40, 44, 48, 52, 56, 60, 64, 68, 72, 76, 77.3]
REAR = [17, 17.5, 19, 21, 23, 27, 34, 40.5, 44.5, 47.5, 49.6, 50.8, 51, 49.8, 46, 36, 23]
SEAM_F = [-4, -4, -1, 1, 2, 5, 6, 6, 4, 1, -4, -12, -16]
SEAM_R = [1, 1, 0, -0.5, -2.5, -3.5, -5, -8, -10.5, -13, -15, -17, -18.5, -20, -21, -20, -17]


def table(t):
    rows = [P(Y, r) for r in t]
    return lambda x, y: P(X, np.array([r(np.clip(y, -60, 50)) for r in rows]), axis=0)(min(x, 76))


face, under = table(FACE), table(UNDER)
# The fin behind each trigger, part of the shell: its crest along y, and how much
# of it there is across x. It is hollow, open to the front: HOLE (x and y) is left
# out of the shell, and the trigger goes in there when it is pulled.
FIN_Y, FIN_Z = [-39, -34, -30, -26, -22, -18, -14], [-35, -35.2, -34, -31.7, -29, -26, -23.5]
FIN_X, FIN_W = [34.5, 36, 39, 42, 50, 52, 54, 57, 60], [0, 0.75, 0.96, 1, 1, 0.92, 0.72, 0.32, 0]
HOLE = (38.5, 51), (-46, -39.3, -38.4)
fin_z = P(FIN_Y, FIN_Z)


def underside(x, y):
    z = under(x, y)
    crest = np.where((y >= -39) & (y <= -14), fin_z(np.clip(y, -39, -14)), 0)
    return z + np.minimum(crest - z, 0) * np.interp(x, FIN_X, FIN_W, 0, 0)


def under_lines(a, b):
    """the underside's points from edge a to edge b: the same lines in y (the fin's
    among them) in every section, pushed together where a section is short"""
    y = np.array([a + 0.8, a + 3.5, -50, *HOLE[1], -34, -30, -26, -21.5, -16.5, -9, 0, 9, 18, 27, 35, 42, b - 3.5, b - 0.8])
    gap = min(0.8, (b - a) / (len(y) + 1))
    y[0] = a + gap
    for k in range(1, len(y)): y[k] = max(y[k], y[k - 1] + gap)
    y[-1] = min(y[-1], b - gap)
    for k in range(len(y) - 2, -1, -1): y[k] = min(y[k], y[k + 1] - gap)
    return y


front, rear, seam_f, seam_r = P(OX, FRONT), P(REAR_X, REAR), P(OX, SEAM_F), P(REAR_X, SEAM_R)


def body(half=14):
    xs = np.array([0, 7, 14, 21, 25, 28, 32, 34.5, 36, 37.3, HOLE[0][0], 41, 45, 49, HOLE[0][1], 52.5, 54.5, 57, 60, 64, 67.5, 70.5,
                   73, 75, 76.5, 77.2])
    xs = np.concatenate([-xs[:0:-1], xs])
    t = (1 - np.cos(np.linspace(0, np.pi, half + 1))) / 2
    rings, lines = [], []
    for sx in xs:
        x = abs(sx)
        a, b = float(front(x)), float(rear(x))
        rf = 3 if x < 30 else min(9, 3 + (x - 30) * 0.6)
        end = np.sqrt(max(0, 1 - (max(0, x - 73) / 4.3) ** 2))  # rounds the sides off

        def shell(y, surface):
            seam = float(seam_f(x)) + (float(seam_r(x)) - float(seam_f(x))) * (y - a) / (b - a)
            e = np.clip(np.minimum((y - a) / min(rf, (b - a) / 2), (b - y) / min(9, (b - a) / 2)), 0, 1)
            z = seam + (surface(x, y) - seam) * np.sqrt(np.maximum(0, 1 - (1 - e) ** 2)) * end
            return np.stack([np.full(len(y), sx), y, z], 1)
        down = under_lines(a, b)[::-1]
        rings.append(np.concatenate([shell(a + (b - a) * t, face), shell(down, underside)]))
        lines.append(down)
    n = len(rings[0])
    v = np.concatenate(rings)
    f = []
    for i in range(len(rings) - 1):
        for j in range(n):
            p, q = i * n + j, i * n + (j + 1) % n
            k = j - (half + 1)  # on the underside: from line k to k + 1
            if 0 <= k < len(lines[i]) - 1 and min(abs(xs[i]), abs(xs[i + 1])) >= HOLE[0][0] - 0.01 and \
               max(abs(xs[i]), abs(xs[i + 1])) <= HOLE[0][1] + 0.01 and len(lines[i]) - 6 <= k <= len(lines[i]) - 5:
                continue  # the trigger's hole
            f += [[p, q, p + n], [q, q + n, p + n]]
    for i, flip in ((0, False), (len(rings) - 1, True)):
        c = len(v)
        v = np.concatenate([v, rings[i].mean(0)[None]])
        for j in range(n):
            p, q = i * n + j, i * n + (j + 1) % n
            f.append([c, p, q] if flip else [c, q, p])
    return v, np.array(f)


# --- solids -------------------------------------------------------------------
def lathe(profile, sides, at, axis=(0, 0, 1)):
    """profile: (radius, height) from bottom to top, turned about axis at a point."""
    axis = np.array(axis, float) / np.linalg.norm(axis)
    u = np.cross(axis, [0, 1, 0] if abs(axis[1]) < 0.9 else [1, 0, 0])
    u /= np.linalg.norm(u)
    w = np.cross(axis, u)
    a = np.arange(sides) * 2 * np.pi / sides
    v, f = [], []
    for r, h in profile:
        v.append(np.array(at) + axis * h + r * (np.cos(a)[:, None] * u + np.sin(a)[:, None] * w))
    for i in range(len(profile) - 1):
        for j in range(sides):
            p, q = i * sides + j, i * sides + (j + 1) % sides
            f += [[p, q, p + sides], [q, q + sides, p + sides]]
    v = np.concatenate(v)
    c = len(v)
    v = np.concatenate([v, (np.array(at) + axis * profile[-1][1])[None]])
    f += [[c, c - sides + j, c - sides + (j + 1) % sides] for j in range(sides)]
    return v, np.array(f)


def on_face(x, y):
    """the face's point and outward normal at x, y"""
    z = lambda a, b: float(face(abs(a), np.array([b]))[0])
    n = np.array([z(x - 2, y) - z(x + 2, y), z(x, y - 2) - z(x, y + 2), 4.0])
    return np.array([x, y, z(x, y)]), n / np.linalg.norm(n)


def button(x, y, r, height, sides):
    p, n = on_face(x, y)
    return lathe([(r, -1), (r, height * 0.6), (r * 0.7, height)], sides, p, n)


def stick(x, y):
    p, n = on_face(x, y)
    n = (n + [0, 0, 2]) / np.linalg.norm(n + [0, 0, 2])
    collar = lathe([(16, -2.5), (14, 2.5), (11.5, 2.5), (10, -1)], 18, p, n)
    cap = lathe([(4, 0), (4, 7), (9.5, 9), (9.5, 11), (7.5, 12), (6, 11.2)], 16, p, n)
    return [collar, cap]


def dpad(x, y):
    p, n = on_face(x, y)
    n = (n + [0, 0, 2]) / np.linalg.norm(n + [0, 0, 2])
    ring = lathe([(16, -2), (14.5, 2), (12.5, 2), (11.5, 0.5)], 18, p, n)
    a, b = 3.4, 10.5
    cross = [(a, a), (a, b), (-a, b), (-a, a), (-b, a), (-b, -a), (-a, -a), (-a, -b), (a, -b), (a, -a), (b, -a), (b, a)]
    v = np.array([[p[0] + i, p[1] + j, p[2] + h] for h in (0, 3.6) for i, j in cross] + [[p[0], p[1], p[2] + 2.6]])
    m = len(cross)
    f = []
    for j in range(m):
        k = (j + 1) % m
        f += [[j, k, j + m], [k, k + m, j + m], [2 * m, j + m, k + m]]
    return [ring, (v, np.array(f))]


def trigger(side):
    """a blade hung from a pin inside the shell: the finger's hollow in front, the
    tip out of the hole, the flat body reaching back into the fin; 12 mm wide"""
    outline = np.array([(-45.3, -12), (-44, -18), (-44.1, -24), (-45.3, -30), (-47, -34), (-47.4, -36.4), (-45.8, -37.9),
                        (-42.5, -37.4), (-38.6, -34.3), (-33, -33), (-28.5, -30.5), (-25.5, -26), (-26.5, -20), (-34, -13)])
    n, middle = len(outline), outline.mean(0)
    away = outline - middle
    inner = middle + away * (1 - 1.1 / np.linalg.norm(away, axis=1))[:, None]
    v = np.concatenate([np.column_stack([np.full(n, side * 44.75 + x), o])
                        for x, o in ((-6, inner), (-5, outline), (5, outline), (6, inner), (-6, inner), (6, inner))]
                       + [[[side * 44.75 - 6, *middle], [side * 44.75 + 6, *middle]]])
    f = []
    for j in range(n):
        k = (j + 1) % n
        for i in range(3):
            f += [[i * n + j, i * n + k, i * n + n + j], [i * n + k, i * n + n + k, i * n + n + j]]
        f += [[6 * n, 4 * n + k, 4 * n + j], [6 * n + 1, 5 * n + j, 5 * n + k]]  # the flat sides, corners of their own
    return v, np.array(f)


def model():
    parts = [('body', [body()])]
    controls = stick(-49.5, -29) + stick(23.5, -0.5) + dpad(-25.5, -0.5)
    controls += [button(-65, -10, 3.5, 2, 10), button(-55.5, 0, 3.5, 2, 10)]
    controls += [trigger(-1), trigger(1)]
    controls.append(lathe([(6, -4), (5, 6), (3.5, 14), (2.2, 15), (2.2, 24)], 10, (0, -46, -27), (0, -1, 0.1)))
    parts.append(('controls', controls))
    p, n = on_face(0, -30)
    parts.append(('jewel', [lathe([(17.5, -2), (17.5, 2.2), (15.5, 2.4), (14.5, 2.2), (10, 3.6), (5, 4.2)], 24, p, n)]))
    for name, x, y, r in (('y', 48.5, -41, 5.6), ('x', 36, -28, 5.6), ('b', 60, -28, 5.6), ('a', 47.5, -15.5, 5.6),
                          ('black', 61, -5, 4.2), ('white', 49.5, 4.5, 4.2)):
        parts.append((name, [button(x, y, r, 3.5, 12)]))
    out = []
    for name, solids in parts:
        v, f, base = [], [], 0
        for a, b in solids:
            v.append(a), f.append(b + base)
            base += len(a)
        v, f = np.concatenate(v) * [1, -1, 1], np.concatenate(f)
        n = np.zeros_like(v)
        g = np.cross(v[f[:, 1]] - v[f[:, 0]], v[f[:, 2]] - v[f[:, 0]])
        for k in range(3):
            np.add.at(n, f[:, k], g)
        n /= np.maximum(np.linalg.norm(n, axis=1), 1e-9)[:, None]
        out.append((name, v, n, f))
    return out


# --- preview --------------------------------------------------------------------
COL = {'y': (235, 180, 30), 'x': (50, 100, 220), 'b': (215, 60, 40), 'a': (90, 170, 60), 'white': (225, 225, 225),
       'black': (25, 25, 25), 'jewel': (70, 120, 50), 'controls': (75, 75, 80), 'body': (115, 118, 122)}


def rot(yaw, tilt):
    a, b = np.radians(yaw), np.radians(tilt)
    ry = np.array([[np.cos(a), 0, np.sin(a)], [0, 1, 0], [-np.sin(a), 0, np.cos(a)]])
    rx = np.array([[1, 0, 0], [0, np.cos(b), -np.sin(b)], [0, np.sin(b), np.cos(b)]])
    return rx @ ry


def render(parts, yaw, tilt, glass, size=560):
    r = rot(yaw, tilt)
    allv = np.concatenate([p[1] for p in parts])
    c = (allv.min(0) + allv.max(0)) / 2
    s = 1 / np.linalg.norm(allv - c, axis=1).max()
    img = np.zeros((size, size, 3)) + ([6, 22, 8] if glass else [235, 235, 235])
    depth = np.full((size, size), -9.0)
    k = size / 2 * 0.98 * 2.5 / 3.5
    for name, v, n, f in parts:
        q, m = (v - c) * s @ r.T, n @ r.T
        eye = q - [0, 0, 3.5]
        facing = abs((m * eye).sum(1)) / np.linalg.norm(eye, axis=1)
        w = 3.5 / -eye[:, 2]
        sx, sy = size / 2 + k * q[:, 0] * w, size / 2 - k * q[:, 1] * w
        for t in f:
            x, y = sx[t], sy[t]
            area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0])
            if abs(area) < 1e-6: continue
            x0, x1 = int(max(0, np.ceil(x.min() - .5))), int(min(size - 1, np.floor(x.max() - .5)))
            y0, y1 = int(max(0, np.ceil(y.min() - .5))), int(min(size - 1, np.floor(y.max() - .5)))
            if x1 < x0 or y1 < y0: continue
            gx, gy = np.meshgrid(np.arange(x0, x1 + 1) + .5, np.arange(y0, y1 + 1) + .5)
            b1 = ((gx - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (gy - y[0])) / area
            b2 = ((x[1] - x[0]) * (gy - y[0]) - (gx - x[0]) * (y[1] - y[0])) / area
            b0 = 1 - b1 - b2
            m_in = (b0 >= 0) & (b1 >= 0) & (b2 >= 0)
            if not m_in.any(): continue
            h = b0 * facing[t[0]] + b1 * facing[t[1]] + b2 * facing[t[2]]
            region = img[y0:y1 + 1, x0:x1 + 1]
            if glass:
                rim, fc = np.array([240., 255, 240, 240]), np.array([160., 216, 160, 64])
                col = rim + (fc - rim) * h[..., None]
                al = col[..., 3:] / 255
                region[m_in] = (region * (1 - al) + col[..., :3] * al)[m_in]
            else:
                z = b0 * q[t[0], 2] + b1 * q[t[1], 2] + b2 * q[t[2], 2]
                nn = b0[..., None] * m[t[0]] + b1[..., None] * m[t[1]] + b2[..., None] * m[t[2]]
                nn /= np.maximum(np.linalg.norm(nn, axis=2), 1e-9)[..., None]
                lit = 0.35 + 0.65 * abs(nn @ (np.array([-.4, .6, .7]) / 1.005))
                d = depth[y0:y1 + 1, x0:x1 + 1]
                ok = m_in & (z > d)
                d[ok] = z[ok]
                region[ok] = (np.array(COL[name]) * lit[..., None])[ok]
    return np.clip(img, 0, 255).astype(np.uint8)


if __name__ == '__main__':
    parts = model()
    print({p[0]: (len(p[1]), len(p[3])) for p in parts}, 'vertices', sum(len(p[1]) for p in parts), 'triangles', sum(len(p[3]) for p in parts))
    if sys.argv[1].endswith('.ovi'):  # view.c's IconHead, then vertices (position, normal) and indices
        v = np.concatenate([np.concatenate([p[1], p[2]], 1) for p in parts]).astype('<f4')
        base = np.cumsum([0] + [len(p[1]) for p in parts])
        f = np.concatenate([p[3] + b for p, b in zip(parts, base)]).astype('<u2')
        with open(sys.argv[1], 'wb') as o:
            o.write(struct.pack('<3I16xI8I', 0x31494956, 0, 5, 1, len(f), len(v), 0, 0, 0, 0, 0, 0))
            o.write(v.tobytes() + f.tobytes())
    else:
      with open(sys.argv[1], 'w') as o:
          base = 1
          for name, v, n, f in parts:
              print('o', name, file=o)
              for a in v: print('v %.2f %.2f %.2f' % tuple(a), file=o)
              for a in n: print('vn %.3f %.3f %.3f' % tuple(a), file=o)
              for a in f + base: print('f ' + ' '.join(f'{i}//{i}' for i in a), file=o)
              base += len(v)
    if len(sys.argv) > 2:
        from PIL import Image
        views = [(0, 0), (35, 20), (90, 0), (180, 0), (215, 25), (135, -20)]
        solid = np.concatenate([np.concatenate([render(parts, a, b, False) for a, b in views[i:i + 3]], 1) for i in (0, 3)], 0)
        glass = np.concatenate([render(parts, 0, 20, True), render(parts, 40, 20, True), render(parts, 200, 20, True)], 1)
        Image.fromarray(np.concatenate([solid, glass], 0)).save(sys.argv[2])
