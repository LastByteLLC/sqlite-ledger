"""Generates the soundtrack (all synthesized). Run: python tools/make_assets.py"""
import wave, os
import numpy as np

OUT = os.path.join(os.path.dirname(__file__), '..', 'assets')

# ---------- soundtrack (all synthesized, deterministic) ----------
SR, DUR = 44100, 66.0
N = int(SR * DUR)
t = np.arange(N) / SR
rng = np.random.default_rng(154)
mix = np.zeros(N)

def env(start, end, fade=1.5):
    e = np.clip((t - start) / fade, 0, 1) * np.clip((end - t) / fade, 0, 1)
    return e

def pad(freqs, start, end, gain):
    out = np.zeros(N)
    for i, f in enumerate(freqs):
        lfo = 0.75 + 0.25 * np.sin(2 * np.pi * (0.07 + 0.03 * i) * t + i)
        out += lfo * (np.sin(2 * np.pi * f * t) + 0.3 * np.sin(2 * np.pi * 2 * f * t + 0.5))
    return gain * env(start, end) * out / len(freqs)

def add(sig, at):
    i = int(at * SR)
    n = min(len(sig), N - i)
    mix[i:i + n] += sig[:n]

def tone(freq, dur, gain, decay=8.0, kind='sine'):
    tt = np.arange(int(dur * SR)) / SR
    w = np.sin(2 * np.pi * freq * tt)
    if kind == 'square':
        w = np.sign(w) * 0.5 + 0.5 * w
    return gain * w * np.exp(-decay * tt) * np.clip(tt / 0.004, 0, 1)

def click(gain=0.16):
    n = int(0.03 * SR)
    tt = np.arange(n) / SR
    return gain * rng.standard_normal(n) * np.exp(-140 * tt) + tone(1900 + rng.uniform(-300, 300), 0.03, gain * 0.5, 120)

def whoosh(dur=1.2, gain=0.22):
    n = int(dur * SR)
    noise = rng.standard_normal(n)
    k = np.linspace(0.02, 0.5, n)                       # opening one-pole low-pass = rising sweep
    out = np.zeros(n); y = 0.0
    for i in range(n):
        y += k[i] * (noise[i] - y); out[i] = y
    return gain * out * np.sin(np.pi * np.arange(n) / n) ** 2

# music: calm A minor, tense low cluster during the rewrite, A major from the roadmap on
mix += pad([110.0, 164.81, 220.0, 261.63], 0, 44.5, 0.20)
mix += pad([55.0, 110.0, 116.54, 164.81], 42.5, 54.5, 0.26)
mix += 0.10 * env(43.5, 50, 0.5) * np.sin(2 * np.pi * 55 * t) * (0.5 + 0.5 * np.sign(np.sin(2 * np.pi * 2 * t)))
mix += pad([110.0, 164.81, 220.0, 277.18, 329.63], 53.5, 66.5, 0.26)

# cues (seconds), in sync with the timeline in index.html
add(tone(98, 0.6, 0.30, 5), 3.5)                                    # patient names leak
add(click(0.2), 8.0)                                                # the edited cell
for k in range(28): add(click(), 11.6 + k * 0.08)                   # ledger_track typed
for i in range(8): add(tone(440 + 40 * i, 0.16, 0.18, 18), 14.2 + i * 0.28)   # leaves
add(tone(880, 0.8, 0.16, 4), 18.8)                                  # peak
add(whoosh(1.0), 20.1); add(tone(1320, 0.7, 0.14, 5), 21.1)         # peaks to Hospital B
add(tone(98, 0.7, 0.32, 4), 25.6)                                   # three short
for k in range(30): add(click(), 30.2 + k * 0.08)                   # insert 1
for at in (32.8, 33.4):
    for k in range(6): add(click(), at + k * 0.05)
for i, at in enumerate((37.0, 37.4, 37.8)): add(tone(520 + 60 * i, 0.18, 0.22, 18), at)   # appended
add(tone(880, 0.5, 0.14, 6), 40.0)                                  # returns 1
add(tone(392, 0.5, 0.18, 7), 41.4)                                  # new entries noticed
add(whoosh(0.9), 43.5)
for k in range(12): add(tone(220 - 8 * k, 0.18, 0.18, 14, 'square'), 44.6 + k * 0.26)     # red cascade
for k in range(3): add(tone(740, 0.22, 0.28, 5, 'square'), 48.2 + k * 0.34)               # returns 0
for k in range(3): add(tone(554, 0.22, 0.2, 5, 'square'), 48.37 + k * 0.34)
add(tone(62, 1.2, 0.5, 3.5), 50.1)                                  # caught
for i, at in enumerate((57.0, 57.6, 58.2)): add(tone(880 - 110 * i, 0.25, 0.2, 14), at)   # rewind counter
add(tone(880, 1.6, 0.14, 2.5), 60.2); add(tone(1108.73, 1.6, 0.1, 2.5), 60.4)

mix *= np.clip((DUR - t) / 1.5, 0, 1)
mix = np.tanh(mix * 1.4) * 0.85
pcm = (np.stack([mix, mix], axis=1) * 32767).astype('<i2')
with wave.open(os.path.join(OUT, 'soundtrack.wav'), 'wb') as w:
    w.setnchannels(2); w.setsampwidth(2); w.setframerate(SR); w.writeframes(pcm.tobytes())
print('assets written; peak', float(np.abs(mix).max()))
