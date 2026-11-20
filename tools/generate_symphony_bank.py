# SPDX-License-Identifier: MIT
# Copyright (c) mochimochi-man / Uh
"""Build SYMPHONY.BNK, the Symphony sample bank, from CC0 VSCO 2 Community Edition.

Layout (little endian; see SYMPHONY_DESIGN.md chapter 5):
  BankHeader { char magic[8] "98SYMBK1"; u32 version, n_inst, n_zone, pcm_offset, pcm_samples, reserved[3]; }  40 bytes
  BankInst   { u8 id, art, pad[2]; u32 first_zone, n_zone; }                                              12 bytes
  BankZone   { u32 offset, length, loop_start, loop_end, rate; f32 root_hz, gain; u8 dyn, rr, pad[2]; }    32 bytes
  PCM        signed 16-bit mono at 44100 Hz; zone offsets/lengths are in samples from pcm_offset.

Sustains keep the recorded attack and loop about 2.5 s of the steadiest part of the
recording with a 0.25 s equal-power crossfade (no flattening). Short notes, pizzicati
and hits are one-shots with a 30 ms tail fade. Every zone's PCM peaks at 0.9 and its
gain brings the sustain (or the first 0.3 s of a one-shot) to -20 dBFS RMS.

Only WAV files from the pinned VSCO-2-CE commit are used. Python, NumPy and SciPy only."""
from pathlib import Path
import argparse, hashlib, json, math, re, struct, sys, time
import urllib.parse, urllib.request
import numpy as np
from scipy.signal import resample_poly

COMMIT = '440300901dfe9275fd84e0b7763af1f8443ae62e'
RAW = 'https://raw.githubusercontent.com/sgossner/VSCO-2-CE/' + COMMIT + '/'
RATE = 44100
PEAK = 0.9
TARGET_RMS = 10 ** (-20 / 20)
ATTACK = int(0.40 * RATE)     # recorded attack kept before the loop
LOOP = int(2.50 * RATE)       # loop length
XFADE = int(0.25 * RATE)      # loop crossfade
TAIL_FADE = int(0.030 * RATE)
MAX_BYTES = 80 * 1048576

SUSTAIN, SHORT, PIZZ, ROLL, HIT = 0, 1, 2, 3, 4
NAMES = ['violins', 'violas', 'celli', 'basses', 'flute', 'piccolo', 'oboe', 'clarinet', 'bassoon', 'horn', 'trumpet',
         'trombone', 'tuba', 'harp', 'glock', 'xylo', 'timpani', 'snare', 'bass drum', 'cymbal clash', 'cymbal susp',
         'gong', 'triangle']

