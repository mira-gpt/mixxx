const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");
const source = fs.readFileSync(path.join(__dirname, "../res/controllers/Deck-MIDI-Clock.js"), "utf8");

const controls = {play: 0, track_loaded: 1, reverse: 0, beat_next: 48000, bpm: 140, beatgrid_position: 0};
const other = {...controls, bpm: 128};
const globalClock = {midi_clock_anchor: -1, midi_clock_override: 2, midi_clock_position: 0, midi_clock_bpm: 0,
    midi_clock_beats: 16, midi_clock_first: 0, midi_clock_beat: 0};
const settings = {start_on_bar: false, auto_first_bar: true, downbeat_offset: 0};
const listeners = new Map();
const decks = {"[Channel1]": other, "[Channel2]": controls};
const output = [];
const markers = [];
const wire = [];
const jumps = [];
const blueTargets = [];
const playRequests = [];
const savedStarts = [];
const context = {
    midi: {
        sendShortMsg: (status, a, b) => {
            assert.deepEqual([a, b], [0, 0]);
            output.push(status);
            wire.push(status);
        },
        sendSysexMsg: (bytes, length) => {
            assert.equal(length, bytes.length);
            markers.push(Array.from(bytes));
            wire.push(0xF0);
        },
    },
    engine: {
        getSetting: (name) => settings[name],
        getValue: (group, key) => {
            if (group === "[App]") {
                assert.equal(key, "num_decks");
                return 2;
            }
            if (group === "[InternalClock]") {
                return globalClock[key];
            }
            return decks[group][key];
        },
        setValue: (group, key, value) => {
            if (key === "midi_start_at_mark") {
                savedStarts.push([group, decks[group].deck_first_saved_beat, value]);
                return;
            }
            if (key === "deck_one_midi_target") {
                blueTargets.push([group, value]);
                return;
            }
            if (key === "midi_phase_jump") {
                jumps.push([group, value]);
                return;
            }
            if (key === "play") {
                playRequests.push([group, value]);
                decks[group].play = value;
                return;
            }
            if (key === "midi_cycle_first" || key === "midi_start_armed" || key === "bpm") {
                decks[group][key] = value;
                return;
            }
            assert.equal(group, "[InternalClock]");
            assert.ok(key === "midi_clock_bpm" || key === "midi_clock_first" || key === "midi_clock_beat");
            globalClock[key] = value;
        },
        makeConnection: (group, key, fn) => {
            const id = group + key;
            listeners.set(id, fn);
            return {disconnect: () => listeners.delete(id)};
        },
    },
};
vm.runInNewContext(source, context);
context.DeckMidiClock.init();
const event = (deck, key, value) => listeners.get("[Channel" + deck + "]" + key)?.(value);
const phase = (value) => event(2, "beat_distance", value);
const set = (key, value, deck = 2) => {
    decks["[Channel" + deck + "]"][key] = value;
    event(deck, key, value);
};
const clock = 0xF8, start = 0xFA, stop = 0xFC;

phase(0.99);
phase(0);
assert.deepEqual(output, []);
set("play", 1);
phase(0.99);
phase(0);
phase(0.01);
for (let i = 1; i < 24; i++) {
    phase((i + 0.1) / 24);
}
assert.deepEqual(output, [start, ...Array(24).fill(clock)]);
phase(0);
assert.equal(output.at(-1), clock);
phase(0.5);
assert.equal(output.at(-1), stop);
phase(0.99);
phase(0);
assert.deepEqual(output.slice(-2), [start, clock]);
set("reverse", 1);
assert.equal(output.at(-1), stop);
phase(0.99);
phase(0);
assert.equal(output.at(-1), stop);
set("reverse", 0);
phase(0.99);
phase(0);
set("play", 0);
assert.deepEqual(output.slice(-3), [start, clock, stop]);

set("play", 1);
controls.beat_next = -1;
phase(0.99);
phase(0);
assert.equal(output.at(-1), stop);
controls.beat_next = 48000;
phase(0.99);
phase(0);
context.DeckMidiClock.shutdown();
assert.deepEqual(output.slice(-3), [start, clock, stop]);
assert.equal(listeners.size, 0);

