#!/usr/bin/env python3
"""Procedurally synthesize short tactile-replacement UI sound effects for moss-orb-badge.

Outputs 16-bit signed PCM, 22050 Hz, mono WAV files in assets/sfx/:
  - fb_tick.wav    (~22 ms): crisp, soft glass/wood click for carousel snap & tap enter
  - fb_success.wav (~38 ms): gentle two-tone harmonic chime for completion / timer done
  - fb_warn.wav    (~38 ms): warm low damped double-thud for collision / warning

All audio is 100% procedurally generated (no third-party samples, MIT/CC0 clean).
"""

import math
import os
import struct
import wave

SAMPLE_RATE = 22050


def write_wav(path: str, samples: list[float]) -> None:
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with wave.open(path, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(SAMPLE_RATE)
        frames = bytearray()
        for s in samples:
            clamped = max(-1.0, min(1.0, s))
            frames.extend(struct.pack("<h", int(round(clamped * 32767.0))))
        wf.writeframes(frames)


def synth_tick(dur_ms: float = 22.0) -> list[float]:
    n = int(SAMPLE_RATE * dur_ms / 1000.0)
    out = []
    for i in range(n):
        t = i / SAMPLE_RATE
        # Smooth 1.2ms attack + crisp exponential decay (soft "da" tactile click)
        attack = min(1.0, t / 0.0012)
        env = attack * math.exp(-t / 0.0045)
        # Subtle downward pitch sweep gives organic tactile feel
        f0 = 1480.0 - 420.0 * (t / (dur_ms / 1000.0))
        sig = 0.72 * math.sin(2.0 * math.pi * f0 * t) + 0.28 * math.sin(2.0 * math.pi * (f0 * 2.03) * t)
        # Ensure clean zero fade at tail
        tail = min(1.0, (n - 1 - i) / (SAMPLE_RATE * 0.002))
        out.append(sig * env * tail * 0.55)
    return out


def synth_success(dur_ms: float = 38.0) -> list[float]:
    n = int(SAMPLE_RATE * dur_ms / 1000.0)
    out = []
    for i in range(n):
        t = i / SAMPLE_RATE
        attack = min(1.0, t / 0.0018)
        env = attack * math.exp(-t / 0.012)
        # Bright major-fifth harmonic shimmer (C6 + G6)
        sig = (
            0.62 * math.sin(2.0 * math.pi * 1046.5 * t)
            + 0.38 * math.sin(2.0 * math.pi * 1568.0 * t)
        )
        tail = min(1.0, (n - 1 - i) / (SAMPLE_RATE * 0.003))
        out.append(sig * env * tail * 0.50)
    return out


def synth_warn(dur_ms: float = 38.0) -> list[float]:
    n = int(SAMPLE_RATE * dur_ms / 1000.0)
    out = []
    for i in range(n):
        t = i / SAMPLE_RATE
        attack = min(1.0, t / 0.002)
        env = attack * math.exp(-t / 0.011)
        # Warm low falling thud (360 Hz -> 210 Hz)
        f = 360.0 - 150.0 * (t / (dur_ms / 1000.0))
        sig = 0.78 * math.sin(2.0 * math.pi * f * t) + 0.22 * math.sin(2.0 * math.pi * (f * 1.5) * t)
        tail = min(1.0, (n - 1 - i) / (SAMPLE_RATE * 0.003))
        out.append(sig * env * tail * 0.60)
    return out


def main() -> None:
    repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
    out_dir = os.path.join(repo_root, "assets", "sfx")

    files = {
        "fb_tick.wav": synth_tick(22.0),
        "fb_success.wav": synth_success(38.0),
        "fb_warn.wav": synth_warn(38.0),
    }
    for name, data in files.items():
        p = os.path.join(out_dir, name)
        write_wav(p, data)
        print(f"Generated {p} ({len(data)} samples, {len(data) * 1000.0 / SAMPLE_RATE:.1f} ms)")


if __name__ == "__main__":
    main()
