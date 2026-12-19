const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");
const source = fs.readFileSync(path.join(__dirname, "../res/controllers/Deck-MIDI-Clock.js"), "utf8");

const controls = {play: 0, track_loaded: 1, reverse: 0, beat_next: 48000, bpm: 140, beatgrid_position: 0};
const other = {...controls, bpm: 128};
const globalClock = {midi_clock_anchor: -1, midi_clock_position: 0, midi_clock_bpm: 0};
const settings = {start_on_bar: false, auto_first_bar: true, downbeat_offset: 0};
const listeners = new Map();
const decks = {"[Channel1]": other, "[Channel2]": controls};
const output = [];
const context = {
    midi: {sendShortMsg: (status, a, b) => {
        assert.deepEqual([a, b], [0, 0]);
        output.push(status);
    }},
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
            assert.equal(group, "[InternalClock]");
            assert.equal(key, "midi_clock_bpm");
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
set("play", 1, 2);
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
globalEvent("midi_clock_anchor", clicked);
assert.equal(output.at(-1), stop);
position(clicked + 0.01, clicked + 0.01);
assert.deepEqual(output.slice(-3), [stop, start, clock]);
set("play", 1, 2);
position(clicked + 1 / 24, clicked + 1 / 24);
assert.deepEqual(output.slice(-3), [start, clock, clock]);
assert.equal(context.DeckMidiClock.manualAnchor, clicked);

globalEvent("midi_clock_anchor", -2);
assert.equal(output.at(-1), stop);
assert.equal(globalClock.midi_clock_bpm, 0);
const stoppedOutput = output.length;
set("bpm", 150);
position(clicked + 2 / 24, clicked + 2 / 24);
assert.equal(globalClock.midi_clock_bpm, 0);
assert.equal(output.length, stoppedOutput);

globalEvent("midi_clock_anchor", -1);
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
set("play", 0, 2);
assert.equal(output.at(-1), stop);
assert.equal(globalClock.midi_clock_bpm, 0);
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
assert.deepEqual(output.slice(-3), [stop, start, clock]);
context.DeckMidiClock.shutdown();
console.log("Deck MIDI Clock tests passed");
