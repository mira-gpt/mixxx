var DeckMidiClock = {
    decks: new Map(),
    sourceConnections: [],
    globalConnections: [],
    group: null,
    startOrder: 0,
    sourceRevision: 0,
    lastPhase: null,
    lastGridTick: null,
    autoAnchor: null,
    manualAnchor: -1,
    disabled: false,
    running: false,

    send(status) {
        midi.sendShortMsg(status, 0, 0);
    },

    reset() {
        if (this.running) {
            this.send(0xFC);
        }
        this.running = false;
        this.lastPhase = null;
        this.lastGridTick = null;
    },

    ready() {
        const get = (control) => engine.getValue(this.group, control);
        return get("play") === 1 && get("track_loaded") === 1 &&
            get("reverse") === 0 && get("beat_next") >= 0;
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

    followTempo() {
        const bpm = this.disabled || this.group === null || engine.getValue(this.group, "reverse") !== 0
            ? 0
            : engine.getValue(this.group, "bpm");
        engine.setValue("[InternalClock]", "midi_clock_bpm", Number.isFinite(bpm) && bpm > 0 && bpm <= 400 ? bpm : 0);
    },

    onOverride(anchor) {
        this.reset();
        this.disabled = anchor === -2;
        this.manualAnchor = anchor;
        this.autoAnchor = null;
        if (anchor >= 0) {
            this.lastGridTick = -1;
        }
        this.followTempo();
    },

    onMidiPosition(position) {
        if (this.disabled || this.group === null || !Number.isFinite(position)) {
            return;
        }
        if (this.manualAnchor < 0 && this.autoAnchor === null) {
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
        if (previous !== null && tick !== previous + 1) {
            this.reset();
            this.lastGridTick = tick;
            return;
        }
        this.lastGridTick = tick;
        const ticksPerStart = this.manualAnchor >= 0 || this.autoFirstBar ? 96 : 24;
        const isDownbeat = tick >= 0 && tick % ticksPerStart === 0;
        if (!this.running && isDownbeat && (previous !== null || Math.abs(position - anchor - tick / 24) < 1e-8)) {
            this.send(0xFA);
            this.running = true;
        }
        if (this.running) {
            this.send(0xF8);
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

        if (!this.barStart || group === null || this.group === null) {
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
                engine.makeConnection(group, "reverse", onSource(() => {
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
                deck.connection.disconnect();
                this.decks.delete(group);
            }
        }
        for (const group of groups) {
            if (this.decks.has(group)) {
                continue;
            }
            const deck = {playing: engine.getValue(group, "play") === 1, order: 0};
            deck.connection = engine.makeConnection(group, "play", (value) => {
                const playing = value === 1;
                if (this.decks.get(group) !== deck || playing === deck.playing) {
                    return;
                }
                deck.playing = playing;
                if (playing) {
                    deck.order = ++this.startOrder;
                }
                this.selectSource();
            });
            this.decks.set(group, deck);
        }
        this.selectSource();
    },

    init() {
        const offset = Number(engine.getSetting("downbeat_offset"));
        this.downbeatOffset = Number.isInteger(offset) && offset >= 0 && offset <= 3 ? offset : 0;
        this.barStart = engine.getSetting("start_on_bar") !== false;
        this.autoFirstBar = engine.getSetting("auto_first_bar") === true;
        if (this.barStart) {
            this.onOverride(engine.getValue("[InternalClock]", "midi_clock_anchor"));
            this.globalConnections = [
                engine.makeConnection("[InternalClock]", "midi_clock_anchor", (anchor) => this.onOverride(anchor)),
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
        this.globalConnections.forEach((connection) => connection.disconnect());
        this.globalConnections = [];
    },
};