# Pitched groups: (id, art, directory, notes wanted (0 = all), layers, round robins, kind, seconds, octave, harmonics)
#   layers: ('dyn', weak_tags, strong_tags) gives dyn 0 / dyn 1 when both exist,
#           ('one', preferred_tags) gives dyn 0 only.
#   octave: VSCO orchestral labels sit one octave below scientific pitch (+1); the harp is labelled scientifically (0).
PITCHED = [
    (0, SUSTAIN, 'Strings/Violin Section/susVib', 10, ('dyn', ['v1'], ['v2']), [None], 'sustain', 3.0, 1, 8),
    (0, SHORT, 'Strings/Violin Section/Spic', 10, ('one', ['v2', 'v1']), [1, 2], 'oneshot', 0.6, 1, 8),
    (0, PIZZ, 'Strings/Violin Section/Pizz', 9, ('one', ['v2', 'v1']), [1], 'oneshot', 1.2, 1, 8),
    (1, SUSTAIN, 'Strings/Viola Section/susvib', 9, ('dyn', ['v1'], ['v2']), [None], 'sustain', 3.0, 1, 8),
    (1, SHORT, 'Strings/Viola Section/spic', 9, ('one', ['v2', 'v1']), [1, 2], 'oneshot', 0.6, 1, 8),
    (1, PIZZ, 'Strings/Viola Section/pizz', 8, ('one', ['v2', 'v1']), [1], 'oneshot', 1.2, 1, 8),
    (2, SUSTAIN, 'Strings/Cello Section/susvib', 10, ('dyn', ['v1'], ['v3']), [None], 'sustain', 3.0, 1, 8),
    (2, SHORT, 'Strings/Cello Section/spic', 9, ('one', ['v2', 'v1']), [1, 2], 'oneshot', 0.6, 1, 8),
    (2, PIZZ, 'Strings/Cello Section/pizzT', 9, ('one', ['v2', 'v1']), [1], 'oneshot', 1.2, 1, 8),
    (3, SUSTAIN, 'Strings/Solo Contrabass/SusVib', 8, ('dyn', ['v1'], ['v3']), [None], 'sustain', 3.0, 1, 8),
    (3, SHORT, 'Strings/Solo Contrabass/Spic', 7, ('one', ['v1', 'v3']), [1, 2], 'oneshot', 0.6, 1, 8),
    (3, PIZZ, 'Strings/Solo Contrabass/Pizz', 7, ('one', ['v1', 'v3']), [1], 'oneshot', 1.2, 1, 8),
    (4, SUSTAIN, 'Woodwinds/Flute/susvib', 8, ('one', ['v1']), [None], 'sustain', 3.0, 1, 8),
    (4, SHORT, 'Woodwinds/Flute/stac', 7, ('one', ['v2', 'v1']), [1], 'oneshot', 0.6, 1, 8),
    (5, SUSTAIN, 'Woodwinds/Piccolo/Sus', 0, ('one', [None]), [None], 'sustain', 3.0, 1, 8),
    (5, SHORT, 'Woodwinds/Piccolo/Stac', 0, ('one', [None]), [None], 'oneshot', 0.6, 1, 8),
    (6, SUSTAIN, 'Woodwinds/Oboe/Vib', 8, ('one', ['v3', 'v1']), [None], 'sustain', 3.0, 1, 8),
    (6, SHORT, 'Woodwinds/Oboe/Stacc', 7, ('one', ['v2', 'v3', 'v1']), [1], 'oneshot', 0.6, 1, 8),
    (7, SUSTAIN, 'Woodwinds/Clarinet/susLong', 9, ('one', ['v2', 'v3', 'v1']), [None], 'sustain', 3.0, 1, 8),
    (7, SHORT, 'Woodwinds/Clarinet/stac', 7, ('one', ['v2', 'v3', 'v1']), [1], 'oneshot', 0.6, 1, 8),
    (8, SUSTAIN, 'Woodwinds/Bassoon/sus', 8, ('one', ['v2', 'v1']), [None], 'sustain', 3.0, 1, 8),
    (8, SHORT, 'Woodwinds/Bassoon/stac', 7, ('one', ['v2', 'v1']), [1], 'oneshot', 0.6, 1, 8),
    (9, SUSTAIN, 'Brass/F Horn/sus', 9, ('dyn', ['v1'], ['v3', 'v2']), [None], 'sustain', 3.0, 1, 8),
    (9, SHORT, 'Brass/F Horn/stac', 7, ('one', ['v2', 'v1']), [1], 'oneshot', 0.6, 1, 8),
    (10, SUSTAIN, 'Brass/Trumpet/sus', 8, ('dyn', ['v1'], ['v3']), [1], 'sustain', 3.0, 1, 8),
    (10, SHORT, 'Brass/Trumpet/stac', 7, ('one', ['v2', 'v1']), [1], 'oneshot', 0.6, 1, 8),
    (11, SUSTAIN, 'Brass/Tenor Trombone/sus', 9, ('dyn', ['v1'], ['v3', 'v2']), [None], 'sustain', 3.0, 1, 8),
    (11, SHORT, 'Brass/Tenor Trombone/stac', 7, ('one', ['v2', 'v1']), [1], 'oneshot', 0.6, 1, 8),
    (12, SUSTAIN, 'Brass/Tuba/sus', 7, ('one', ['v2', 'v1']), [1], 'sustain', 3.0, 1, 8),
    (12, SHORT, 'Brass/Tuba/stac', 6, ('one', ['v2', 'v1']), [1], 'oneshot', 0.6, 1, 8),
    (13, HIT, 'Strings/Harp', 12, ('one', [None]), [None], 'oneshot', 2.5, 0, 4),
    (14, HIT, 'Percussion/Glock', 0, ('one', [None]), [None], 'oneshot', 2.0, 1, 1),
    (15, HIT, 'Percussion/Xylo', 0, ('one', [None]), [None], 'oneshot', 1.0, 1, 1),
]
# Unpitched or unlabelled groups: (id, art, [(path, dyn, rr)], kind, seconds)
TIMPANI = 16
FIXED = [
    (16, HIT, [('Percussion/Timpani/Timpani%d_Hit_v%d_rr1_Sum.wav' % (d, v), dyn, 0)
               for d in range(1, 6) for v, dyn in ((1, 0), (3, 1))], 'oneshot', 2.5),
    (16, ROLL, [('Percussion/Timpani/Rolls/Timpani%d_Roll_v3_rr1_Sum.wav' % d, 0, 0) for d in range(1, 6)], 'roll', 3.0),
    (17, HIT, [('Percussion/Snare2-HitSN_v7_rr1_Sum.wav', 0, 0), ('Percussion/Snare2-HitSN_v7_rr2_Sum.wav', 0, 1),
               ('Percussion/Snare2-HitSN_v9_rr1_Sum.wav', 0, 2), ('Percussion/Snare2-HitSN_v9_rr2_Sum.wav', 0, 3)],
     'oneshot', 0.8),
    (17, ROLL, [('Percussion/Snare2-rollSN_v5_rr1_Sum.wav', 0, 0)], 'roll', 2.0),
    (18, HIT, [('Percussion/BDrumNewhit_v6_rr1_Sum.wav', 0, 0), ('Percussion/BDrumNewhit_v6_rr2_Sum.wav', 0, 1),
               ('Percussion/BDrumNewhit_v7_rr1_Sum.wav', 0, 2)], 'oneshot', 1.5),
    (19, HIT, [('VSCO 1 Percussion/varMetal/Cymbals/clash/crash_hit_ff_loose.wav', 0, 0),
               ('VSCO 1 Percussion/varMetal/Cymbals/clash/crash_hit_fff_loose.wav', 0, 1)], 'oneshot', 4.0),
    # three strengths: mp is the weak layer, f and fff alternate as the strong one
    (20, HIT, [('Percussion/susCymb1-hit_mp_rr1.wav', 0, 0), ('Percussion/susCymb1-hit_f_rr1.wav', 1, 0),
               ('Percussion/susCymb1-hit_fff_rr1.wav', 1, 1)], 'oneshot', 4.0),
    (21, HIT, [('Percussion/gongHit_f.wav', 0, 0)], 'oneshot', 6.0),
    (22, HIT, [('Percussion/Triangle3-Hit_v2_rr1_Sum.wav', 0, 0), ('Percussion/Triangle3-Hit_v2_rr2_Sum.wav', 0, 1)],
     'oneshot', 2.0),
]
UNPITCHED_HZ = 100.0