context.DeckMidiClock.init();
output.length = 0;
set("play", 1);
let beatPosition = 0.9;
let expectedTicks = 0;
let lastTick = Math.floor(beatPosition * 24);
let firstBeat = false;
phase(beatPosition);
for (let block = 0; block < 800; block++) {
    const bpm = block < 400 ? 135 : 145;
    beatPosition += 256 * bpm / (48000 * 60);
    const tick = Math.floor(beatPosition * 24);
    if (tick >= 24) {
        firstBeat = true;
    }
    if (firstBeat) {
        expectedTicks += tick - lastTick;
    }
    lastTick = tick;
    phase(beatPosition % 1);
}
assert.deepEqual(output, [start, ...Array(expectedTicks).fill(clock)]);
context.DeckMidiClock.shutdown();

settings.start_on_bar = true;
assert.deepEqual(markers, []);
controls.play = 0;
other.play = 0;
output.length = 0;
context.DeckMidiClock.init();
const globalEvent = (key, value) => {
    globalClock[key] = value;
    listeners.get("[InternalClock]" + key)?.(value);
};
const position = (beat, deck1) => {
    other.beatgrid_position = deck1;
    globalEvent("midi_clock_position", beat);
};
set("play", 1, 1);
assert.equal(globalClock.midi_clock_bpm, 128);
for (let tick = 46; tick < 96; tick++) {
    position(tick / 24, tick / 24);
}
assert.deepEqual(output, []);
position(4, 4);
assert.deepEqual(output, [start, clock]);
assert.equal(other.midi_cycle_first, 1);
set("play", 1, 2);
assert.equal(other.midi_cycle_first, 0);
assert.equal(globalClock.midi_clock_bpm, 140);
position(97 / 24, 97 / 24);
assert.deepEqual(output, [start, clock, clock]);
set("bpm", 145);
assert.equal(globalClock.midi_clock_bpm, 145);
set("play", 0, 2);
assert.equal(globalClock.midi_clock_bpm, 128);
position(98 / 24, 98 / 24);
assert.deepEqual(output, [start, clock, clock, clock]);

const clicked = 98 / 24;
const beforeClick = wire.length;
globalEvent("midi_clock_anchor", clicked);
assert.ok(Math.abs(other.midi_cycle_first - (1 + clicked)) < 1e-8);
assert.deepEqual(wire.slice(beforeClick), [0xF0, clock]);
assert.deepEqual(markers.at(-1).slice(4, 6), [1, 16]);
position(clicked + 0.01, clicked + 0.01);
assert.equal(wire.length, beforeClick + 2);
set("play", 1, 2);
position(clicked + 1 / 24, clicked + 1 / 24);
assert.deepEqual(output.slice(-3), [clock, clock, clock]);
assert.equal(context.DeckMidiClock.manualAnchor, clicked);

globalEvent("midi_clock_override", 0);
assert.equal(output.at(-1), stop);
assert.equal(globalClock.midi_clock_bpm, 145);
const stoppedOutput = output.length;
set("bpm", 150);
position(clicked + 2 / 24, clicked + 2 / 24);
assert.equal(globalClock.midi_clock_bpm, 150);
assert.equal(output.length, stoppedOutput);

globalEvent("midi_clock_override", 2);
assert.equal(globalClock.midi_clock_bpm, 150);
for (let tick = 100; tick < 120; tick++) {
    controls.beatgrid_position = (tick - 24) / 24;
    position(tick / 24, tick / 24);
}
assert.equal(output.at(-1), stop);
controls.beatgrid_position = 4;
position(5, 5);
assert.deepEqual(output.slice(-3), [stop, start, clock]);
set("play", 0, 1);
const beforePause = output.length;
set("bpm", 0, 2);
set("play", 0, 2);
assert.equal(globalClock.midi_clock_bpm, 150);
assert.equal(controls.midi_cycle_first, 0);
for (let tick = 1; tick <= 16 * 24; ++tick) {
    position(5 + tick / 24, 5);
    assert.equal(globalClock.midi_clock_beat, (4 + Math.floor(tick / 24)) % 16 + 1);
}
assert.deepEqual(output.slice(beforePause), Array(384).fill(clock));
set("bpm", 150, 2);
set("play", 1, 1);
assert.equal(globalClock.midi_clock_bpm, 128);
position(21 + 1 / 24, 5 + 1 / 24);
assert.deepEqual(output.slice(beforePause), Array(385).fill(clock));
set("play", 0, 1);
globalEvent("midi_clock_override", 0);
assert.equal(output.at(-1), stop);
assert.equal(globalClock.midi_clock_bpm, 0);
globalEvent("midi_clock_override", 2);
context.DeckMidiClock.shutdown();
assert.equal(listeners.size, 0);

