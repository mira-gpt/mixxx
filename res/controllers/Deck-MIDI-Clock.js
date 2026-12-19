var DeckMidiClock = {
    decks: new Map(),
    sourceConnections: [],
    globalConnections: [],
    group: null,
    sourceLive: false,
    startOrder: 0,
    sourceRevision: 0,
    lastPhase: null,
    lastGridTick: null,
    autoAnchor: null,
    mode: 0,
    markedAnchor: -1,
    snappedSource: null,
    manualAnchor: -1,
    liveTrim: 0,
    disabled: false,
    running: false,
    firstBeatLit: false,
    currentBeat: 0,
    beatOffset: 0,

    shiftBeat(delta) {
        if (!this.numberedBeats || !this.running || !this.currentBeat || this.lastGridTick === null) {
            return;
        }
        const count = engine.getValue("[InternalClock]", "midi_clock_beats");
        const beat = (this.currentBeat - 1 + delta + count) % count + 1;
        this.beatOffset = (beat - 1 - Math.floor(this.lastGridTick / 24)) % count;
        this.setCurrentBeat(beat);
        this.setFirstBeatLight(beat === 1 && this.lastGridTick % 24 < 5);
        if (this.group === null) {
            return;
        }
        const first = engine.getValue(this.group, "midi_cycle_first");
        if (first >= 1) {
            engine.setValue(this.group, "midi_cycle_first", 1 + (first - 1 - delta + count) % count);
        }
    },

    send(status) {
        midi.sendShortMsg(status, 0, 0);
    },

    setFirstBeatLight(lit) {
        if (this.firstBeatLit !== lit) {
            this.firstBeatLit = lit;
            engine.setValue("[InternalClock]", "midi_clock_first", lit ? 1 : 0);
        }
    },

    setCurrentBeat(beat) {
        if (this.currentBeat !== beat) {
            this.currentBeat = beat;
            engine.setValue("[InternalClock]", "midi_clock_beat", beat);
        }
    },

    clearWaveform() {
        if (this.numberedBeats && this.group !== null) {
            engine.setValue(this.group, "midi_cycle_first", 0);
        }
    },

    reset() {
        this.clearWaveform();
        if (this.running) {
            this.send(0xFC);
        }
        this.running = false;
        this.setCurrentBeat(0);
        this.setFirstBeatLight(false);
        this.lastPhase = null;
        this.lastGridTick = null;
    },

    ready() {
        const get = (control) => engine.getValue(this.group, control);
        return get("play") === 1 && get("track_loaded") === 1 &&
            get("reverse") === 0 && get("beat_next") >= 0;
    },

    isLive(group = this.group) {
        return group !== null && engine.getValue(group, "live_source") === 1;
    },

    onPhase(phase) {
        if (!this.ready() || !Number.isFinite(phase) || phase < 0 || phase > 1) {
            this.reset();
            return;
        }
        const previous = this.lastPhase;
        this.lastPhase = phase;
        if (previous === null) {
            return;
        }

        const ticksPerBeat = 24;
        const previousTick = Math.min(ticksPerBeat - 1, Math.floor(previous * ticksPerBeat));
        const tick = Math.min(ticksPerBeat - 1, Math.floor(phase * ticksPerBeat));
        const wrap = previous >= 0.75 && phase < 0.25;
        const crossed = tick - previousTick + (wrap ? ticksPerBeat : 0);
        // Begin AI-generated text.
        // A dropped tick or discontinuity invalidates the receiver's position.
        // Stop and re-arm instead of emitting a burst of late ticks.
        // End AI-generated text.
        if (crossed < 0 || crossed > 1) {
            this.reset();
            this.lastPhase = phase;
            return;
        }
        if (!this.running && wrap && crossed === 1) {
            this.send(0xFA);
            this.running = true;
        }
        if (this.running && crossed === 1) {
            this.send(0xF8);
        }
    },

    manualTempo() {
        const bpm = engine.getValue("[InternalClock]", "midi_clock_manual_bpm");
        return this.mode !== 2 && Number.isFinite(bpm) && bpm >= 1 && bpm <= 400 ? bpm : 0;
    },

    followTempo() {
        const manual = this.manualTempo();
        if (manual) {
            engine.setValue("[InternalClock]", "midi_clock_bpm", manual);
            return;
        }
        if (this.group === null && this.running) {
            return;
        }
        const bpm = this.group === null || engine.getValue(this.group, "reverse") !== 0
            ? 0
            : engine.getValue(this.group, this.isLive() ? "live_bpm" : "bpm");
        const trim = this.isLive() && this.manualAnchor >= 0 ? this.liveTrim : 0;
        const valid = Number.isFinite(bpm) && bpm > 0 && bpm <= 400;
        if (!valid && this.running && !this.isLive()) {
            return;
        }
        engine.setValue("[InternalClock]", "midi_clock_bpm", valid ? bpm + trim : 0);
    },

    alignDeckOne(group) {
        if (!this.running || !this.numberedBeats || this.disabled || this.isLive(group) ||
                !engine.getValue(group, "track_loaded") || engine.getValue(group, "reverse")) return;
        const count = engine.getValue("[InternalClock]", "midi_clock_beats");
        const grid = engine.getValue(group, "beatgrid_position");
        const position = engine.getValue("[InternalClock]", "midi_clock_position");
        const anchor = this.manualAnchor >= 0 ? this.manualAnchor : this.autoAnchor;
        if (!Number.isInteger(count) || count < 1 || count > 127 ||
                !Number.isFinite(grid) || grid < -1 || !Number.isFinite(anchor) ||
                !Number.isFinite(position)) return;
        const visible = engine.getValue(group, "midi_cycle_first");
        const first = grid - (position - anchor) - this.beatOffset;
        engine.setValue(group, "deck_one_midi_target",
                group === this.group && visible >= 1 && visible < count + 1
                    ? visible : 1 + ((first % count) + count) % count);
    },

    jumpToPhase(group, grid, count, phase) {
        const mark = engine.getValue(group, "deck_beat_one");
        const first = Number.isInteger(mark) && mark >= -1
            ? mark : (this.autoFirstBar ? this.downbeatOffset : 0);
        const diff = phase + first - grid;
        let delta = diff - count * Math.round(diff / count);
        if (grid + delta < -1e-8 && count > 1) delta += count;
        if (Math.abs(delta) > 1e-8) engine.setValue(group, "midi_phase_jump", delta);
    },

    prepareOnOne(group) {
        const grid = engine.getValue(group, "beatgrid_position");
        const count = engine.getValue("[InternalClock]", "midi_clock_beats");
        if (!Number.isFinite(grid) || grid < -1 ||
                !Number.isInteger(count) || count < 1 || count > 127) return false;
        const bpm = engine.getValue("[InternalClock]", "midi_clock_bpm");
        if (Number.isFinite(bpm) && bpm > 0) engine.setValue(group, "bpm", bpm);
        if (engine.getValue(group, "deck_beat_marked")) {
            const saved = engine.getValue(group, "deck_first_saved_beat");
            if (Number.isInteger(saved) && saved >= 0 && grid < saved) {
                engine.setValue(group, "midi_start_at_mark", 1);
                return true;
            }
        }
        this.jumpToPhase(group, grid, count, 0);
        return true;
    },

    snapPhase(group, moveClock, alignOne = false) {
        const bpm = engine.getValue("[InternalClock]", "midi_clock_bpm");
        if (!this.barStart || this.disabled || (this.group === null && !this.running) ||
                !Number.isFinite(bpm) || bpm <= 0 ||
                engine.getValue(group, "reverse") !== 0) {
            return;
        }
        const live = this.isLive(group);
        const grid = engine.getValue(group, live ? "live_beat_phase" : "beatgrid_position");
        if (!Number.isFinite(grid) || (live
                ? !moveClock || grid < 0 || grid >= 1
                : grid < -1 || !engine.getValue(group, "track_loaded") ||
                    (moveClock && !engine.getValue(group, "play")))) {
            return;
        }
        const position = engine.getValue("[InternalClock]", "midi_clock_position");
        if (!Number.isFinite(position)) {
            return;
        }
        const phase = grid - Math.floor(grid);
        if (!moveClock) {
            const anchor = this.manualAnchor >= 0 ? this.manualAnchor : this.autoAnchor;
            if (!this.running || !Number.isFinite(anchor)) {
                return;
            }
            const count = this.numberedBeats ? engine.getValue("[InternalClock]", "midi_clock_beats") : 1;
            if (!Number.isInteger(count) || count < 1 || count > 127) {
                return;
            }
            engine.setValue(group, "bpm", bpm);
            this.jumpToPhase(group, grid, count, position - anchor + this.beatOffset);
            if (!engine.getValue(group, "play")) {
                engine.setValue(group, "play", 1);
            }
            return;
        }
        if (alignOne) {
            if (!this.running || !this.numberedBeats || live) return;
            const count = engine.getValue("[InternalClock]", "midi_clock_beats");
            const mark = engine.getValue(group, "deck_beat_one");
            if (!Number.isInteger(count) || count < 1 || count > 127 ||
                    !Number.isInteger(mark) || mark < -1) return;
            const offset = Math.floor(grid) - mark;
            this.setCurrentBeat(1 + ((offset % count) + count) % count);
        }
        const anchor = position - phase + (this.running ? 0 : 1);
        this.snappedSource = null;
        this.manualAnchor = anchor >= 0 ? anchor : -1;
        this.autoAnchor = anchor >= 0 ? null : anchor;
        this.beatOffset = this.running ? Math.max(0, this.currentBeat - 1) : 0;
        this.lastGridTick = Math.floor((position - anchor) * 24 + 1e-8);
        this.setFirstBeatLight(this.currentBeat === 1 && phase < 5 / 24);
        if (this.running && this.numberedBeats) {
            this.updateWaveform(phase, engine.getValue("[InternalClock]", "midi_clock_beats"));
        }
    },

    updateWaveform(elapsed, count) {
        if (this.group === null) {
            return;
        }
        const grid = engine.getValue(this.group, "beatgrid_position");
        let first = grid - elapsed - this.beatOffset;
        if (this.snappedSource === this.sourceRevision && Math.abs(first - Math.round(first)) < 1 / 24) {
            first = Math.round(first);
        }
        engine.setValue(this.group, "midi_cycle_first",
                !this.isLive() && Number.isFinite(grid) && grid >= -1
                        ? 1 + ((first % count) + count) % count : 0);
    },

    onLiveBeat(phase) {
        let trim = 0;
        if (!this.disabled && this.isLive() && this.manualAnchor >= 0 &&
                Number.isFinite(phase) && phase >= 0 && phase < 1) {
            const position = engine.getValue("[InternalClock]", "midi_clock_position");
            let difference = phase - (position - this.manualAnchor);
            difference -= Math.round(difference);
            if (Math.abs(difference) > .015) {
                trim = Math.max(-.4, Math.min(.4, 3 * difference));
            }
        }
        if (trim !== this.liveTrim) {
            this.liveTrim = trim;
            this.followTempo();
        }
    },

    onMode(mode) {
        this.reset();
        this.snappedSource = null;
        this.beatOffset = 0;
        this.mode = mode;
        this.disabled = mode === 0;
        if (this.disabled) {
            for (const deck of this.decks.values()) deck.setArmed(false);
        }
        this.manualAnchor = mode === 1 ? this.markedAnchor : -1;
        this.liveTrim = 0;
        this.autoAnchor = null;
        if (this.manualAnchor >= 0 &&
                engine.getValue("[InternalClock]", "midi_clock_position") === this.manualAnchor) {
            this.lastGridTick = -1;
        }
        this.followTempo();
    },

    onMark(position) {
        if (!Number.isFinite(position) || position < 0) {
            return;
        }
        let anchor = position;
        this.snappedSource = null;
        if (this.group !== null && !this.isLive() && this.ready() &&
                engine.getValue(this.group, "quantize") > 0) {
            const grid = engine.getValue(this.group, "beatgrid_position");
            if (Number.isFinite(grid) && grid >= -1) {
                anchor += Math.round(grid) - grid;
                this.snappedSource = this.sourceRevision;
            }
        }
        this.markedAnchor = anchor;
        this.beatOffset = 0;
        if (this.disabled) {
            this.setCurrentBeat(1);
            this.setFirstBeatLight(true);
            return;
        }
        this.manualAnchor = anchor >= 0 ? anchor : -1;
        this.autoAnchor = anchor >= 0 ? null : anchor;
        this.liveTrim = 0;
        this.lastGridTick = Math.min(-1, Math.floor((position - anchor) * 24 + 1e-8));
        this.followTempo();
        if (engine.getValue("[InternalClock]", "midi_clock_bpm") > 0) {
            if (position < anchor) {
                if (this.numberedBeats) {
                    this.updateWaveform(position - anchor, engine.getValue("[InternalClock]", "midi_clock_beats"));
                }
            } else {
                this.onMidiPosition(position, true);
            }
        }
    },

    onMidiPosition(position, marking = false) {
        if (!Number.isFinite(position)) {
            return;
        }
        if (this.disabled) {
            if (this.firstBeatLit && position - this.markedAnchor >= 5 / 24) {
                this.setFirstBeatLight(false);
            }
            return;
        }
        if (this.group === null && !this.running && !(this.manualTempo() && this.manualAnchor >= 0)) {
            return;
        }
        if (this.manualAnchor < 0 && this.autoAnchor === null) {
            if (this.mode === 1 || this.isLive()) {
                return;
            }
            const grid = engine.getValue(this.group, "beatgrid_position");
            if (!Number.isFinite(grid) || grid < -1) {
                return;
            }
            const gridAnchor = this.autoFirstBar ? this.downbeatOffset : Math.ceil(grid - 1e-8);
            this.autoAnchor = position - grid + gridAnchor;
        }
        const anchor = this.manualAnchor >= 0 ? this.manualAnchor : this.autoAnchor;
        const tick = Math.floor((position - anchor) * 24 + 1e-8);
        const previous = this.lastGridTick;
        if (previous === tick) {
            return;
        }
        const maxTickAdvance = this.running && this.numberedBeats ? 12 : 1;
        if (!marking && previous !== null && (tick < previous || tick - previous > maxTickAdvance)) {
            this.reset();
            this.lastGridTick = tick;
            return;
        }
        this.lastGridTick = tick;
        const count = this.numberedBeats ? engine.getValue("[InternalClock]", "midi_clock_beats") : 4;
        const ticksPerStart = this.manualAnchor >= 0 ? 24 * Math.max(1, count) : this.autoFirstBar ? 96 : 24;
        const isDownbeat = marking || (tick >= 0 && tick % ticksPerStart === 0);
        if (!this.running && isDownbeat && (previous !== null || Math.abs(position - anchor - tick / 24) < 1e-8)) {
            this.send(0xFA);
            this.running = true;
        }
        if (this.running) {
            let firstBeat = false;
            if (this.numberedBeats &&
                    (previous === null || Math.floor(tick / 24) !== Math.floor(previous / 24))) {
                const beat = ((Math.floor(tick / 24) + this.beatOffset) % count + count) % count + 1;
                // Private, non-commercial SysEx: "M1", beat number, cycle length.
                const marker = [0xF0, 0x7D, 0x4D, 0x31, beat, count, 0xF7];
                midi.sendSysexMsg(marker, marker.length);
                this.updateWaveform(position - anchor, count);
                this.setCurrentBeat(beat);
                this.setFirstBeatLight(beat === 1 && tick % 24 < 5);
                firstBeat = beat === 1;
            } else if (tick % 24 >= 5 && this.firstBeatLit) {
                this.setFirstBeatLight(false);
            }
            this.send(0xF8);
            if (firstBeat) {
                for (const [group, deck] of this.decks) {
                    if (!deck.armed) continue;
                    deck.setArmed(false);
                    if (engine.getValue(group, "play") || this.isLive(group) ||
                            !engine.getValue(group, "track_loaded") || engine.getValue(group, "reverse")) continue;
                    const bpm = engine.getValue("[InternalClock]", "midi_clock_bpm");
                    if (!Number.isFinite(bpm) || bpm <= 0) continue;
                    engine.setValue(group, "bpm", bpm);
                    engine.setValue(group, "play", 1);
                }
            }
        }
    },

    selectSource() {
        let group = null;
        let newest = -1;
        for (const [candidate, deck] of this.decks) {
            if (deck.playing && deck.order > newest) {
                group = candidate;
                newest = deck.order;
            }
        }
        if (group === this.group) {
            return;
        }
        this.clearWaveform();

        if (!this.barStart || (!this.manualTempo() && (this.sourceLive || this.isLive(group))) ||
                (!this.running && (group === null || this.group === null))) {
            this.reset();
            this.autoAnchor = null;
            if (group !== null && this.barStart && this.manualAnchor >= 0) {
                const position = engine.getValue("[InternalClock]", "midi_clock_position");
                if (position === this.manualAnchor) {
                    this.lastGridTick = -1;
                }
            }
        }
        this.sourceConnections.forEach((connection) => connection.disconnect());
        this.sourceConnections = [];
        this.group = group;
        this.sourceLive = this.isLive(group);
        this.liveTrim = 0;
        const revision = ++this.sourceRevision;
        if (this.barStart) {
            this.followTempo();
        }
        if (group === null) {
            return;
        }
        const onSource = (callback) => (value) => {
            if (revision === this.sourceRevision) {
                callback(value);
            }
        };
        if (this.barStart) {
            this.sourceConnections = [
                engine.makeConnection(group, "bpm", onSource(() => this.followTempo())),
                engine.makeConnection(group, "live_bpm", onSource(() => this.followTempo())),
                engine.makeConnection(group, "live_beat_phase", onSource((phase) => this.onLiveBeat(phase))),
                engine.makeConnection(group, "reverse", onSource(() => {
                    if (this.manualTempo()) return;
                    this.reset();
                    this.followTempo();
                })),
            ];
        } else {
            this.sourceConnections = [
                engine.makeConnection(group, "beat_distance", onSource((phase) => this.onPhase(phase))),
                engine.makeConnection(group, "track_loaded", onSource(() => this.reset())),
                engine.makeConnection(group, "reverse", onSource(() => this.reset())),
            ];
        }
    },

    updateDecks(count) {
        const groups = new Set();
        for (let deck = 1; deck <= Math.min(count, 4); deck++) {
            groups.add("[Channel" + deck + "]");
        }
        for (const [group, deck] of this.decks) {
            if (!groups.has(group)) {
                deck.setArmed(false);
                deck.connections.forEach((connection) => connection.disconnect());
                this.decks.delete(group);
            }
        }
        for (const group of groups) {
            if (this.decks.has(group)) {
                continue;
            }
            const active = () => engine.getValue(group, "play") === 1 ||
                (this.barStart && this.isLive(group) && engine.getValue(group, "live_bpm") > 0);
            const deck = {playing: active(), order: 0, armed: false};
            deck.setArmed = (armed) => {
                if (deck.armed === armed) return;
                if (armed && !this.prepareOnOne(group)) return;
                deck.armed = armed;
                engine.setValue(group, "midi_start_armed", armed ? 1 : 0);
            };
            const update = () => {
                const playing = active();
                if (deck.armed && (playing || this.isLive(group))) deck.setArmed(false);
                if (this.decks.get(group) !== deck || playing === deck.playing) {
                    return;
                }
                deck.playing = playing;
                if (playing) {
                    deck.order = ++this.startOrder;
                }
                this.selectSource();
            };
            deck.connections = [
                engine.makeConnection(group, "midi_start_on_one", (v) => {
                    if (v > 0) deck.setArmed(!deck.armed && this.numberedBeats && !this.disabled &&
                        !active() && !this.isLive(group) && !engine.getValue(group, "reverse") &&
                        engine.getValue(group, "track_loaded") === 1 &&
                        engine.getValue(group, "beatgrid_position") >= -1);
                }),
                engine.makeConnection(group, "track_loaded", () => deck.setArmed(false)),
                engine.makeConnection(group, "reverse", (v) => v && deck.setArmed(false)),
                engine.makeConnection(group, "snap_one_to_midi", (v) => v > 0 && this.alignDeckOne(group)),
                engine.makeConnection(group, "snap_midi_to_one", (v) => v > 0 && this.snapPhase(group, true, true)),
                engine.makeConnection(group, "snap_beat_to_midi", (v) => v > 0 && this.snapPhase(group, false)),
                engine.makeConnection(group, "snap_midi_to_beat", (v) => v > 0 && this.snapPhase(group, true)),
                engine.makeConnection(group, "play", update),
                engine.makeConnection(group, "live_source", update),
                engine.makeConnection(group, "live_bpm", update),
            ];
            this.decks.set(group, deck);
        }
        this.selectSource();
    },

    init() {
        const offset = Number(engine.getSetting("downbeat_offset"));
        this.downbeatOffset = Number.isInteger(offset) && offset >= 0 && offset <= 3 ? offset : 0;
        this.barStart = engine.getSetting("start_on_bar") !== false;
        this.numberedBeats = this.barStart && engine.getValue("[InternalClock]", "midi_clock_beats") > 0;
        this.autoFirstBar = engine.getSetting("auto_first_bar") === true;
        if (this.barStart) {
            this.markedAnchor = engine.getValue("[InternalClock]", "midi_clock_anchor");
            this.onMode(engine.getValue("[InternalClock]", "midi_clock_override"));
            this.globalConnections = [
                engine.makeConnection("[InternalClock]", "midi_clock_beat_prev", (v) => v > 0 && this.shiftBeat(-1)),
                engine.makeConnection("[InternalClock]", "midi_clock_beat_next", (v) => v > 0 && this.shiftBeat(1)),
                engine.makeConnection("[InternalClock]", "midi_clock_override", (mode) => this.onMode(mode)),
                engine.makeConnection("[InternalClock]", "midi_clock_manual_bpm", () => this.followTempo()),
                engine.makeConnection("[InternalClock]", "midi_clock_anchor", (anchor) => this.onMark(anchor)),
                engine.makeConnection("[InternalClock]", "midi_clock_position", (position) => this.onMidiPosition(position)),
            ];
        }
        this.startOrder = 0;
        this.numDecks = engine.makeConnection("[App]", "num_decks", (count) => this.updateDecks(count));
        this.updateDecks(engine.getValue("[App]", "num_decks"));
    },

    shutdown() {
        this.numDecks?.disconnect();
        this.numDecks = null;
        this.updateDecks(0);
        this.reset();
        if (this.barStart) {
            this.followTempo();
        }
        this.globalConnections.forEach((connection) => connection.disconnect());
        this.globalConnections = [];
    },
};