SEMI = {'C': 0, 'D': 2, 'E': 4, 'F': 5, 'G': 7, 'A': 9, 'B': 11}


def parse_name(name):
    """Note, velocity layer, round robin and take from a VSCO file name."""
    stem = name[:-4]
    m = re.search(r'(?:^|_)([A-G])(#?)(\d)(?=_|$)', stem)
    note = m and (m[1] + m[2] + m[3])
    midi_label = m and ((int(m[3]) + 1) * 12 + SEMI[m[1]] + (1 if m[2] else 0))
    v = re.search(r'_(v\d)(?=_|$)', stem)
    rr = re.search(r'_rr?(\d)(?=_|$)', stem, re.I)
    take = re.search(r'_v\d_(\d)$', stem)
    return dict(note=note, midi_label=midi_label, v=v and v[1], rr=int(rr[1]) if rr else None,
                take=int(take[1]) if take else None)


def spread(notes, count):
    """Pick count notes (midi sorted) evenly over the whole range, ends included."""
    if count == 0 or count >= len(notes):
        return list(notes)
    lo, hi = notes[0], notes[-1]
    left = list(notes)
    chosen = []
    for i in range(count):
        target = lo + (hi - lo) * i / (count - 1)
        best = min(left, key=lambda n: abs(n - target))
        chosen.append(best)
        left.remove(best)
    return sorted(chosen)


# ---------------------------------------------------------------- input

def fetch(cache, path):
    local = cache / path
    if local.exists() and local.stat().st_size > 0:
        return local
    local.parent.mkdir(parents=True, exist_ok=True)
    url = RAW + urllib.parse.quote(path)
    for attempt in range(5):
        try:
            req = urllib.request.Request(url, headers={'User-Agent': 'curl/8.4.0'})
            with urllib.request.urlopen(req, timeout=60) as r:
                data = r.read()
            tmp = local.with_name(local.name + '.part')
            tmp.write_bytes(data)
            tmp.replace(local)
            print('  fetched', path, len(data), flush=True)
            return local
        except Exception as e:  # network errors: back off and retry
            print('  retry', attempt + 1, path, e, flush=True)
            time.sleep(2 + 3 * attempt)
    raise SystemExit('download failed: ' + path)