settings.auto_first_bar = false;
output.length = 0;
context.DeckMidiClock.init();
set("play", 1, 1);
for (let tick = 46; tick < 48; tick++) {
    position(tick / 24, tick / 24);
}
assert.deepEqual(output, []);
position(2, 2);
assert.deepEqual(output, [start, clock]);
globalEvent("midi_clock_anchor", 2);
position(2.01, 2.01);
assert.deepEqual(output, [start, clock, clock]);
context.DeckMidiClock.shutdown();

globalClock.midi_clock_anchor = -1;
globalClock.midi_clock_override = 0;
globalClock.midi_clock_position = 0;
output.length = markers.length = wire.length = 0;
context.DeckMidiClock.init();
position(0, 0);
assert.deepEqual(wire, []);
globalEvent("midi_clock_anchor", 0);
assert.equal(globalClock.midi_clock_beat, 1);
assert.deepEqual(wire, []);
globalEvent("midi_clock_override", 1);
position(0, 0);
assert.deepEqual(wire, [start, 0xF0, clock]);
assert.equal(globalClock.midi_clock_first, 1);
assert.equal(globalClock.midi_clock_beat, 1);
for (let tick = 1; tick <= 16 * 24; tick++) {
    position(tick / 24, tick / 24);
    assert.equal(globalClock.midi_clock_beat, Math.floor(tick / 24) % 16 + 1);
    if (tick === 5) {
        assert.equal(globalClock.midi_clock_first, 0);
    }
}
assert.deepEqual(markers, Array.from({length: 17}, (_, i) =>
    [0xF0, 0x7D, 0x4D, 0x31, i % 16 + 1, 16, 0xF7]));
assert.deepEqual(output, [start, ...Array(16 * 24 + 1).fill(clock)]);
assert.equal(globalClock.midi_clock_first, 1);
globalEvent("midi_clock_beats", 3);
for (let tick = 16 * 24 + 1; tick <= 18 * 24; tick++) {
    position(tick / 24, tick / 24);
}
assert.deepEqual(markers.slice(-2).map((packet) => packet.slice(4, 6)), [[3, 3], [1, 3]]);
assert.equal(globalClock.midi_clock_beat, 1);
assert.equal(globalClock.midi_clock_first, 1);
set("play", 0, 1);
position(18 + 1 / 24, 18);
assert.equal(output.at(-1), clock);
assert.equal(globalClock.midi_clock_bpm, 128);
set("play", 1, 1);
globalEvent("midi_clock_override", 0);
assert.equal(globalClock.midi_clock_first, 0);
assert.equal(globalClock.midi_clock_beat, 0);
assert.equal(output.at(-1), stop);

