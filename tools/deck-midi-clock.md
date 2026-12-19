<!-- Begin AI-generated text. -->
# Deck MIDI Clock (experimental)

This Mixxx mapping takes tempo from the last-started playing deck
and emits standard MIDI Clock (24 pulses per beat), Start and Stop.
Only a manual deck snap changes deck tempo and position. It does not need PyGDO or JC303.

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

In LateNight, the MIDI button beside the beatgrid-controls toggle starts in
**OFF**. Right-click cycles **OFF → MIDI (manual) → AUTO → OFF**.
Click the BPM readout in OFF or MIDI to enter a fixed tempo (1–400 BPM).
With empty decks, enter the tempo in OFF, right-click to select MIDI, then
left-click the global MIDI button to send Start, beat one and Clock.
The tempo stays fixed when decks join. Enter 0 to follow the deck again.
AUTO ignores the fixed tempo. The manual value lasts for this session.
Left-click marks the current moment as beat one without changing the mode.
In **MIDI** or **AUTO** with an active tempo, the click immediately sends
marker 1 and Clock. Only a stopped clock sends Start before the marker.
Marking a running clock does not send Stop or Start.
In **OFF**, this saves the mark without sending MIDI; the internal position
keeps following the deck tempo. Switching to **MIDI** reuses the saved mark
and starts at the next beat one. **AUTO** uses the deck grid until you mark
beat one yourself. Entering **OFF** sends Stop if the receiver was running.
Marks do not change the BPM, track beatgrid or cue points. Use one instance
of the mapping per Mixxx session.

Left-click **BEAT** above MIDI to mark the nearest grid beat as local beat
one for that deck. **BEAT 1** indicates saved marks. Each mark restarts
the cycle until the next mark. The first mark also sets the earlier phase.
Right-click to remove the nearest mark. Mixxx stores the timestamps in
`track.ext.beat1.json` independently of melody analysis. Marking never moves playback or
the global clock; the next left-click on MIDI uses this local numbering.

The per-deck **MIDI** button performs a one-shot match in global MIDI
or AUTO mode. Left-click to set deck BPM and jump to the nearest matching
numbered beat and fraction in the running cycle (normally 1–16). Manual beat
corrections count too. Right-click a playing deck to align the clock to its grid
or detected live phase. A waiting clock starts on the next beat. Neither
action changes the tempo source or saves changes to the track grid.
Live inputs cannot seek. Later tempo changes are not followed automatically.

The small **1** next to MIDI sets the tempo and moves the stopped deck to
its start position immediately. Before the first saved blue marker it cues
that marker instead of the automatic load cue. Otherwise it cues the nearest
matching beat one. The next red MIDI 1 starts playback without a second seek.
Click again to cancel the start and leave the deck at the prepared position.

The arrows below the current beat shift its number by one within the cycle.
The next marker carries the correction; the clock and deck keep running.
Marking beat one or changing mode clears the shift.
The bottom field sets the beat-number cycle (1–127; default 16).
The button flashes on beat one of that cycle. In global mode, each beat sends
the private SysEx packet `F0 7D 4D 31 <beat> <cycle length> F7` before its
first Clock pulse. Both data bytes are one-based. The numbering follows the
global anchor, so a receiver joining mid-cycle can read the current beat.
Changing the length takes effect on the next beat without sending another
Start. A receiver that does not understand the packet can ignore it and use
standard MIDI Clock as before.

Once a song starts the global MIDI clock, stopping the last deck leaves
Clock and numbered beats running at the last valid BPM. Starting another
deck updates tempo without restarting the cycle. Select **OFF** to stop
transmission. Removing a live input still stops its clock.
The numbered clock tolerates advances of up to twelve pulses per update
without sending Stop or a burst of late pulses.
Larger jumps or backwards movement re-arm it at the next eligible boundary.
On unmodified Mixxx,
disable **Use global MIDI clock** to use the deck-based, next-beat mode;
the global override is not available in that mode.
MIDI Continue and Song Position Pointer are not implemented. Cue jumps,
scratching and loops are not guaranteed to preserve phase. The mapping follows
Mixxx's script control updates; it is not sample-accurate and requires updates
faster than the MIDI pulse interval. Measure the audible alignment on your
setup before using it live.

Run the mock transport and pulse tests with `node tools/test_deck_midi_clock.js`.
For an integration check, watch the routed MIDI output: one Start, 24 Clock
messages per beat even on pause, then one Stop on **OFF**. Verify the receiving
sequencer and audible alignment separately.

Bench check on Linux: three simulated beats from the JavaScript mapping,
forwarded through PortMidi to a dedicated ALSA sequencer capture, produced
one Start, 72 Clock messages and one Stop. This checks the MIDI transport
bytes, not the timing of the live Mixxx audio engine. The next acceptance
test is to run the mapping on a playing deck, monitor pulse intervals, and
compare the JC303 output with an audible beat reference.
<!-- End AI-generated text. -->