def read_wav(path):
    """Mono float64 and sample rate from a RIFF WAVE (PCM 8/16/24/32 bit or IEEE float)."""
    b = path.read_bytes()
    if b[:4] != b'RIFF' or b[8:12] != b'WAVE':
        raise SystemExit('not a WAV file: %s' % path)
    pos = 12
    fmt = data = None
    while pos + 8 <= len(b):
        cid, size = b[pos:pos + 4], struct.unpack('<I', b[pos + 4:pos + 8])[0]
        body = b[pos + 8:pos + 8 + size]
        if cid == b'fmt ':
            fmt = body
        elif cid == b'data':
            data = body
        pos += 8 + size + (size & 1)
    if fmt is None or data is None:
        raise SystemExit('broken WAV file: %s' % path)
    tag, ch, rate, _, align, bits = struct.unpack('<HHIIHH', fmt[:16])
    if tag == 0xFFFE:
        tag = struct.unpack('<H', fmt[24:26])[0]
    width = bits // 8
    n = len(data) // (width * ch)
    data = data[:n * width * ch]
    if tag == 3:
        x = np.frombuffer(data, dtype='<f4' if bits == 32 else '<f8').astype(np.float64)
    elif tag == 1 and bits == 8:
        x = (np.frombuffer(data, dtype=np.uint8).astype(np.float64) - 128) / 128
    elif tag == 1 and bits == 16:
        x = np.frombuffer(data, dtype='<i2').astype(np.float64) / 32768
    elif tag == 1 and bits == 24:
        u = np.frombuffer(data, dtype=np.uint8).reshape(-1, 3).astype(np.int32)
        v = u[:, 0] | (u[:, 1] << 8) | (u[:, 2] << 16)
        x = (np.where(v >= 1 << 23, v - (1 << 24), v)).astype(np.float64) / (1 << 23)
    elif tag == 1 and bits == 32:
        x = np.frombuffer(data, dtype='<i4').astype(np.float64) / 2147483648
    else:
        raise SystemExit('unsupported WAV format %d/%d bit: %s' % (tag, bits, path))
    return x.reshape(-1, ch).mean(axis=1), rate


