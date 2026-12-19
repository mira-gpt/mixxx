import array
import importlib.util
import math
import sys
import tempfile
import unittest
import wave
from pathlib import Path
from unittest.mock import patch

from cache_melody import cache_track

from melody_analysis import (
    SAMPLE_RATE,
    add_note_levels,
    analyze,
    bass_notes,
    high_notes,
    bars_from_contour,
    deck_midrange,
    notes_from_contour,
    validate_beat_grid,
    visuals_from_audio,
)


class MelodyAnalysisTest(unittest.TestCase):
    def test_pitch_level_ignores_louder_unrelated_tone(self):
        import numpy as np

        t = np.arange(SAMPLE_RATE) / SAMPLE_RATE
        notes = [dict(start_s=i / 2, end_s=(i + 1) / 2, pitch_hz=440) for i in range(2)]
        signal = .6 * np.sin(2 * np.pi * 55 * t) + np.where(t < .5, .1, .2) * np.sin(2 * np.pi * 440 * t)
        add_note_levels(signal, notes)
        for n, expected in zip(notes, [.1, .2]):
            self.assertAlmostEqual(n["level"], expected, delta=.001)

    def test_brief_pitch_glitch_does_not_erase_a_note(self):
        pitches = [440] * 5 + [880, 0] + [440] * 5 + [0] * 4 + [440] * 10 + [494] * 10
        notes = notes_from_contour(pitches, [0.8] * len(pitches), .01, .2, .08)
        self.assertEqual([n["midi_note"] for n in notes], [69, 69, 71])
        self.assertEqual([n["start_us"] for n in notes], [0, 160000, 260000])
        self.assertEqual(notes[0]["end_us"], 120000)
        self.assertEqual(notes[0]["pitch_hz"], 440)

    def test_confidence_and_unvoiced_frames_keep_repeated_notes_apart(self):
        notes = notes_from_contour(
            [440, 441, 440, 0, 440, 440, 660],
            [0.9, 0.8, 0.1, 0.9, 0.9, 0.8, 0.9],
            0.05,
            0.2,
            0.08,
        )
        self.assertEqual([note["midi_note"] for note in notes], [69, 69])
        self.assertEqual([note["start_s"] for note in notes], [0, 0.2])
        self.assertEqual([note["end_s"] for note in notes], [0.1, 0.3])
        self.assertEqual([note["start_us"] for note in notes], [0, 200000])
        self.assertEqual([note["end_us"] for note in notes], [100000, 300000])

    def test_high_notes(self):
        import numpy as np

        t = np.arange(SAMPLE_RATE) / SAMPLE_RATE
        backing = .6 * np.sin(2*np.pi*110*t) + .3 * np.sin(2*np.pi*6500*t)
        backing += np.random.default_rng(42).normal(0, .02, len(t))
        self.assertEqual(high_notes(backing), [])
        signal = backing + .1 * np.sin(2*np.pi*np.where(t < .5, 1760, 3520)*t)
        notes = high_notes(signal)
        self.assertEqual([n["midi_note"] for n in notes], [93, 105])
        add_note_levels(signal, notes)
        for n in notes:
            self.assertAlmostEqual(n["level"], .1, delta=.01)

    def test_deck_cache(self):
        with tempfile.TemporaryDirectory() as folder, patch("cache_melody.analyze") as scan:
            track = Path(folder) / "remix 'A'.mp3"
            track.write_bytes(b"one")
            target = Path(str(track) + ".mixxx.json")
            scan.return_value = {"version": 1, "notes": [], "bass_notes": [], "high_notes": []}
            grid = [0, 500000, 1000000, 1500000, 2000000]
            self.assertEqual(cache_track(track, grid), "created")
            self.assertEqual(scan.call_args.kwargs["beat_grid"], [0, .5, 1, 1.5, 2])
            self.assertTrue(scan.call_args.kwargs["mids_only"])
            self.assertTrue(scan.call_args.kwargs["include_bass"])
            self.assertEqual(cache_track(track, grid), "cached")
            scan.assert_called_once()
            self.assertEqual(cache_track(track, []), "created")
            track.write_bytes(b"updated")
            previous = target.read_bytes()
            scan.side_effect = RuntimeError("decoder failed")
            with self.assertRaises(RuntimeError):
                cache_track(track, [])
            self.assertEqual(target.read_bytes(), previous)
            target.write_bytes(b'{"version":1,"notes":[]}')
            self.assertEqual(cache_track(track, grid), "external")
            self.assertEqual(target.read_bytes(), b'{"version":1,"notes":[]}')

    @unittest.skipUnless(importlib.util.find_spec("essentia"), "needs Essentia")
    def test_bass_under_lead_and_kicks(self):
        import numpy as np

        t = np.arange(2 * SAMPLE_RATE) / SAMPLE_RATE
        p = t % .5
        kick = .7 * np.exp(-28 * p) * np.sin(2 * np.pi * (44 * p + 100 * (1 - np.exp(-35 * p)) / 35))
        self.assertEqual(bass_notes(kick.astype("float32")), [])
        hz = np.array([55, 82.407, 110, 146.83])[(2 * t).astype(int)]
        signal = kick + .12 * np.sin(2 * np.pi * hz * t) + .4 * np.sin(2 * np.pi * 440 * t)
        notes = bass_notes(signal.astype("float32"))
        self.assertEqual([n["midi_note"] for n in notes], [33, 40, 45, 50])

    @unittest.skipUnless(importlib.util.find_spec("essentia"), "needs Essentia")
    def test_deck_midrange(self):
        import numpy as np

        phase = np.arange(SAMPLE_RATE) * (2 * np.pi / SAMPLE_RATE)
        for hz, expected in ((100, 0), (250, .5), (800, 1), (2500, .5), (6000, 0)):
            with self.subTest(hz=hz):
                samples = np.sin(hz * phase).astype("float32")
                filtered = deck_midrange(samples.copy())
                self.assertEqual(len(samples), len(filtered))
                self.assertAlmostEqual(np.std(filtered[4410:]) / np.std(samples), expected, delta=.005)

    @unittest.skipUnless(importlib.util.find_spec("essentia"), "needs Essentia")
    def test_deck_lead_over_loud_bass_and_treble(self):
        import numpy as np

        with tempfile.TemporaryDirectory() as folder:
            track = Path(folder) / "lead.wav"
            t = np.arange(2 * SAMPLE_RATE) / SAMPLE_RATE
            with wave.open(str(track), "wb") as file:
                file.setparams((1, 2, SAMPLE_RATE, 0, "NONE", "not compressed"))
                for hz in (440, 493.88):
                    signal = (
                        .15 * np.sin(2 * np.pi * hz * t)
                        + .06 * np.sin(4 * np.pi * hz * t)
                        + .55 * np.sin(2 * np.pi * 110 * t)
                        + .14 * np.sin(2 * np.pi * 6000 * t)
                    )
                    file.writeframes((signal * 32767).astype("<i2").tobytes())
            melody = analyze(track, 0, .08, mids_only=True)
            self.assertEqual([n["midi_note"] for n in melody["notes"]
                              if n["end_s"] - n["start_s"] > 1], [69, 71])

    def test_empty_contour_is_valid(self):
        self.assertEqual(notes_from_contour([], [], 0.05, 0.2, 0.08), [])

    def test_bar_coverage_clips_frames_at_the_boundary(self):
        bars = bars_from_contour(
            [440, 0, 0, 523, 523, 0, 0, 0],
            [0.8] * 8,
            0.1,
            0.2,
            [0.05, 0.2, 0.35, 0.5, 0.65, 0.8],
            2,
        )
        self.assertEqual([bar["observed_s"] for bar in bars], [0.1, 0.15])
        self.assertEqual([bar["state"] for bar in bars], ["observed", "observed"])

    def test_short_pitch_counts_even_if_it_does_not_make_a_note(self):
        pitch, confidence = [0, 440, 0, 0], [0.8] * 4
        self.assertEqual(notes_from_contour(pitch, confidence, 0.01, 0.2, 0.08), [])
        bars = bars_from_contour(pitch, confidence, 0.01, 0.2, [0, 0.02, 0.04], 1)
        self.assertEqual([bar["state"] for bar in bars], ["observed", "unclear"])

    def test_rejects_bad_beat_grids(self):
        for bad in ([0, 0], [-1, 0.5], [0, 3], [0, float("nan")], [True], ["1"]):
            with self.subTest(grid=bad), self.assertRaises(ValueError):
                validate_beat_grid(bad, 2)

    @unittest.skipUnless(importlib.util.find_spec("numpy"), "needs NumPy")
    def test_visuals_distinguish_bands_on_a_microsecond_grid(self):
        import numpy as np

        time = np.arange(SAMPLE_RATE) / SAMPLE_RATE
        samples = np.concatenate(
            [np.sin(2 * np.pi * frequency * time) for frequency in (90, 600, 4000)]
        )
        visuals = visuals_from_audio(samples)
        self.assertEqual(visuals["start_us"], 0)
        self.assertEqual(visuals["step_us"], 10_000)
        self.assertEqual(len(visuals["frames"]), 300)
        for index, frame in enumerate((50, 150, 250)):
            levels = visuals["frames"][frame]
            self.assertEqual(levels.index(max(levels)), index)
            self.assertGreater(levels[index], 200)

    @unittest.skipUnless(importlib.util.find_spec("numpy"), "needs NumPy")
    def test_visuals_keep_silence_dark(self):
        self.assertEqual(visuals_from_audio([0] * 441)["frames"], [[0, 0, 0]])

    @unittest.skipUnless(importlib.util.find_spec("essentia"), "needs Essentia")
    def test_finds_two_leads_over_quieter_bass(self):
        with tempfile.TemporaryDirectory() as output:
            track = Path(output) / "two-notes.wav"
            samples = array.array("h")
            for lead in (440, 493.88):
                for frame in range(SAMPLE_RATE):
                    phase = 2 * math.pi * frame / SAMPLE_RATE
                    fade = min(1, frame / 440, (SAMPLE_RATE - frame) / 440)
                    value = 0.55 * math.sin(lead * phase)
                    value += 0.18 * math.sin(2 * lead * phase)
                    value += 0.07 * math.sin(3 * lead * phase)
                    value += 0.07 * math.sin(110 * phase)
                    samples.append(round(32767 * fade * value))
            if sys.byteorder == "big":
                samples.byteswap()
            with wave.open(str(track), "wb") as file:
                file.setparams((1, 2, SAMPLE_RATE, 0, "NONE", "not compressed"))
                file.writeframes(samples.tobytes())
            melody = analyze(
                track, 0.2, 0.08, beat_grid=[0, 0.5, 1, 1.5, 2], visuals=True
            )
            self.assertAlmostEqual(melody["duration_s"], 2)
            self.assertEqual(len(melody["bars"]), 1)
            self.assertGreater(melody["bars"][0]["coverage"], 0.8)
            self.assertEqual(melody["bar_grid"]["beat_timestamps_us"][1], 500_000)
            self.assertEqual(len(melody["visuals"]["frames"]), 200)
            for number in (69, 71):
                self.assertTrue(
                    any(
                        note["midi_note"] == number
                        and note["end_s"] - note["start_s"] > 0.45
                        for note in melody["notes"]
                    )
                )
