#pragma once

#include <cmath>
#include <iterator>
#include <QVarLengthArray>

#include "control/controlobject.h"
#include "engine/controls/deckbeatcontrol.h"
#include "track/beats.h"

class DeckBeatCycle {
  public:
    DeckBeatCycle(const QString& group, const mixxx::Beats& beats,
            const mixxx::Beats::ConstIterator& start) {
        if (group.isEmpty() || start == beats.cend() || !beats.firstBeat().isValid()) {
            return;
        }
        const auto* mark = dynamic_cast<const DeckBeatControl*>(
                ControlObject::getControl(ConfigKey(group, "deck_beat_one")));
        if (!mark) {
            return;
        }
        m_indices = mark->indices();
        if (m_indices.isEmpty()) {
            return;
        }
        m_length = static_cast<int>(
                ControlObject::get(ConfigKey("[InternalClock]", "midi_clock_beats")));
        m_index = start - beats.iteratorFrom(beats.firstBeat());
    }

    bool nextIsFirst() {
        if (m_length <= 0) {
            return false;
        }
        const auto index = m_index++;
        return (index - DeckBeatControl::anchor(m_indices, index)) % m_length == 0;
    }

  private:
    int m_length = 0;
    int m_index = 0;
    QList<int> m_indices;
};

struct MidiBeatLine {
    double sample;
    bool first;
};

inline QVarLengthArray<MidiBeatLine, 64> midiBeatLines(const QString& group,
        const mixxx::Beats& beats,
        mixxx::audio::FramePos start,
        mixxx::audio::FramePos end) {
    QVarLengthArray<MidiBeatLine, 64> lines;
    if (group.isEmpty() || !beats.firstBeat().isValid()) {
        return lines;
    }
    const double first = ControlObject::get(ConfigKey(group, "midi_cycle_first"));
    if (!(first >= 1 && first < 128)) {
        return lines;
    }
    const int length = static_cast<int>(
            ControlObject::get(ConfigKey("[InternalClock]", "midi_clock_beats")));
    if (first >= length + 1 || length > 127) {
        return lines;
    }
    auto it = std::prev(beats.iteratorFrom(start));
    const auto index = it - beats.iteratorFrom(beats.firstBeat());
    int phase = ((index % length) + length + 1 - static_cast<int>(first)) % length;
    const double offset = first - std::floor(first);
    while (it != beats.cend() && *it <= end) {
        const double left = it->toEngineSamplePos();
        ++it;
        if (it == beats.cend()) {
            break;
        }
        const double sample = left + offset * (it->toEngineSamplePos() - left);
        if (sample >= start.toEngineSamplePos() && sample <= end.toEngineSamplePos()) {
            lines.append(MidiBeatLine{sample, phase == 0});
        }
        phase = (phase + 1) % length;
    }
    return lines;
}