def load(cache, path):
    local = fetch(cache, path)
    x, rate = read_wav(local)
    if rate != RATE:
        g = math.gcd(rate, RATE)
        x = resample_poly(x, RATE // g, rate // g)
    x = x - x.mean()
    return local, x


# ---------------------------------------------------------------- analysis

def rms_frames(x, hop):
    n = len(x) // hop
    if n == 0:
        return np.zeros(1)
    return np.sqrt(np.mean(x[:n * hop].reshape(n, hop) ** 2, axis=1) + 1e-20)


def trim_head(x):
    """Drop the silence before the note; keep 3 ms before the onset so the attack stays whole."""
    hop = int(0.001 * RATE)
    env = rms_frames(x, hop)
    above = np.flatnonzero(env > env.max() * 0.01)
    start = max(0, int(above[0]) * hop - int(0.003 * RATE)) if len(above) else 0
    x = x[start:].copy()
    ramp = min(len(x), int(0.001 * RATE))
    x[:ramp] *= np.linspace(0, 1, ramp)
    return x, start


def measure_pitch(x, expected, harmonics, span_semi=1.0):
    """Fundamental near expected (within span_semi): harmonic sum over a zero-padded spectrum,
    scanned in 1-cent steps and refined with a parabola."""
    seg = x[:1 << 17] * np.hanning(min(len(x), 1 << 17))
    nfft = 1 << 20
    mag = np.abs(np.fft.rfft(seg, nfft))
    binhz = RATE / nfft
    cents = np.arange(-100 * span_semi, 100 * span_semi + 1)
    f = expected * 2 ** (cents / 1200)
    score = np.zeros(len(f))
    for k in range(1, harmonics + 1):
        fk = f * k
        ok = fk < 16000
        idx = fk / binhz
        i0 = np.floor(idx).astype(int)
        frac = idx - i0
        val = mag[np.clip(i0, 0, len(mag) - 2)] * (1 - frac) + mag[np.clip(i0 + 1, 0, len(mag) - 1)] * frac
        score += np.where(ok, val, 0) / k ** 0.5
    i = int(np.argmax(score))
    c = cents[i]
    if 0 < i < len(score) - 1:
        a, b, d = score[i - 1], score[i], score[i + 1]
        den = a - 2 * b + d
        if den < 0:
            c += 0.5 * (a - d) / den
    return expected * 2 ** (c / 1200)


def strongest_peak(x, lo, hi):
    """Frequency of the strongest spectral peak between lo and hi Hz (timpani: unlabelled)."""
    seg = x[int(0.05 * RATE):int(1.05 * RATE)]
    seg = seg * np.hanning(len(seg))
    nfft = 1 << 20
    mag = np.abs(np.fft.rfft(seg, nfft))
    binhz = RATE / nfft
    a, b = int(lo / binhz), int(hi / binhz)
    i = a + int(np.argmax(mag[a:b]))
    l, m, r = np.log(mag[i - 1:i + 2] + 1e-12)
    return (i + 0.5 * (l - r) / (l - 2 * m + r)) * binhz


def best_lag(x, a, length, lo, hi):
    """Lag in [lo, hi] at which x[a+lag : a+lag+length] matches x[a : a+length] best (normalized)."""
    ref = x[a:a + length]
    seg = x[a + lo:a + hi + length]
    n = 1 << int(math.ceil(math.log2(len(seg) + length)))
    corr = np.fft.irfft(np.fft.rfft(seg, n) * np.conj(np.fft.rfft(ref, n)), n)[:hi - lo + 1]
    e = np.concatenate(([0.0], np.cumsum(seg ** 2)))
    energy = e[length:length + hi - lo + 1] - e[:hi - lo + 1]
    ncc = corr / (np.sqrt(energy * np.dot(ref, ref)) + 1e-20)
    i = int(np.argmax(ncc))
    return lo + i, float(ncc[i])


def steadiness(x, start, length):
    """Spread (dB) of 50 ms levels over x[start:start+length] and the window's mean level."""
    env = 20 * np.log10(rms_frames(x[start:start + length], int(0.05 * RATE)))
    return float(env.max() - env.min()), float(np.mean(env))


def make_loop(x, total, splice_ok=True):
    """Keep the recorded attack, then loop the steadiest stretch.
    Returns pcm, loop_start, loop_end and notes on where the loop came from."""
    loop = min(LOOP, int(total * RATE) - ATTACK)
    room = len(x) - int(0.1 * RATE)
    if room < ATTACK + XFADE + loop:  # short recording: shrink the loop to fit
        loop = room - ATTACK - XFADE
        if loop < XFADE * 3:
            raise SystemExit('recording too short to loop')
    # candidate loop starts b (the crossfade reads x[b-XFADE:b]); score the window's level swell,
    # and reject windows that sit well below the loudest part (the release)
    hop = int(0.05 * RATE)
    cands = range(ATTACK + XFADE, room - loop + 1, hop)
    top = max(steadiness(x, b - XFADE, loop + XFADE)[1] for b in cands)
    best = None
    for b in cands:
        swell, level = steadiness(x, b - XFADE, loop + XFADE)
        cost = swell + max(0.0, top - level - 3.0) * 2
        if best is None or cost < best[0]:
            best = (cost, b, swell)
    _, b, swell = best
    # loop length: the end must meet the crossfade source in step
    lag, ncc = best_lag(x, b - XFADE, XFADE, loop - int(0.1 * RATE), min(loop + int(0.1 * RATE), room - b))
    loop = lag
    t = np.linspace(0, math.pi / 2, XFADE)
    body = x[b:b + loop].copy()
    body[-XFADE:] = body[-XFADE:] * np.cos(t) + x[b - XFADE:b] * np.sin(t)
    # head: the attack, joined to the stretch leading into the loop if the loop sits further in
    join = None
    if b - ATTACK <= int(0.15 * RATE) or not splice_ok:
        head = x[:b]
    else:
        js = int(0.04 * RATE)
        lead = int(0.12 * RATE)
        reach = int(0.025 * RATE)  # over a period of the lowest notes
        q, jncc = best_lag(x, ATTACK - js, js, b - lead - ATTACK - reach, b - lead - ATTACK + reach)
        q += ATTACK  # x[q-js:q] matches x[ATTACK-js:ATTACK]
        u = np.linspace(0, math.pi / 2, js)
        head = np.concatenate((x[:ATTACK - js], x[ATTACK - js:ATTACK] * np.cos(u) + x[q - js:q] * np.sin(u), x[q:b]))
        join = dict(at=ATTACK - js, from_=q - js, ncc=round(jncc, 4))
    pcm = np.concatenate((head, body))
    return pcm, len(head), len(pcm), dict(source_loop=[b, b + loop], loop_ncc=round(ncc, 4),
                                          swell_db=round(swell, 2), join=join)


def oneshot(x, seconds):
    n = int(seconds * RATE)
    y = x[:n].copy()
    if len(y) < n:
        y = np.pad(y, (0, n - len(y)))
    y[-TAIL_FADE:] *= np.linspace(1, 0, TAIL_FADE)
    return y


# ---------------------------------------------------------------- build

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--cache', type=Path, default=Path.home() / '.cache/98pi_symphony/src')
    ap.add_argument('--output', type=Path, default=Path.home() / '.cache/98pi_symphony/out')
    ap.add_argument('--tree', type=Path, default=None,
                    help='GitHub tree JSON of the pinned commit (fetched when omitted)')
    args = ap.parse_args()
    args.cache.mkdir(parents=True, exist_ok=True)
    args.output.mkdir(parents=True, exist_ok=True)

    if args.tree:
        tree = json.loads(args.tree.read_text(encoding='utf-8'))
    else:
        url = 'https://api.github.com/repos/sgossner/VSCO-2-CE/git/trees/%s?recursive=1' % COMMIT
        req = urllib.request.Request(url, headers={'User-Agent': 'curl/8.4.0'})
        tree = json.loads(urllib.request.urlopen(req, timeout=60).read())
    by_dir = {}
    for item in tree['tree']:
        if item['type'] == 'blob' and item['path'].lower().endswith('.wav'):
            d, name = item['path'].rsplit('/', 1)
            by_dir.setdefault(d, []).append(name)

    zones = []   # dicts: id, art, dyn, rr, root, pcm, loop_start, loop_end, info
    for inst, art, directory, count, layers, rrs, kind, seconds, octave, harmonics in PITCHED:
        files = [dict(parse_name(n), name=n) for n in sorted(by_dir[directory])]
        files = [f for f in files if f['note']]
        notes = sorted({f['midi_label'] for f in files})

        def pick(midi, tags, rr):
            for tag in tags:
                c = [f for f in files if f['midi_label'] == midi and (tag is None or f['v'] == tag)
                     and (rr is None or f['rr'] == rr) and f['take'] in (None, 1)]
                if not c and rr is None:
                    c = [f for f in files if f['midi_label'] == midi and (tag is None or f['v'] == tag)]
                if c:
                    return c[0]
            return None

        usable = [m for m in notes if pick(m, layers[1], rrs[0]) or (layers[0] == 'dyn' and pick(m, layers[2], rrs[0]))]
        for midi in spread(usable, count):
            jobs = []
            if layers[0] == 'dyn':
                weak, strong = pick(midi, layers[1], rrs[0]), pick(midi, layers[2], rrs[0])
                if weak and strong:
                    jobs = [(weak, 0, 0), (strong, 1, 0)]
                else:
                    jobs = [(weak or strong, 0, 0)]
            else:
                for r, rr in enumerate(rrs):
                    f = pick(midi, layers[1], rr)
                    if f:
                        jobs.append((f, 0, r))
            for f, dyn, rr in jobs:
                expected = 440 * 2 ** ((f['midi_label'] + 12 * octave - 69) / 12)
                zones.append(build_zone(args.cache, directory + '/' + f['name'], inst, art, dyn, rr, kind, seconds,
                                        expected=expected, harmonics=harmonics, note=f['note']))
    for inst, art, items, kind, seconds in FIXED:
        for path, dyn, rr in items:
            zones.append(build_zone(args.cache, path, inst, art, dyn, rr, kind, seconds))
    write_bank(args.output, zones)


def build_zone(cache, path, inst, art, dyn, rr, kind, seconds, expected=None, harmonics=8, note=None):
    local, x = load(cache, path)
    x, trim = trim_head(x)
    info = dict(path=path, url=RAW + urllib.parse.quote(path),
                source_sha256=hashlib.sha256(local.read_bytes()).hexdigest(),
                id=inst, instrument=NAMES[inst], art=art, dyn=dyn, rr=rr, trim_start=trim)
    if kind in ('sustain', 'roll'):
        pcm, ls, le, loopinfo = make_loop(x, seconds)
        info.update(loopinfo)
        body = pcm[ls:le]
    else:
        pcm = oneshot(x, seconds)
        ls = le = 0
        body = pcm[:int(0.3 * RATE)]
    if expected is not None:
        region = pcm[ls:le] if le else pcm[int(0.03 * RATE):]
        root = measure_pitch(region, expected, harmonics)
        info.update(note=note, expected_hz=round(expected, 4))
    elif inst == TIMPANI:
        # A hard hit rings the second mode (about 1.5x) louder than the principal, so the drum's
        # principal is taken from its soft hit and each file is measured near it.
        drum = re.search(r'Timpani(\d)_', path)[1]
        _, soft = load(cache, 'Percussion/Timpani/Timpani%s_Hit_v1_rr1_Sum.wav' % drum)
        principal = strongest_peak(trim_head(soft)[0], 60, 300)
        root = strongest_peak(x, principal * 0.94, principal * 1.06)
        info['principal_hz'] = round(principal, 4)
    else:
        root = UNPITCHED_HZ
    info['root_hz'] = round(root, 4)
    scale = PEAK / max(np.abs(pcm).max(), 1e-9)
    q = np.clip(np.rint(pcm * scale * 32767), -32767, 32767).astype('<i2')
    body_q = q[ls:le] if le else q[:len(body)]
    rms = math.sqrt(float(np.mean((body_q.astype(np.float64) / 32768) ** 2)))
    gain = TARGET_RMS / max(rms, 1e-9)
    info['gain'] = round(gain, 5)
    print('%2d/%d %-46s dyn%d rr%d %8.2f Hz  gain %6.3f  %s' % (
        inst, art, path.split('/')[-1], dyn, rr, root, gain,
        '' if not le else 'loop %.2f s ncc %.3f swell %.1f dB' % ((le - ls) / RATE, info['loop_ncc'], info['swell_db'])),
        flush=True)
    return dict(id=inst, art=art, dyn=dyn, rr=rr, root=root, gain=gain, pcm=q, loop_start=ls, loop_end=le, info=info)


def write_bank(out, zones):
    zones.sort(key=lambda z: (z['id'], z['art'], z['root'], z['dyn'], z['rr']))
    insts = []
    for i, z in enumerate(zones):
        if not insts or insts[-1][:2] != [z['id'], z['art']]:
            insts.append([z['id'], z['art'], i, 0])
        insts[-1][3] += 1
    table = 40 + 12 * len(insts) + 32 * len(zones)
    pcm_offset = (table + 15) & ~15
    pcm = bytearray()
    zone_bytes = bytearray()
    for z in zones:
        off = len(pcm) // 2
        pcm += z['pcm'].tobytes()
        zone_bytes += struct.pack('<5I2f2B2x', off, len(z['pcm']), z['loop_start'], z['loop_end'], RATE,
                                  z['root'], z['gain'], z['dyn'], z['rr'])
        z['info'].update(offset=off, length=len(z['pcm']), loop_start=z['loop_start'], loop_end=z['loop_end'])
    head = struct.pack('<8s5I3I', b'98SYMBK1', 1, len(insts), len(zones), pcm_offset, len(pcm) // 2, 0, 0, 0)
    inst_bytes = b''.join(struct.pack('<2B2x2I', *i) for i in insts)
    blob = head + inst_bytes + bytes(zone_bytes)
    blob += bytes(pcm_offset - len(blob)) + bytes(pcm)
    if len(blob) > MAX_BYTES:
        raise SystemExit('bank is %d bytes, over the %d byte limit' % (len(blob), MAX_BYTES))
    (out / 'SYMPHONY.BNK').write_bytes(blob)
    sources = dict(library='VSCO 2 Community Edition', license='CC0-1.0',
                   upstream='https://github.com/sgossner/VSCO-2-CE', commit=COMMIT,
                   bank='SYMPHONY.BNK', bank_sha256=hashlib.sha256(blob).hexdigest(), bytes=len(blob),
                   format='98SYMBK1 v1; signed little-endian mono PCM16 at 44100 Hz',
                   zones=[z['info'] for z in zones])
    (out / 'SOURCES.json').write_text(json.dumps(sources, indent=1, ensure_ascii=False) + '\n', encoding='utf-8')
    print('BANK', out / 'SYMPHONY.BNK', len(blob), 'bytes', len(insts), 'instruments', len(zones), 'zones')


if __name__ == '__main__':
    main()
