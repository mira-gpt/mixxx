#include "waveform/renderers/waveformrenderbeat.h"

#include <QPainter>

#include "track/track.h"
#include "util/painterscope.h"
#include "waveform/renderers/midicycle.h"
#include "waveform/renderers/waveformwidgetrenderer.h"
#include "widget/wskincolor.h"

class QPaintEvent;

WaveformRenderBeat::WaveformRenderBeat(WaveformWidgetRenderer* waveformWidgetRenderer)
        : WaveformRendererAbstract(waveformWidgetRenderer) {
    m_beats.resize(128);
}

WaveformRenderBeat::~WaveformRenderBeat() {
}

void WaveformRenderBeat::setup(const QDomNode& node, const SkinContext& context) {
    m_beatColor = QColor(context.selectString(node, "BeatColor"));
    m_beatColor = WSkinColor::getCorrectColor(m_beatColor).toRgb();
}

void WaveformRenderBeat::draw(QPainter* painter, QPaintEvent* /*event*/) {
    TrackPointer pTrackInfo = m_pWaveformRenderer->getTrackInfo();

    if (!pTrackInfo) {
        return;
    }

    mixxx::BeatsPointer trackBeats = pTrackInfo->getBeats();
    if (!trackBeats) {
        return;
    }

    int alpha = m_pWaveformRenderer->getBeatGridAlpha();
    if (alpha == 0) {
        return;
    }
#ifdef MIXXX_USE_QOPENGL
    // Using alpha transparency with drawLines causes a graphical issue when
    // drawing with QPainter on the QOpenGLWindow: instead of individual lines
    // a large rectangle encompassing all beatlines is drawn.
    m_beatColor.setAlphaF(1.f);
#else
    m_beatColor.setAlphaF(alpha/100.0);
#endif

    const double trackSamples = m_pWaveformRenderer->getTrackSamples();
    if (trackSamples <= 0) {
        return;
    }

    const qreal devicePixelRatio = m_pWaveformRenderer->getDevicePixelRatio();

    const double firstDisplayedPosition =
            m_pWaveformRenderer->getFirstDisplayedPosition();
    const double lastDisplayedPosition =
            m_pWaveformRenderer->getLastDisplayedPosition();

    // qDebug() << "trackSamples" << trackSamples
    //          << "firstDisplayedPosition" << firstDisplayedPosition
    //          << "lastDisplayedPosition" << lastDisplayedPosition;

    const auto startPosition = mixxx::audio::FramePos::fromEngineSamplePos(
            firstDisplayedPosition * trackSamples);
    const auto endPosition = mixxx::audio::FramePos::fromEngineSamplePos(
            lastDisplayedPosition * trackSamples);
    auto it = trackBeats->iteratorFrom(startPosition);

    const auto midi = midiBeatLines(
            m_pWaveformRenderer->getGroup(), *trackBeats, startPosition, endPosition);
    if (midi.isEmpty() && (it == trackBeats->cend() || *it > endPosition)) {
        return;
    }

    PainterScope PainterScope(painter);

    painter->setRenderHint(QPainter::Antialiasing);

    QPen beatPen(m_beatColor);
    beatPen.setWidthF(std::max(1.0, scaleFactor()));
    painter->setPen(beatPen);

    const Qt::Orientation orientation = m_pWaveformRenderer->getOrientation();
    const float rendererWidth = m_pWaveformRenderer->getWidth();
    const float rendererHeight = m_pWaveformRenderer->getHeight();

    int beatCount = 0;
    DeckBeatCycle cycle(m_pWaveformRenderer->getGroup(), *trackBeats, it);
    QVarLengthArray<QLineF, 16> localFirst;

    for (; it != trackBeats->cend() && *it <= endPosition; ++it) {
        double beatPosition = it->toEngineSamplePos();
        double xBeatPoint =
                m_pWaveformRenderer->transformSamplePositionInRendererWorld(beatPosition);

        xBeatPoint = qRound(xBeatPoint * devicePixelRatio) / devicePixelRatio;

        // If we don't have enough space, double the size.
        if (beatCount >= m_beats.size()) {
            m_beats.resize(m_beats.size() * 2);
        }

        if (orientation == Qt::Horizontal) {
            m_beats[beatCount].setLine(xBeatPoint, 0.0f, xBeatPoint, rendererHeight);
        } else {
            m_beats[beatCount].setLine(0.0f, xBeatPoint, rendererWidth, xBeatPoint);
        }
        if (cycle.nextIsFirst()) {
            localFirst.append(m_beats[beatCount]);
        } else {
            ++beatCount;
        }
    }

    // Make sure to use constData to prevent detaches!
    painter->drawLines(m_beats.constData(), beatCount);
    QPen deckPen(QColor(20, 60, 170, m_beatColor.alpha()));
    deckPen.setWidthF(3 * beatPen.widthF());
    painter->setPen(deckPen);
    painter->drawLines(localFirst.constData(), localFirst.size());
    QPen firstPen(QColor(255, 45, 55, m_beatColor.alpha()));
    firstPen.setWidthF(3 * beatPen.widthF());
    QPen midiPen(QColor(26, 217, 255, m_beatColor.alpha()));
    midiPen.setWidthF(2 * beatPen.widthF());
    for (const auto& line : midi) {
        const double point =
                m_pWaveformRenderer->transformSamplePositionInRendererWorld(line.sample);
        const double pos = qRound(point * devicePixelRatio) / devicePixelRatio;
        const double top = line.first ? 0.25 : 0.75;
        painter->setPen(line.first ? firstPen : midiPen);
        if (orientation == Qt::Horizontal) {
            painter->drawLine(QLineF(pos, top * rendererHeight, pos, rendererHeight));
        } else {
            painter->drawLine(QLineF(top * rendererWidth, pos, rendererWidth, pos));
        }
    }
}
