# SPDX-License-Identifier: MIT
# Copyright (c) mochimochi-man / Uh
"""Read SYMPHONY.BNK back and check it: header and tables, zone ranges and order, loop seams,
and tuning (root_hz against the note name in SOURCES.json, and against an independent YIN estimate).
With --render DIR, also writes a few zones as "attack + three loops" WAVs and checks their seams."""
from pathlib import Path
import argparse, json, math, struct, sys
import numpy as np

RATE = 44100


def read_bank(path):
    b = path.read_bytes()
    magic, version, n_inst, n_zone, pcm_offset, pcm_samples = struct.unpack_from('<8s5I', b, 0)
    reserved = struct.unpack_from('<3I', b, 28)
    insts = [struct.unpack_from('<2B2x2I', b, 40 + 12 * i) for i in range(n_inst)]
    zbase = 40 + 12 * n_inst
    zones = []
    for i in range(n_zone):
        off, length, ls, le, rate, root, gain, dyn, rr = struct.unpack_from('<5I2f2B2x', b, zbase + 32 * i)
        zones.append(dict(i=i, offset=off, length=length, loop_start=ls, loop_end=le, rate=rate, root=root,
                          gain=gain, dyn=dyn, rr=rr))
    return b, dict(magic=magic, version=version, n_inst=n_inst, n_zone=n_zone, pcm_offset=pcm_offset,
                   pcm_samples=pcm_samples, reserved=reserved, table_end=zbase + 32 * n_zone), insts, zones


def yin(x, fmin, fmax, frame=4096, hop=2048, threshold=0.15):
    """Median YIN fundamental of x between fmin and fmax (None if no frame is voiced)."""
    tmin, tmax = max(2, int(RATE / fmax)), min(frame - 2, int(RATE / fmin) + 2)
    out = []
    for s in range(0, len(x) - frame - tmax, hop):
        w = x[s:s + frame + tmax]
        n = 1 << int(math.ceil(math.log2(2 * len(w))))
        e = np.concatenate(([0.0], np.cumsum(w ** 2)))
        # d(tau) over a window of `frame` samples
        corr = np.fft.irfft(np.fft.rfft(w[:frame], n).conj() * np.fft.rfft(w, n), n)[:tmax + 1]
        taus = np.arange(tmax + 1)
        d = e[frame] + (e[taus + frame] - e[taus]) - 2 * corr
        d[0] = 0
        cmnd = d * np.arange(tmax + 1) / np.maximum(np.cumsum(d), 1e-20)
        cmnd[0] = 1
        cand = np.flatnonzero(cmnd[tmin:tmax] < threshold)
        if not len(cand):
            continue
        t = tmin + int(cand[0])
        while t + 1 < tmax and cmnd[t + 1] < cmnd[t]:
            t += 1
        a, bb, c = cmnd[t - 1], cmnd[t], cmnd[t + 1]
        den = a - 2 * bb + c
        tt = t + (0.5 * (a - c) / den if den > 0 else 0)
        out.append(RATE / tt)
    return float(np.median(out)) if out else None


def fundamental_db(x, f0):
    """How far (dB) the spectral peak at f0 stands above the median of the band f0/2..3f0/2."""
    seg = x[:1 << 16] * np.hanning(min(len(x), 1 << 16))
    n = 1 << 19
    mag = np.abs(np.fft.rfft(seg, n))
    hz = RATE / n
    peak = mag[int(f0 * 0.985 / hz):int(f0 * 1.015 / hz) + 1].max()
    band = mag[int(f0 * 0.5 / hz):int(f0 * 1.5 / hz)]
    return 20 * math.log10(peak / (np.median(band) + 1e-12))