globalClock.midi_clock_beats = 16;
position(20, 20);
const beforeMark = wire.length;
globalEvent("midi_clock_anchor", 20);
assert.equal(globalClock.midi_clock_beat, 1);
position(21, 21);
assert.equal(wire.length, beforeMark);
assert.equal(globalClock.midi_clock_first, 0);
globalEvent("midi_clock_override", 1);
assert.equal(context.DeckMidiClock.manualAnchor, 20);
for (let tick = 505; tick < 864; ++tick) {
    position(tick / 24, tick / 24);
}
assert.equal(wire.length, beforeMark);
position(36, 36);
assert.deepEqual(wire.slice(-3), [start, 0xF0, clock]);
assert.equal(globalClock.midi_clock_beat, 1);
for (let i = 1; i <= 192; ++i) position(36 + i / 24, 36 + i / 24);
assert.equal(globalClock.midi_clock_beat, 9);
const afterNine = wire.length;
position(36 + 197 / 24, 36 + 197 / 24);
assert.deepEqual(wire.slice(afterNine), [clock]);
for (let i = 198; i <= 382; ++i) position(36 + i / 24, 36 + i / 24);
const beforeWrap = wire.length;
position(52 + 3 / 24, 52 + 3 / 24);
assert.deepEqual(wire.slice(beforeWrap), [0xF0, clock]);
assert.equal(globalClock.midi_clock_beat, 1);
assert.equal(globalClock.midi_clock_first, 1);
position(52 + 4 / 24, 52 + 4 / 24);
assert.deepEqual(wire.slice(beforeWrap), [0xF0, clock, clock]);
for (let tick = 5; tick <= 48 * 24; ++tick) {
    position(52 + tick / 24, 52 + tick / 24);
    assert.ok(Math.abs(other.midi_cycle_first - 5) < 1e-8);
    assert.equal(globalClock.midi_clock_beat, 1 + Math.floor(tick / 24) % 16);
    assert.equal(globalClock.midi_clock_first, Number(tick % (16 * 24) < 5));
}
const clickBeat = (key) => {
    globalEvent(key, 1);
    globalEvent(key, 0);
};
const beforeShift = wire.length;
clickBeat("midi_clock_beat_prev");
assert.equal(globalClock.midi_clock_beat, 16);
assert.equal(globalClock.midi_clock_first, 0);
assert.equal(other.midi_cycle_first, 6);
clickBeat("midi_clock_beat_next");
assert.equal(globalClock.midi_clock_beat, 1);
assert.equal(globalClock.midi_clock_first, 1);
assert.equal(other.midi_cycle_first, 5);
assert.equal(wire.length, beforeShift);
for (let tick = 1; tick <= 24; ++tick) {
    position(100 + tick / 24, 100 + tick / 24);
    if (tick === 12) clickBeat("midi_clock_beat_next");
}
assert.equal(globalClock.midi_clock_beat, 3);
assert.equal(markers.at(-1)[4], 3);
assert.equal(other.midi_cycle_first, 4);
assert.deepEqual(wire.slice(beforeShift), [...Array(23).fill(clock), 0xF0, clock]);
globalEvent("midi_clock_override", 2);
assert.equal(context.DeckMidiClock.beatOffset, 0);
assert.equal(context.DeckMidiClock.manualAnchor, -1);
globalEvent("midi_clock_anchor", 36);
assert.equal(context.DeckMidiClock.autoAnchor, null);
assert.equal(context.DeckMidiClock.manualAnchor, 36);
assert.equal(context.DeckMidiClock.mode, 2);
context.DeckMidiClock.shutdown();

