#!/usr/bin/env python3
"""AI-generated documentation.

Extract an approximate predominant melody without opening Mixxx or its DB.

End of AI-generated documentation.
"""

import argparse
import json
import math
import statistics
import sys
from pathlib import Path


SAMPLE_RATE = 44100
HOP_SIZE = 128
MIN_BAR_COVERAGE = 0.1
VISUAL_STEP_US = 10_000
VISUAL_WINDOW = 2048
VISUAL_BANDS = ((35, 180), (180, 2000), (2000, 11000))


def has_pitch(pitch, confidence, threshold):
    return (
        math.isfinite(pitch)
        and pitch > 0
        and math.isfinite(confidence)
        and confidence >= threshold
    )


def notes_from_contour(pitches, confidences, frame_seconds, threshold, minimum):
    notes = []
    current = None
    start = 0
    values = []
    strengths = []

    def finish(end):
        if current is None or (end - start) * frame_seconds < minimum:
            return
        notes.append(
            {
                "start_s": round(start * frame_seconds, 4),
                "end_s": round(end * frame_seconds, 4),
                "start_us": round(start * frame_seconds * 1_000_000),
                "end_us": round(end * frame_seconds * 1_000_000),
                "midi_note": current,
                "pitch_hz": round(statistics.median(values), 2),
                "confidence": round(statistics.mean(strengths), 4),
            }
        )

    labels = []
    for pitch, confidence in zip(pitches, confidences, strict=True):
        pitch, confidence = float(pitch), float(confidence)
        note = None
        if has_pitch(pitch, confidence, threshold):
            note = round(69 + 12 * math.log2(pitch / 440))
        labels.append(note)

    max_glitch = int(min(0.020, minimum / 4) / frame_seconds)
    if max_glitch:
        index = 1
        while index < len(labels):
            previous = labels[index - 1]
            if previous is not None and labels[index] != previous:
                for right in range(index + 1, min(index + max_glitch + 1, len(labels))):
                    if labels[right] == previous:
                        labels[index:right] = [previous] * (right - index)
                        index = right
                        break
            index += 1

    for index, note in enumerate(labels):
        if note != current:
            finish(index)
            current, start = note, index
            values, strengths = [], []
        if current is not None:
            pitch, confidence = float(pitches[index]), float(confidences[index])
            if has_pitch(pitch, confidence, threshold) and round(69 + 12 * math.log2(pitch / 440)) == note:
                values.append(pitch)
                strengths.append(confidence)
    finish(len(labels))
    return notes


def validate_beat_grid(beats, duration):
    if not isinstance(beats, list):
        raise ValueError("the beat grid must be a JSON array of times in seconds")
    previous = -1
    for beat in beats:
        if (
            type(beat) not in (int, float)
            or not math.isfinite(beat)
            or not 0 <= beat <= duration
            or beat <= previous
        ):
            raise ValueError("beat times must be increasing and inside the track")
        previous = beat


def bars_from_contour(
    pitches, confidences, frame_seconds, threshold, beats, beats_per_bar
):
    if len(pitches) != len(confidences):
        raise ValueError("pitch and confidence arrays must have the same size")
    bars = []
    for index in range(0, len(beats) - beats_per_bar, beats_per_bar):
        start, end = beats[index], beats[index + beats_per_bar]
        first_frame = math.floor(start / frame_seconds)
        last_frame = min(len(pitches), math.ceil(end / frame_seconds))
        observed = 0
        for frame in range(first_frame, last_frame):
            pitch, confidence = float(pitches[frame]), float(confidences[frame])
            if has_pitch(pitch, confidence, threshold):
                overlap = min(end, (frame + 1) * frame_seconds) - max(
                    start, frame * frame_seconds
                )
                observed += max(0, overlap)
        coverage = min(1, observed / (end - start))
        bars.append(
            {
                "bar": index // beats_per_bar + 1,
                "start_s": round(start, 4),
                "end_s": round(end, 4),
                "observed_s": round(observed, 4),
                "coverage": round(coverage, 4),
                "state": "observed" if coverage >= MIN_BAR_COVERAGE else "unclear",
            }
        )
    return bars


