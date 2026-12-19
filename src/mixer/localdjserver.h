#pragma once

#include <QJsonObject>
#include <QElapsedTimer>
#include <QHash>
#include <QLocalServer>
#include <QPointer>
#include <QSet>
#include <QVector>

#include "track/beats.h"

class BaseTrackPlayer;
class PlayerManager;
class QLocalSocket;
class QTimer;

class LocalDjServer : public QLocalServer {
  public:
    static void startIfConfigured(PlayerManager* pPlayerManager, QObject* pParent);

  private:
    LocalDjServer(PlayerManager* pPlayerManager, QObject* pParent);
    ~LocalDjServer() override;

    QJsonObject status(bool visual = false, int melodyDeck = 0) const;
    void acceptClients();
    void readCommand(QLocalSocket* pClient);
    QJsonObject setPlayback(const QByteArray& payload);
    QJsonObject setSpeed(const QByteArray& payload);
    QJsonObject pitchRange(const QByteArray& payload);
    QJsonObject setSync(const QByteArray& payload);
    QJsonObject scheduleSeek(const QByteArray& payload);
    QJsonObject scheduleCurve(const QByteArray& payload);
    QJsonObject scheduleChain(const QByteArray& payload);
    void reportDjResults();
    void updateCurves();
    void updateChains();
    void loadTrack(QLocalSocket* pClient, const QByteArray& payload);
    void finishLoad(const QString& error = {});
    void watchDecks();
    void rememberPosition(int index, const QJsonObject& deck);
    void observePosition(int index, double fraction);
    void publishVisual(const QString& event, int index = -1, bool timing = true, QJsonObject fields = {});
    void publish(const QString& event, QJsonObject fields = {});

    QPointer<PlayerManager> m_pPlayerManager;
    QSet<BaseTrackPlayer*> m_decks;
    QSet<QLocalSocket*> m_clients;
    QSet<QLocalSocket*> m_watchers;
    QSet<QLocalSocket*> m_visualWatchers;
    struct PositionSample {
        double fraction;
        qint64 timeMs;
    };
    QHash<int, PositionSample> m_positionSamples;
    QElapsedTimer m_visualClock;
    QPointer<QLocalSocket> m_loadClient;
    QString m_loadPath;
    QTimer* m_pLoadTimeout;
    QTimer* m_pDjTimer;
    QHash<unsigned, QJsonObject> m_pendingDjSeeks;
    int m_tbSocket{-1};
    struct CurvePoint {
        qint64 timeUs;
        double value;
    };
    struct Curve {
        unsigned id;
        int reference;
        int target;
        QString key;
        QString control;
        QByteArray tbPath;
        QVector<CurvePoint> points;
        std::uint64_t referenceGeneration;
        double previousUs;
        qint64 previousMs;
        double lastWritten{0};
        bool started{false};
    };
    QList<Curve> m_curves;
    struct ChainStart {
        unsigned id;
        int instance;
        QByteArray path;
        QByteArray patternLines;
        std::uint64_t referenceGeneration;
        mixxx::BeatsPointer beatgrid;
        double earliestUs;
        double whenUs;
        double previousUs;
        qint64 previousMs;
    };
    QList<ChainStart> m_chains;
    unsigned m_nextDjId{1};
    int m_nextDeck{0};
};