settings.start_on_bar = true;
decks["[Channel1]"].play = 0;
decks["[Channel2]"].play = 0;
decks["[Channel2]"].track_loaded = 0;
decks["[Channel2]"].beatgrid_position = -2;
decks["[Channel2]"].live_source = 0;
decks["[Channel2]"].live_bpm = 0;
globalClock.midi_clock_anchor = -1;
globalClock.midi_clock_override = 2;
globalClock.midi_clock_position = 0;
wire.length = 0;
context.DeckMidiClock.init();
set("live_source", 1);
set("live_bpm", 135);
assert.equal(context.DeckMidiClock.group, "[Channel2]");
assert.equal(globalClock.midi_clock_bpm, 135);
position(4, -2);
assert.deepEqual(wire, []);
globalEvent("midi_clock_anchor", 4);
assert.deepEqual(wire, [start, 0xF0, clock]);
position(4, -2);
assert.deepEqual(wire, [start, 0xF0, clock]);
set("live_bpm", 137);
assert.equal(globalClock.midi_clock_bpm, 137);
assert.equal(context.DeckMidiClock.manualAnchor, 4);
assert.deepEqual(wire, [start, 0xF0, clock]);
set("live_beat_phase", .1);
assert.ok(Math.abs(globalClock.midi_clock_bpm - 137.3) < 1e-8);
assert.equal(context.DeckMidiClock.manualAnchor, 4);
assert.deepEqual(wire, [start, 0xF0, clock]);
set("live_beat_phase", -1);
assert.equal(globalClock.midi_clock_bpm, 137);
for (let tick = 1; tick <= 24; ++tick) {
    if (tick !== 5) position(4 + tick / 24, -2);
}
assert.deepEqual(wire, [start, 0xF0, ...Array(23).fill(clock), 0xF0, clock]);
assert.equal(globalClock.midi_clock_beat, 2);
assert.equal(globalClock.midi_clock_first, 0);
const beforeGap = wire.length;
position(4 + 28 / 24, -2);
assert.deepEqual(wire.slice(beforeGap), [clock]);
position(4 + 33 / 24, -2);
assert.deepEqual(wire.slice(beforeGap), [clock, clock]);
position(4 + 45 / 24, -2);
assert.equal(wire.at(-1), clock);
position(4 + 58 / 24, -2);
assert.equal(wire.at(-1), stop);
globalEvent("midi_clock_anchor", globalClock.midi_clock_position);
assert.deepEqual(wire.slice(-3), [start, 0xF0, clock]);
set("live_source", 0);
assert.equal(globalClock.midi_clock_bpm, 0);
assert.equal(wire.at(-1), stop);
context.DeckMidiClock.shutdown();
globalClock.midi_clock_override = 1;
globalClock.midi_clock_anchor = -1;
globalClock.midi_clock_position = 10;
other.play = 1;
other.beatgrid_position = 5.75;
controls.track_loaded = 1;
controls.bpm = 112;
controls.beatgrid_position = 3.75;
context.DeckMidiClock.init();
const clickDeck = (key, deck) => {
    event(deck, key, 1);
    event(deck, key, 0);
};
clickDeck("snap_one_to_midi", 2);
assert.deepEqual(blueTargets, []);
clickDeck("snap_beat_to_midi", 2);
assert.equal(jumps.length, 0);
assert.equal(controls.bpm, 112);
assert.deepEqual(playRequests, []);
clickDeck("snap_midi_to_beat", 1);
for (let i = 1; i <= 6; i++) position(10 + i / 24, 5.75 + i / 24);
assert.deepEqual(wire.slice(-3), [start, 0xF0, clock]);
const beforeAlign = {...globalClock};
clickDeck("snap_one_to_midi", 1);
clickDeck("snap_one_to_midi", 2);
assert.deepEqual(blueTargets, [["[Channel1]", other.midi_cycle_first], ["[Channel2]", 4.75]]);
assert.deepEqual(beforeAlign, globalClock);
assert.deepEqual(playRequests, []);
assert.equal(controls.bpm, 112);
assert.equal(jumps.length, 0);
clickDeck("snap_beat_to_midi", 2);
assert.deepEqual(playRequests, [["[Channel2]", 1]]);
controls.beatgrid_position = 3.25;
clickDeck("snap_beat_to_midi", 2);
assert.equal(playRequests.length, 1);
assert.deepEqual(jumps, [["[Channel2]", -3.75], ["[Channel2]", -3.25]]);
assert.equal(controls.bpm, 128);
controls.beatgrid_position = 31.75;
clickDeck("snap_beat_to_midi", 2);
assert.equal(jumps.at(-1)[1], .25);
globalEvent("midi_clock_beat_prev", 1);
controls.beatgrid_position = .5;
clickDeck("snap_beat_to_midi", 2);
assert.equal(jumps.at(-1)[1], 14.5);
globalEvent("midi_clock_beat_next", 1);
controls.beatgrid_position = 16;
controls.bpm = 110;
controls.play = 0;
clickDeck("snap_midi_to_beat", 2);
assert.equal(controls.play, 0);
clickDeck("snap_beat_to_midi", 2);
assert.equal(controls.play, 1);
assert.equal(playRequests.length, 2);
assert.equal(controls.bpm, 128);
assert.equal(jumps.length, 4);
const clockBeforeMark = {...globalClock};
const packetsBeforeMark = wire.length;
controls.deck_beat_one = 19;
other.deck_beat_one = 8;
clickDeck("snap_beat_to_midi", 2);
assert.deepEqual(jumps.at(-1), ["[Channel2]", 3]);
controls.deck_beat_one = -2;
clickDeck("snap_beat_to_midi", 2);
assert.equal(jumps.length, 5);
assert.deepEqual(globalClock, clockBeforeMark);
assert.equal(wire.length, packetsBeforeMark);
other.deck_beat_one = -2;
for (let beat = 1; beat <= 16; ++beat) {
    controls.beatgrid_position = 32.5;
    clickDeck("snap_beat_to_midi", 2);
    const target = controls.beatgrid_position + jumps.at(-1)[1];
    assert.equal(target % 16, beat - 1);
    assert.ok(Math.abs(target - controls.beatgrid_position) <= 8);
    globalEvent("midi_clock_beat_next", 1);
}
const beforeSnap = wire.length;
other.beatgrid_position = 6.5;
clickDeck("snap_midi_to_beat", 1);
assert.equal(wire.length, beforeSnap);
assert.equal(globalClock.midi_clock_bpm, 128);
for (let i = 1; i <= 12; i++) position(10.25 + i / 24, 6.5 + i / 24);
assert.deepEqual(wire.slice(beforeSnap), [...Array(11).fill(clock), 0xF0, clock]);
assert.equal(globalClock.midi_clock_beat, 2);
const beforeReverseAlign = wire.length;
other.deck_beat_one = 8;
other.beatgrid_position = 7.5;
clickDeck("snap_midi_to_one", 1);
assert.equal(globalClock.midi_clock_beat, 16);
assert.equal(other.midi_cycle_first, 9);
assert.equal(other.deck_beat_one, 8);
assert.equal(other.beatgrid_position, 7.5);
assert.equal(globalClock.midi_clock_bpm, 128);
assert.equal(wire.length, beforeReverseAlign);
other.deck_beat_one = 7;
clickDeck("snap_midi_to_one", 1);
assert.equal(globalClock.midi_clock_beat, 1);
other.deck_beat_one = -2;
controls.beatgrid_position = -2;
clickDeck("snap_beat_to_midi", 2);
set("live_source", 1);
set("live_bpm", 128);
set("live_beat_phase", .25);
clickDeck("snap_beat_to_midi", 2);
clickDeck("snap_midi_to_beat", 2);
assert.equal(context.DeckMidiClock.manualAnchor, 11.5);
for (let i = 1; i <= 18; i++) position(10.75 + i / 24, 7 + i / 24);
assert.deepEqual(wire.slice(-3), [start, 0xF0, clock]);
const beforeLiveSnap = wire.length;
clickDeck("snap_midi_to_beat", 2);
assert.equal(context.DeckMidiClock.manualAnchor, 11.25);
assert.equal(wire.length, beforeLiveSnap);
globalEvent("midi_clock_override", 0);
other.beatgrid_position = 8.25;
clickDeck("snap_beat_to_midi", 1);
clickDeck("snap_midi_to_beat", 1);
assert.equal(context.DeckMidiClock.manualAnchor, -1);
assert.equal(jumps.length, 21);
context.DeckMidiClock.shutdown();
Object.assign(globalClock, {midi_clock_override: 0, midi_clock_manual_bpm: 0,
    midi_clock_position: 0, midi_clock_anchor: -1, midi_clock_beats: 16});