def visuals_from_audio(samples):
    import numpy as np

    hop = SAMPLE_RATE * VISUAL_STEP_US // 1_000_000
    half = VISUAL_WINDOW // 2
    padded = np.pad(samples, (half, half))
    frames = np.lib.stride_tricks.sliding_window_view(padded, VISUAL_WINDOW)
    frames = frames[:len(samples):hop]
    window = np.hanning(VISUAL_WINDOW)
    frequencies = np.fft.rfftfreq(VISUAL_WINDOW, 1 / SAMPLE_RATE)
    bands = [(frequencies >= low) & (frequencies < high) for low, high in VISUAL_BANDS]
    energy = np.empty((len(frames), len(bands)))
    for offset in range(0, len(frames), 256):
        batch = frames[offset:offset + 256]
        power = np.abs(np.fft.rfft(batch * window, axis=1)) ** 2
        energy[offset:offset + len(batch)] = np.column_stack(
            [power[:, band].sum(axis=1) for band in bands]
        )
    peak = float(np.percentile(energy.max(axis=1), 95))
    if peak == 0:
        peak = float(energy.max())
    if peak > 0:
        levels = np.sqrt(np.clip(energy / peak, 0, 1))
    else:
        levels = np.zeros_like(energy)
    return {
        "start_us": 0,
        "step_us": VISUAL_STEP_US,
        "window_us": round(VISUAL_WINDOW * 1_000_000 / SAMPLE_RATE),
        "bands_hz": VISUAL_BANDS,
        "frames": np.rint(levels * 255).astype(np.uint8).tolist(),
    }


def analyze(
    track, confidence, minimum, *, bars=False, beat_grid=None, beats_per_bar=4,
    visuals=False,
):
    import essentia
    from essentia.standard import EqualLoudness, MonoLoader, PredominantPitchMelodia

    essentia.log.infoActive = False
    samples = MonoLoader(filename=str(track), sampleRate=SAMPLE_RATE)()
    if not len(samples):
        raise ValueError("the track contains no audio samples")
    pitches, strengths = PredominantPitchMelodia(
        sampleRate=SAMPLE_RATE, hopSize=HOP_SIZE, guessUnvoiced=False
    )(EqualLoudness(sampleRate=SAMPLE_RATE)(samples))
    duration = len(samples) / SAMPLE_RATE
    result = {
        "version": 1,
        "algorithm": "predominant-pitch-melodia",
        "duration_s": round(duration, 4),
        "notes": notes_from_contour(
            pitches, strengths, HOP_SIZE / SAMPLE_RATE, confidence, minimum
        ),
    }
    if bars or beat_grid is not None:
        if beat_grid is None:
            from essentia.standard import RhythmExtractor2013

            _, ticks, _, _, _ = RhythmExtractor2013(method="multifeature")(samples)
            beats = [float(tick) for tick in ticks if 0 <= tick <= duration]
            source = "estimated-beats-first-beat-assumed-downbeat"
        else:
            beats = [beat for beat in beat_grid if beat <= duration]
            source = "supplied-first-beat-assumed-downbeat"
        validate_beat_grid(beats, duration)
        result["bar_grid"] = {
            "source": source,
            "beats_per_bar": beats_per_bar,
            "min_coverage": MIN_BAR_COVERAGE,
            "beat_timestamps_us": [round(beat * 1_000_000) for beat in beats],
        }
        result["bars"] = bars_from_contour(
            pitches,
            strengths,
            HOP_SIZE / SAMPLE_RATE,
            confidence,
            beats,
            beats_per_bar,
        )
    if visuals:
        result["visuals"] = visuals_from_audio(samples)
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Extract the predominant melody from a track offline."
    )
    parser.add_argument("track", type=Path)
    parser.add_argument("--confidence", type=float, default=0)
    parser.add_argument("--min-note-ms", type=float, default=80)
    parser.add_argument(
        "--bars", action="store_true", help="group estimated beats into bars"
    )
    parser.add_argument(
        "--beat-grid", type=Path, help="JSON array of beat times, starting at a downbeat"
    )
    parser.add_argument("--beats-per-bar", type=int, default=4)
    parser.add_argument(
        "--visuals", action="store_true", help="precompute bass, mid and treble levels"
    )
    args = parser.parse_args(argv)
    if not math.isfinite(args.confidence) or args.confidence < 0:
        parser.error("--confidence must be finite and nonnegative")
    if not math.isfinite(args.min_note_ms) or args.min_note_ms <= 0:
        parser.error("--min-note-ms must be positive")
    if args.beats_per_bar <= 0:
        parser.error("--beats-per-bar must be positive")
    if not args.track.is_file():
        parser.error("track must be a readable regular file")
    try:
        beat_grid = None
        if args.beat_grid is not None:
            beat_grid = json.loads(args.beat_grid.read_text(encoding="utf-8"))
            if not isinstance(beat_grid, list):
                raise ValueError("the beat grid must be a JSON array")
        result = analyze(
            args.track,
            args.confidence,
            args.min_note_ms / 1000,
            bars=args.bars,
            beat_grid=beat_grid,
            beats_per_bar=args.beats_per_bar,
            visuals=args.visuals,
        )
    except ImportError as error:
        print(f"Essentia is required: {error}", file=sys.stderr)
        return 2
    except (OSError, RuntimeError, ValueError) as error:
        print(f"Melody analysis failed: {error}", file=sys.stderr)
        return 1
    print(json.dumps(result, indent=2, allow_nan=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
