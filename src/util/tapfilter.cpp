#include "util/tapfilter.h"

#include <QMutexLocker>

#include "moc_tapfilter.cpp"

TapFilter::TapFilter(QObject* pParent, int filterLength, mixxx::Duration maxInterval)
        : QObject(pParent),
          m_mean(MovingInterquartileMean(filterLength)),
          m_maxInterval(maxInterval) {
    m_timer.start();
}

TapFilter::~TapFilter() {
}

void TapFilter::reset() {
    const QMutexLocker locker(&m_mutex);
    m_mean.clear();
    m_timer = PerformanceTimer{};
}

void TapFilter::tap() {
    auto locker = QMutexLocker(&m_mutex);
    if (!m_timer.running()) {
        m_timer.start();
        return;
    }
    mixxx::Duration elapsed = m_timer.restart();
    if (elapsed <= m_maxInterval) {
        double averageLength = m_mean.insert(elapsed.toDoubleMillis());
        int numSamples = m_mean.size();
        locker.unlock();
        emit tapped(averageLength, numSamples);
    } else {
        // Reset the filter
        m_mean.clear();
    }
}