for (const deck of Object.values(decks)) {
    Object.assign(deck, {play: 0, live_source: 0, track_loaded: 0, reverse: 0});
}
wire.length = markers.length = 0;
context.DeckMidiClock.init();
globalEvent("midi_clock_manual_bpm", 127.5);
assert.equal(globalClock.midi_clock_bpm, 127.5);
position(1, 0);
globalEvent("midi_clock_override", 1);
position(2, 0);
assert.deepEqual(wire, []);
globalEvent("midi_clock_anchor", 2);
assert.deepEqual(wire, [start, 0xF0, clock]);
assert.equal(markers[0][4], 1);
for (let i = 1; i <= 24; ++i) position(2 + i / 24, 0);
assert.equal(globalClock.midi_clock_beat, 2);
set("track_loaded", 1);
set("play", 1);
set("bpm", 138);
assert.equal(globalClock.midi_clock_bpm, 127.5);
globalEvent("midi_clock_manual_bpm", 129);
assert.equal(globalClock.midi_clock_bpm, 129);
assert.equal(wire.includes(stop), false);
globalEvent("midi_clock_manual_bpm", 0);
assert.equal(globalClock.midi_clock_bpm, 138);
globalEvent("midi_clock_manual_bpm", 129);
globalEvent("midi_clock_override", 2);
assert.equal(globalClock.midi_clock_bpm, 138);
context.DeckMidiClock.shutdown();
for (const count of [16, 32]) {
    Object.assign(globalClock, {midi_clock_override: 1, midi_clock_manual_bpm: 128,
        midi_clock_position: 0, midi_clock_anchor: -1, midi_clock_beats: count});
    Object.assign(controls, {play: 0, track_loaded: 1, bpm: 115, beatgrid_position: 2.5,
        deck_beat_one: 3, reverse: 0, live_source: 0});
    playRequests.length = jumps.length = 0;
    context.DeckMidiClock.init();
    globalEvent("midi_clock_anchor", 0);
    clickDeck("midi_start_on_one", 2);
    assert.equal(controls.midi_start_armed, 1);
    assert.deepEqual(jumps, [["[Channel2]", .5]]);
    assert.equal(controls.bpm, 128);
    for (let i = 1; i < count * 24; ++i) position(i / 24, 0);
    globalEvent("midi_clock_manual_bpm", 130);
    assert.deepEqual(playRequests, []);
    assert.deepEqual(jumps, [["[Channel2]", .5]]);
    position(count, 0);
    assert.equal(globalClock.midi_clock_beat, 1);
    assert.equal(controls.bpm, 130);
    assert.equal(controls.midi_start_armed, 0);
    assert.deepEqual(jumps, [["[Channel2]", .5]]);
    assert.deepEqual(playRequests, [["[Channel2]", 1]]);
    clickDeck("midi_start_on_one", 2);
    assert.equal(controls.midi_start_armed, 0);
    set("play", 0);
    clickDeck("midi_start_on_one", 2);
    globalEvent("midi_clock_manual_bpm", 132);
    clickDeck("midi_start_on_one", 2);
    assert.equal(controls.bpm, 130);
    assert.equal(controls.midi_start_armed, 0);
    clickDeck("midi_start_on_one", 2);
    set("track_loaded", 0);
    set("track_loaded", 1);
    globalEvent("midi_clock_anchor", count);
    assert.equal(playRequests.length, 1);
    clickDeck("midi_start_on_one", 2);
    globalEvent("midi_clock_override", 0);
    assert.equal(controls.midi_start_armed, 0);
    context.DeckMidiClock.shutdown();
}
for (const count of [16, 32]) {
    for (const [grid, saved, expected] of [[0, 160, true], [0.2, 33, true],
        [0, -2, false], [0, 0, false], [32, 16, false]]) {
        Object.assign(globalClock, {midi_clock_override: 1, midi_clock_manual_bpm: 128,
            midi_clock_position: 0, midi_clock_anchor: -1, midi_clock_beats: count});
        Object.assign(controls, {play: 0, track_loaded: 1, beatgrid_position: grid,
            deck_beat_one: 0, deck_beat_marked: saved !== -2 ? 1 : 0,
            deck_first_saved_beat: saved, reverse: 0, live_source: 0});
        savedStarts.length = playRequests.length = jumps.length = 0;
        context.DeckMidiClock.init();
        globalEvent("midi_clock_anchor", 0);
        clickDeck("midi_start_on_one", 2);
        assert.deepEqual(savedStarts, expected ? [["[Channel2]", saved, 1]] : []);
        for (let i = 1; i < count * 24; ++i) position(i / 24, 0);
        assert.deepEqual(savedStarts, expected ? [["[Channel2]", saved, 1]] : []);
        assert.deepEqual(playRequests, []);
        position(count, 0);
        assert.deepEqual(savedStarts, expected ? [["[Channel2]", saved, 1]] : []);
        assert.deepEqual(jumps, []);
        assert.deepEqual(playRequests, [["[Channel2]", 1]]);
        context.DeckMidiClock.shutdown();
    }
}
for (const count of [16, 32]) {
    Object.assign(globalClock, {midi_clock_override: 1, midi_clock_manual_bpm: 0,
        midi_clock_position: 0, midi_clock_anchor: -1, midi_clock_beats: count});
    Object.assign(other, {play: 1, quantize: 1, track_loaded: 1, reverse: 0,
        live_source: 0, beat_next: 48000, beatgrid_position: 7.75});
    controls.play = 0;
    context.DeckMidiClock.init();
    position(2, 7.75);
    const before = markers.length;
    globalEvent("midi_clock_anchor", 2);
    assert.equal(other.midi_cycle_first, 9);
    for (let i = 1; i < 6; ++i) position(2 + i / 24, 7.75 + i / 24);
    assert.equal(markers.length, before);
    position(2.25, 7.995);
    assert.equal(other.midi_cycle_first, 9);
    assert.equal(markers.length, before + 1);
    assert.equal(globalClock.midi_clock_beat, 1);
    for (let i = 1; i <= 30; ++i) position(2.25 + i / 24, 8 + i / 24);
    globalEvent("midi_clock_anchor", 3.5);
    assert.equal(other.midi_cycle_first, 10);
    assert.equal(globalClock.midi_clock_beat, 1);
    for (let i = 1; i <= 18; ++i) position(3.5 + i / 24, 9.25 + i / 24);
    assert.equal(globalClock.midi_clock_beat, 2);
    assert.equal(other.midi_cycle_first, 10);
    other.quantize = 0;
    position(4.5, 10.25);
    globalEvent("midi_clock_anchor", 4.5);
    assert.equal(other.midi_cycle_first, 11.25);
    context.DeckMidiClock.shutdown();
}
console.log("Deck MIDI Clock tests passed");
