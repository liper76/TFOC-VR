"""throwsim.py - model of the VR throw pipeline (pull.cpp ComputeThrowVel + thrown-NPC flight) to judge aim.

Units: ws (one real metre of the player's body; uu = ws * WS) and seconds. A throw: hand speed v (m/s) at an elevation
(deg, the hand's own direction), the target straight ahead (gaze on it). Prints, per target distance, the window of hand
speeds that hit and the window of elevations that hit - wider = easier. `python throwsim.py [--speedfix]`.
"""
import math, sys

D2R = math.pi / 180
CHARS = {
    # k: out speed per m/s of hand, in ws/s; cap: ws/s; g: ws/s^2; pad: hit radius round the target box (ws)
    # tgt: target box half extents (horizontal, vertical) in ws; h0: launch point above the target centre (ws)
    'Grimlock -> Insecticon': dict(k=560 / 436, cap=3400 / 436, g=1.35 * 980 / 436, pad=0.14,
                                   tgt=(0.55, 0.35), h0=0.75, assist=True, splash=0.45),
    'Bruticus -> soldier':    dict(k=880 / 897, cap=5200 / 897, g=1.35 * 980 / 897, pad=0.16,
                                   tgt=(0.12, 0.23), h0=1.15, assist=True, splash=1.0),
    'real life, same box':    dict(k=1.0, cap=99.0, g=9.8, pad=0.14, tgt=(0.55, 0.35), h0=0.75, assist=False),
}


def launch(c, v, elev_deg, dist, speedfix=False, yaw_deg=0.0):
    """-> (V horiz ws/s, V vert ws/s, yaw deg after the assist) after the mod's lift, speed map and assist.
    speedfix: the proposed assist - gated by the horizontal angle only, and pulling the speed towards the arc"""
    e = elev_deg * D2R
    if v >= 1.3 and -44 < elev_deg < 33:                       # overhand lift (+6 / +9 deg)
        e += (9.0 if v >= 2.8 else 6.0) * D2R
    V = min(c['k'] * v, c['cap'])
    dx, dz = math.cos(e), math.sin(e)
    yaw = yaw_deg
    if c['assist'] and v >= 1.4:
        hand_h = c['h0'] + 0.25                                 # the assist aims from the hand, above the held body
        tx, tz = dist, -hand_h
        d = math.hypot(tx, tz)
        to = (tx / d, tz / d)
        tgt_e = math.atan2(tz, tx)
        # gaze is on the target: the current gate is 3D (throw within 26 deg of the gaze, 20 deg of the target)
        ang_gaze = math.degrees(math.acos(max(-1, min(1, math.cos(e - tgt_e) * math.cos(yaw * D2R)))))
        if speedfix:
            gate = abs(yaw) < 20 and -20 < math.degrees(e - tgt_e) < 60
        else:
            gate = ang_gaze < 20                        # 26 deg gaze cone and 20 deg target cone, gaze on it
        if 2.5 <= d <= 45 and gate:
            yaw *= 0.82 * 0.72                                  # 18% yaw to the gaze, then 28% to the target
            tof = d / max(V, 400 / 436)
            bx, bz = tx, tz + 0.5 * c['g'] * tof * tof
            bl = math.hypot(bx, bz)
            dx, dz = 0.72 * dx + 0.28 * bx / bl, 0.72 * dz + 0.28 * bz / bl
            n = math.hypot(dx, dz); dx, dz = dx / n, dz / n
            if speedfix:                                        # proposal: pull the speed towards the arc that lands
                need = ballistic_speed(c, dist, -c['h0'], math.atan2(dz, dx))
                if need and 0.6 * V < need < 1.6 * V:
                    V = min(V + 0.5 * (need - V), c['cap'])
    return V * dx, V * dz, yaw


def ballistic_speed(c, x, z, e):
    """speed that, launched at elevation e, passes through (x, z)"""
    ce, te = math.cos(e), math.tan(e)
    den = 2 * ce * ce * (x * te - z)
    return math.sqrt(c['g'] * x * x / den) if den > 0 else None


