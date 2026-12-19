<!-- Begin AI-generated text. -->
# Deck MIDI Clock (experimental)

This output-only Mixxx mapping takes tempo from the last-started playing deck
and emits standard MIDI Clock (24 pulses per beat), Start and Stop. It does
not change deck controls. It does not need PyGDO or JC303.

1. Copy `Deck-MIDI-Clock.midi.xml` and `Deck-MIDI-Clock.js` from
   `res/controllers/` into your Mixxx user `controllers` directory.
2. Set up a virtual MIDI connection or a hardware MIDI output. In Mixxx, select
   that device under Preferences → Controllers and load **Deck MIDI Clock**.
3. Route the output to the receiving app and select its external MIDI Clock
   mode. For JC303, select **Midi Clock** and transport-controlled start.

With **Use global MIDI clock** enabled, the Mira build runs a separate
global MIDI clock. By default AUTO starts at the next grid beat. Enable
**1. Takt-Ermittlung automatisch aktivieren** to choose a bar boundary
counted from the start of the deck's beatgrid instead;
**Downbeat offset (beats)** applies only to that option. Subsequent
deck changes and tempo changes do not replace the global bar phase. If the
most recently started deck pauses, the previous playing deck supplies tempo.
If the mapping loads with several decks already playing, it starts with the
lowest deck number because their start events were not observed.

In LateNight, **MIDI 1**, beside the beatgrid-controls toggle, cycles through
**AUTO → MANUAL → OFF → AUTO**. Entering **MANUAL** marks the moment of that
click as beat one, to the resolution of the audio clock update, and sends
a fresh Start for that phase. **OFF** sends Stop if the receiver was running
and suspends clock output even if the decks keep playing. The next click
returns to automatic alignment. The manual override survives deck changes
during this Mixxx session. It does not change the BPM, track beatgrid or
cue points. Use one instance of the mapping per Mixxx session.

With no playing deck, the clock stops. A skipped pulse also stops the MIDI
receiver and re-arms it at the next eligible boundary. On unmodified Mixxx,
disable **Use global MIDI clock** to use the deck-based, next-beat mode;
the global override is not available in that mode.
MIDI Continue and Song Position Pointer are not implemented. Cue jumps,
scratching and loops are not guaranteed to preserve phase. The mapping follows
Mixxx's script control updates; it is not sample-accurate and requires updates
faster than the MIDI pulse interval. Measure the audible alignment on your
setup before using it live.

Run the mock transport and pulse tests with `node tools/test_deck_midi_clock.js`.
For an integration check, watch the routed MIDI output: one Start, 24 Clock
messages per beat at steady speed, then one Stop on pause. Verify the receiving
sequencer and audible alignment separately.

Bench check on Linux: three simulated beats from the JavaScript mapping,
forwarded through PortMidi to a dedicated ALSA sequencer capture, produced
one Start, 72 Clock messages and one Stop. This checks the MIDI transport
bytes, not the timing of the live Mixxx audio engine. The next acceptance
test is to run the mapping on a playing deck, monitor pulse intervals, and
compare the JC303 output with an audible beat reference.
<!-- End AI-generated text. -->
