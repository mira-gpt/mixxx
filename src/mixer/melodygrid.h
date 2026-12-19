#pragma once

#include <QJsonArray>

#include "track/beats.h"

namespace mixxx {
inline QJsonArray melodyGridUs(const BeatsPointer& beats, double duration) {
    QJsonArray grid;
    if (beats && beats->firstBeat().isValid() && beats->getSampleRate().toDouble() > 0) {
        const auto rate = beats->getSampleRate().toDouble();
        auto it = beats->iteratorFrom(beats->firstBeat());
        while (grid.size() < 50000 && (*it).isValid() && (*it).value() < duration * rate) {
            grid.append(qRound64((*it).value() * 1e6 / rate));
            ++it;
        }
    }
    return grid;
}
}