def hits(c, vx, vz, dist, lat=0.0, splash=False):
    hx, hz = c['tgt']; pad = c['pad']
    if lat >= hx + (c.get('splash', 0) if splash else pad):
        return False
    x, z, t, dt = 0.0, c['h0'], 0.0, 0.002
    floor = -hz
    while t < 6.5 and z > floor - 0.05 and x < dist + hx + 3:
        ox = max(abs(x - dist) - hx, 0.0); oz = max(abs(z) - hz, 0.0)
        if math.hypot(ox, oz) < pad:
            return True
        x += vx * dt; z += vz * dt; vz -= c['g'] * dt; t += dt
    if splash and z <= floor - 0.05:                            # landed: within the splash of the box?
        return math.hypot(max(abs(x - dist) - hx, 0.0), max(lat - hx, 0.0)) < c.get('splash', 0)
    return False


def window(vals, ok):
    good = [x for x, h in zip(vals, ok) if h]
    return (min(good), max(good)) if good else None


def main():
    speedfix = '--speedfix' in sys.argv
    for name, c in CHARS.items():
        print(f'\n{name}: out speed {c["k"]:.2f} x hand, cap at {c["cap"] / c["k"]:.1f} m/s of hand, '
              f'gravity {c["g"]:.2f} ws/s^2 ({9.8 / c["g"]:.1f}x slower fall than life)')
        print('  dist ws | hand speed that hits at 15 deg (+-%)      | elevation that hits at 4 m/s')
        for dist in (3, 5, 8, 12, 16):
            vs = [1.0 + i * 0.01 for i in range(int((min(c['cap'] / c['k'], 25) - 1.0) / 0.01) + 1)]
            ok = [hits(c, *launch(c, v, 15, dist, speedfix)[:2], dist) for v in vs]
            w = window(vs, ok)
            sw = f'{w[0]:.2f}..{w[1]:.2f} m/s (+-{50 * (w[1] - w[0]) / ((w[0] + w[1]) / 2):.0f}%)' if w else 'none'
            if w and w[1] >= vs[-1] - 0.01: sw += ' up to the cap'
            es = [-20 + i * 0.1 for i in range(701)]
            ok = [hits(c, *launch(c, 4.0, e, dist, speedfix)[:2], dist) for e in es]
            we = window(es, ok)
            se = f'{we[0]:.1f}..{we[1]:.1f} deg ({we[1] - we[0]:.1f} wide)' if we else 'none'
            print(f'  {dist:7} | {sw:42} | {se}')


def montecarlo(n=4000):
    import random
    print('\nHit rate of a player who knows the right throw (15 deg up), VR scatter: speed +-15%, '
          'elevation +-5 deg, yaw +-4 deg (1 sigma)')
    print('  %-24s' % 'dist ws' + ''.join(f'{d:>13}' for d in (3, 5, 8, 12, 16)))
    for name, c in CHARS.items():
        for fix in ((False, True, 'splash') if c['assist'] else (False,)):
            row = []
            for dist in (3, 5, 8, 12, 16):
                e = (15 + 9) * D2R
                need = ballistic_speed(c, dist, -c['h0'], e)
                v0 = need / c['k'] if need else None
                if not v0 or v0 > c['cap'] / c['k'] * 1.02: row.append('out of reach'); continue
                rnd = random.Random(dist); hit = 0
                for _ in range(n):
                    v = v0 * (1 + rnd.gauss(0, 0.15)); el = 15 + rnd.gauss(0, 5); yw = rnd.gauss(0, 4)
                    vx, vz, yaw = launch(c, v, el, dist, fix, yw)
                    lat = math.tan(abs(yaw) * D2R) * dist
                    if hits(c, vx, vz, dist, lat, fix == 'splash'): hit += 1
                row.append(f'{100 * hit / n:.0f}%')
            print('  %-24s' % (name.split(' ->')[0] + (' + fix + splash' if fix == 'splash' else ' + fix' if fix else (' now' if c['assist'] else ''))) + ''.join(f'{r:>13}' for r in row))


if __name__ == '__main__':
    main()
    if '--mc' in sys.argv: montecarlo()
