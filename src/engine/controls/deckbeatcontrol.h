#pragma once

#include <algorithm>
#include <QMutex>
#include <QMutexLocker>

#include "control/controlobject.h"

class DeckBeatControl final : public ControlObject {
  public:
    explicit DeckBeatControl(const QString& group)
            : ControlObject(ConfigKey(group, "deck_beat_one")) {
        setReadOnly();
        forceSet(-2);
    }

    void setIndices(const QList<int>& indices) {
        QMutexLocker lock(&m_mutex);
        m_indices = indices;
    }

    QList<int> indices() const {
        QMutexLocker lock(&m_mutex);
        return m_indices;
    }

    static int anchor(const QList<int>& indices, int index) {
        if (indices.isEmpty()) {
            return -2;
        }
        const auto next = std::upper_bound(indices.cbegin(), indices.cend(), index);
        return next == indices.cbegin() ? indices.first() : *std::prev(next);
    }

  private:
    mutable QMutex m_mutex;
    QList<int> m_indices;
};