def seam(x, ls, le, root):
    """How the wrap le-1 -> ls compares with the loop's own sample steps.
    step: |x[ls]-x[le-1]| over the 99.9th percentile of |first difference|.
    curve: error of the linear prediction 2x[le-1]-x[le-2] over the same percentile of |second difference|.
    level: dB step between the stretch before the wrap and the one after it (10 ms or three periods),
    and the 99th percentile of the same step taken inside the loop."""
    loop = x[ls:le]
    d1 = np.abs(np.diff(loop))
    d2 = np.abs(np.diff(loop, 2))
    step = abs(x[ls] - x[le - 1]) / (np.percentile(d1, 99.9) + 1e-9)
    curve = abs(x[ls] - (2 * x[le - 1] - x[le - 2])) / (np.percentile(d2, 99.9) + 1e-9)
    w = max(int(0.01 * RATE), int(3 * RATE / root))
    def db_step(a, b):
        return 20 * math.log10((math.sqrt(np.mean(b ** 2)) + 1e-9) / (math.sqrt(np.mean(a ** 2)) + 1e-9))
    inside = [abs(db_step(loop[p - w:p], loop[p:p + w])) for p in range(w, len(loop) - w, max(1, w // 3))]
    return step, curve, db_step(x[le - w:le], x[ls:ls + w]), float(np.percentile(inside, 99))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('bank', type=Path, nargs='?', default=Path.home() / '.cache/98pi_symphony/out/SYMPHONY.BNK')
    ap.add_argument('--sources', type=Path, default=None)
    ap.add_argument('--render', type=Path, default=None)
    args = ap.parse_args()
    b, h, insts, zones = read_bank(args.bank)
    src = json.loads((args.sources or args.bank.with_name('SOURCES.json')).read_text(encoding='utf-8'))['zones']
    errors, flagged, overtone = [], [], []

    def err(msg):
        errors.append(msg)

    # header and tables
    if h['magic'] != b'98SYMBK1': err('magic %r' % h['magic'])
    if h['version'] != 1: err('version %d' % h['version'])
    if any(h['reserved']): err('reserved not zero')
    if h['pcm_offset'] < h['table_end'] or h['pcm_offset'] % 2: err('pcm_offset %d' % h['pcm_offset'])
    if len(b) != h['pcm_offset'] + 2 * h['pcm_samples']: err('file size %d != %d' % (len(b), h['pcm_offset'] + 2 * h['pcm_samples']))
    if len(src) != h['n_zone']: err('SOURCES.json has %d zones, bank %d' % (len(src), h['n_zone']))
    pcm = np.frombuffer(b, dtype='<i2', offset=h['pcm_offset'], count=h['pcm_samples']).astype(np.float64) / 32768
    nxt = 0
    seen = set()
    for iid, art, first, n in insts:
        if first != nxt: err('inst %d/%d first_zone %d, expected %d' % (iid, art, first, nxt))
        if n == 0: err('inst %d/%d has no zones' % (iid, art))
        if not (iid <= 22 and art <= 4): err('inst %d/%d out of range' % (iid, art))
        if (iid, art) in seen: err('inst %d/%d twice' % (iid, art))
        seen.add((iid, art))
        keys = [(zones[k]['root'], zones[k]['dyn'], zones[k]['rr']) for k in range(first, first + n)]
        if keys != sorted(keys): err('inst %d/%d zones not ordered by root, dyn, rr' % (iid, art))
        for k in range(first, first + n):
            zones[k]['id'], zones[k]['art'] = iid, art
        nxt = first + n
    if nxt != h['n_zone']: err('instrument table covers %d of %d zones' % (nxt, h['n_zone']))
    if [p for p in zip(insts, insts[1:]) if p[0][:2] >= p[1][:2]]: err('instrument table not ordered')
    spans = sorted((z['offset'], z['offset'] + z['length']) for z in zones)
    for (a0, a1), (b0, b1) in zip(spans, spans[1:]):
        if b0 < a1: err('zones overlap at %d' % b0)
    for z, s in zip(zones, src):
        tag = '%2d/%d dyn%d rr%d %s' % (z['id'], z['art'], z['dyn'], z['rr'], s['path'].split('/')[-1])
        z['tag'], z['src'] = tag, s
        if s['offset'] != z['offset'] or s['id'] != z['id'] or s['art'] != z['art']: err(tag + ': SOURCES.json mismatch')
        if z['offset'] + z['length'] > h['pcm_samples'] or z['length'] == 0: err(tag + ': out of range')
        if z['rate'] != RATE: err(tag + ': rate %d' % z['rate'])
        if z['dyn'] > 1: err(tag + ': dyn %d' % z['dyn'])
        if not (z['gain'] > 0 and math.isfinite(z['gain'])): err(tag + ': gain %r' % z['gain'])
        if not (z['root'] > 0 and math.isfinite(z['root'])): err(tag + ': root %r' % z['root'])
        if z['loop_end']:
            if not (z['loop_start'] < z['loop_end'] <= z['length']): err(tag + ': loop %d..%d' % (z['loop_start'], z['loop_end']))
        elif z['loop_start']:
            err(tag + ': one-shot with loop_start')
        x = pcm[z['offset']:z['offset'] + z['length']]
        z['x'] = x
        peak = np.abs(x).max()
        if not 0.85 < peak < 0.95: flagged.append(tag + ': peak %.3f' % peak)
        body = x[z['loop_start']:z['loop_end']] if z['loop_end'] else x[:int(0.3 * RATE)]
        level = 20 * math.log10(z['gain'] * math.sqrt(np.mean(body ** 2)))
        if abs(level + 20) > 0.05: flagged.append(tag + ': gain gives %.2f dBFS' % level)
        if not z['loop_end'] and abs(x[-1]) > 1e-3: flagged.append(tag + ': one-shot ends at %.4f' % x[-1])

    # loop seams
    print('== loops (step / curve: wrap vs 99.9th percentile of the loop\'s own differences; level: dB step)')
    worst = []
    for z in zones:
        if not z['loop_end']:
            continue
        step, curve, level, inside = seam(z['x'], z['loop_start'], z['loop_end'], z['root'])
        worst.append((max(step, curve), z['tag'], step, curve, level, inside, (z['loop_end'] - z['loop_start']) / RATE))
        if step > 1 or curve > 1 or abs(level) > max(3.0, inside):
            flagged.append(z['tag'] + ': seam step %.2f curve %.2f level %+.1f dB (inside p99 %.1f)' % (step, curve, level, inside))
    worst.sort(reverse=True)
    for w in worst[:8]:
        print('  %-62s step %.3f curve %.3f level %+.2f dB (inside p99 %.1f)  loop %.2f s' % w[1:])
    print('  %d loops, max step %.3f, max curve %.3f, max |level| %.2f dB' % (
        len(worst), max(w[2] for w in worst), max(w[3] for w in worst), max(abs(w[4]) for w in worst)))
    print('  loops whose level step exceeds 3 dB: ' + ', '.join('%s %+.1f (inside p99 %.1f)' % (w[1], w[4], w[5])
                                                          for w in worst if abs(w[4]) > 3))

    # tuning
    print('== tuning (cents: root vs note name; yin: independent estimate vs root)')
    rows = []
    for z in zones:
        s = z['src']
        if 'expected_hz' not in s:
            continue
        cents = 1200 * math.log2(z['root'] / s['expected_hz'])
        x = z['x']
        region = x[z['loop_start']:z['loop_end']] if z['loop_end'] else x[int(0.03 * RATE):int(0.6 * RATE)]
        f = yin(region, s['expected_hz'] / 2.2, min(s['expected_hz'] * 2.2, 8000))
        ycents = None if f is None else 1200 * math.log2(f / z['root'])
        rows.append((z['tag'], z['root'], s['expected_hz'], cents, ycents))
        if abs(cents) > 50:
            flagged.append('%s: root %.2f Hz is %+.0f cents from %s' % (z['tag'], z['root'], cents, s['note']))
        if ycents is not None and abs(ycents) > 50:
            prom = fundamental_db(region, z['root'])
            if prom >= 20:  # YIN took an overtone; the fundamental itself is there
                overtone.append('%s: YIN %.1f Hz (%+.0f cents), fundamental %.2f Hz stands %.0f dB out' % (
                    z['tag'], f, ycents, z['root'], prom))
                continue
            flagged.append('%s: YIN %.2f Hz is %+.0f cents from root %.2f' % (z['tag'], f, ycents, z['root']))
    c = np.array([r[3] for r in rows])
    yc = np.array([r[4] for r in rows if r[4] is not None])
    print('  %d pitched zones: name cents mean %+.1f, |max| %.1f; YIN voiced on %d zones, |max| %.1f cents before the overtone check below; '
          'YIN unvoiced on %d' % (len(rows), c.mean(), np.abs(c).max(), len(yc), np.abs(yc).max(),
                                  sum(r[4] is None for r in rows)))
    tim = [(z['tag'], z['root']) for z in zones if z['id'] == 16]
    print('  timpani roots: ' + ', '.join('%s %.1f' % (t.split()[0] + ' ' + t.split()[-1][:16], r) for t, r in tim))

    for o in overtone:
        print('  info', o)
    if args.render:
        render(args.render, zones, flagged)

    print('== result: %d errors, %d flagged' % (len(errors), len(flagged)))
    for e in errors:
        print('  ERROR', e)
    for f in flagged:
        print('  FLAG ', f)
    sys.exit(1 if errors else 0)


def render(out, zones, flagged):
    """Attack + three loops of one string, wind, brass and percussion zone, written as WAV and checked."""
    out.mkdir(parents=True, exist_ok=True)
    picks = [(0, 0, 1), (6, 0, 0), (10, 0, 1), (16, 3, 0)]   # violins dyn1, oboe, trumpet dyn1, timpani roll
    print('== rendered attack + 3 loops')
    for iid, art, dyn in picks:
        cand = [z for z in zones if z['id'] == iid and z['art'] == art and z['dyn'] == dyn]
        z = cand[len(cand) // 2]
        x, ls, le = z['x'], z['loop_start'], z['loop_end']
        y = np.concatenate([x[:le]] + [x[ls:le]] * 3)
        name = '%02d_%d_%s.wav' % (iid, art, Path(z['src']['path']).stem)
        q = np.clip(np.rint(y * 32767), -32767, 32767).astype('<i2').tobytes()
        (out / name).write_bytes(b'RIFF' + struct.pack('<I', 36 + len(q)) + b'WAVEfmt ' +
                                 struct.pack('<IHHIIHH', 16, 1, 1, RATE, RATE * 2, 2, 16) + b'data' + struct.pack('<I', len(q)) + q)
        d1 = np.abs(np.diff(y))
        ref = np.percentile(np.abs(np.diff(x[ls:le])), 99.9)
        res = []
        for k in range(3):
            p = le + k * (le - ls)          # first sample after the k-th wrap
            local = d1[p - 1]
            near = d1[p - 2205:p + 2205]
            res.append('wrap%d step %.3f (local max %.3f) ' % (k + 1, local / ref, near.max() / ref))
            if local / ref > 1:
                flagged.append('%s: rendered wrap %d step %.2f' % (name, k + 1, local / ref))
        print('  %-48s %s' % (name, ' '.join(res)))


if __name__ == '__main__':
    main()
