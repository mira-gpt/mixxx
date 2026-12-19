#include "mixer/localdjserver.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QScopeGuard>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>

#ifdef Q_OS_LINUX
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>
#endif

#include "control/controlobject.h"
#include "control/controlproxy.h"
#include "engine/channels/enginedeck.h"
#include "engine/enginebuffer.h"
#include "mixer/basetrackplayer.h"
#include "mixer/deck.h"
#include "mixer/melodygrid.h"
#include "mixer/playermanager.h"
#include "sources/soundsourceproxy.h"
#include "track/beats.h"
#include "track/track.h"
#include "waveform/visualplayposition.h"

namespace {
constexpr qsizetype kMaxCommandBytes = 8192;
constexpr qsizetype kMaxClients = 8;
constexpr qint64 kMaxPendingBytes = 32 * 1024;
constexpr int kCommandTimeoutMs = 2000;
constexpr int kLoadTimeoutMs = 8000;

#ifdef Q_OS_LINUX
constexpr gid_t kInvalidDjGroup = static_cast<gid_t>(-1);

std::optional<gid_t> djControlGroup() {
    const auto value = qgetenv("DJ_CONTROL_GID");
    if (value.isEmpty()) {
        return std::nullopt;
    }
    bool parsed = false;
    const auto number = value.toULongLong(&parsed);
    if (!parsed || number >= kInvalidDjGroup ||
            std::any_of(value.cbegin(), value.cend(), [](char c) { return c < '0' || c > '9'; })) {
        return kInvalidDjGroup;
    }
    const auto gid = static_cast<gid_t>(number);
    if (gid == ::getegid()) {
        return gid;
    }
    const int count = ::getgroups(0, nullptr);
    if (count > 0) {
        std::vector<gid_t> groups(static_cast<size_t>(count));
        const int found = ::getgroups(count, groups.data());
        if (found >= 0 && std::find(groups.begin(), groups.begin() + found, gid) != groups.begin() + found) {
            return gid;
        }
    }
    return kInvalidDjGroup;
}

bool djControlDirectory(const struct stat& info, std::optional<gid_t> group) {
    return S_ISDIR(info.st_mode) && (group
                    ? *group != kInvalidDjGroup && info.st_gid == *group && (info.st_mode & 02077) == 02070
                    : info.st_uid == ::geteuid() && !(info.st_mode & 077));
}

bool djControlSocket(const struct stat& info, std::optional<gid_t> group) {
    return S_ISSOCK(info.st_mode) && (group
                    ? *group != kInvalidDjGroup && info.st_gid == *group && !(info.st_mode & 017) &&
                            (info.st_mode & 060) == 060
                    : info.st_uid == ::geteuid() && !(info.st_mode & 077));
}

bool prepareDjSocket(const QByteArray& path, std::optional<gid_t> group) {
    sockaddr_un address{};
    if (path.size() >= static_cast<qsizetype>(sizeof(address.sun_path))) {
        return false;
    }
    struct stat original {};
    if (::lstat(path.constData(), &original) != 0) {
        return errno == ENOENT;
    }
    if (original.st_uid != ::geteuid() || !djControlSocket(original, group)) {
        return false;
    }
    const int probe = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (probe < 0) {
        return false;
    }
    const auto closeProbe = qScopeGuard([probe] { ::close(probe); });
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.constData(), path.size() + 1);
    if (::connect(probe, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 ||
            errno != ECONNREFUSED) {
        return false;
    }
    struct stat current {};
    return ::lstat(path.constData(), &current) == 0 &&
            current.st_dev == original.st_dev && current.st_ino == original.st_ino &&
            current.st_uid == ::geteuid() && djControlSocket(current, group) &&
            ::unlink(path.constData()) == 0;
}
#endif

QByteArray tbSocketPath(int instance) {
#ifdef Q_OS_LINUX
    const auto group = djControlGroup();
    const auto directory = qEnvironmentVariable("JC303_PATTERN_DIR");
    const auto path = QDir(directory).filePath(QStringLiteral("instance-%1.timeline.sock").arg(instance));
    const auto bytes = QFile::encodeName(path);
    struct sockaddr_un address {};
    struct stat mode {};
    if (QDir::isAbsolutePath(directory) &&
            ::lstat(QFile::encodeName(directory).constData(), &mode) == 0 &&
            djControlDirectory(mode, group) &&
            bytes.size() < static_cast<qsizetype>(sizeof(address.sun_path)) &&
            ::lstat(bytes.constData(), &mode) == 0 &&
            djControlSocket(mode, group)) {
        return bytes;
    }
#else
    Q_UNUSED(instance);
#endif
    return {};
}

bool sendTbPacket(int fd, const QByteArray& path, const QByteArray& value) {
#ifdef Q_OS_LINUX
    struct sockaddr_un address {};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.constData(), static_cast<size_t>(path.size()) + 1);
    return ::sendto(fd, value.constData(), static_cast<size_t>(value.size()), MSG_DONTWAIT,
                   reinterpret_cast<const struct sockaddr*>(&address), sizeof(address)) == value.size();
#else
    Q_UNUSED(fd);
    Q_UNUSED(path);
    Q_UNUSED(value);
    return false;
#endif
}

bool sendTbValue(int fd, const QByteArray& path, char control, double level) {
    const QByteArray value = QByteArray(1, control) +
            QByteArray::number(static_cast<int>(std::lround(control == 't' ? level : level * 1e6)));
    return sendTbPacket(fd, path, value);
}

char tbCurveControl(const QString& name) {
    if (name == QStringLiteral("tb_distortion")) {
        return 'd';
    }
    if (name == QStringLiteral("tb_speed")) {
        return 't';
    }
    if (name == QStringLiteral("tb_cutoff")) {
        return 'c';
    }
    if (name == QStringLiteral("tb_resonance")) {
        return 'r';
    }
    if (name == QStringLiteral("tb_env")) {
        return 'e';
    }
    if (name == QStringLiteral("tb_decay")) {
        return 'y';
    }
    return 0;
}

QString curveControl(const QString& name) {
    if (name == QStringLiteral("volume")) {
        return QStringLiteral("volume");
    }
    if (name == QStringLiteral("bass")) {
        return QStringLiteral("filterLow");
    }
    if (name == QStringLiteral("mid")) {
        return QStringLiteral("filterMid");
    }
    if (name == QStringLiteral("treble")) {
        return QStringLiteral("filterHigh");
    }
    return {};
}

double deckPositionUs(int index, const TrackPointer& track) {
    const auto group = PlayerManager::groupForDeck(index);
    return VisualPlayPosition::getVisualPlayPosition(group)->getEnginePlayPos() *
            track->getDuration() * 1e6;
}

std::optional<double> nextBarUs(const mixxx::BeatsPointer& beats, double earliest, double duration) {
    if (!beats || !std::isfinite(earliest) || !std::isfinite(duration) || earliest >= duration) {
        return std::nullopt;
    }
    const double rate = beats->getSampleRate().toDouble();
    const auto firstBeat = beats->firstBeat();
    if (!(rate > 0) || !firstBeat.isValid()) {
        return std::nullopt;
    }
    const auto first = beats->iteratorFrom(firstBeat);
    auto next = beats->iteratorFrom(mixxx::audio::FramePos(earliest * rate / 1e6));
    if (!(*next).isValid() || *next < *first) {
        return std::nullopt;
    }
    const auto phase = (next - first) % 4;
    next += (4 - phase) % 4;
    const double when = (*next).value() * 1e6 / rate;
    return std::isfinite(when) && when < duration && when + 0.01 >= earliest
            ? std::optional<double>(when)
            : std::nullopt;
}

void reply(QLocalSocket* pSocket, const QJsonObject& response) {
    pSocket->write(QJsonDocument(response).toJson(QJsonDocument::Compact) + '\n');
}

QJsonObject errorResponse(const QString& error) {
    return {{QStringLiteral("v"), 1},
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"), error}};
}

void replyError(QLocalSocket* pSocket, const QString& error) {
    reply(pSocket, errorResponse(error));
}
} // namespace

void LocalDjServer::startIfConfigured(PlayerManager* pPlayerManager, QObject* pParent) {
#ifdef Q_OS_LINUX
    const auto path = qEnvironmentVariable("MIXXX_LOCAL_SOCKET");
    if (path.isEmpty()) {
        return;
    }
    const auto parent = QFile::encodeName(QFileInfo(path).absolutePath());
    const auto socketPath = QFile::encodeName(path);
    const auto group = djControlGroup();
    struct stat mode {};
    if (!QDir::isAbsolutePath(path) ||
            ::lstat(parent.constData(), &mode) != 0 || !djControlDirectory(mode, group)) {
        qWarning() << "Mixxx local socket needs an owner-only directory or a private 2770 directory for DJ_CONTROL_GID.";
        return;
    }
    const int directory = ::open(parent.constData(), O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directory < 0) {
        qWarning() << "Cannot open Mixxx local socket directory.";
        return;
    }
    const auto closeDirectory = qScopeGuard([directory] { ::close(directory); });
    if (::flock(directory, LOCK_EX | LOCK_NB) != 0 ||
            !prepareDjSocket(socketPath, group)) {
        qWarning() << "Mixxx local socket is busy or unsafe to replace.";
        return;
    }
    auto* pServer = new LocalDjServer(pPlayerManager, pParent);
    if (group) {
        pServer->setSocketOptions(QLocalServer::UserAccessOption | QLocalServer::GroupAccessOption);
    }
    if (!pServer->listen(path)) {
        qWarning() << "Could not start Mixxx local socket:" << pServer->errorString();
        delete pServer;
    } else if (group && (::lstat(socketPath.constData(), &mode) != 0 ||
                                !S_ISSOCK(mode.st_mode) || mode.st_uid != ::geteuid() ||
                                (mode.st_gid != *group && ::chown(socketPath.constData(), -1, *group) != 0) ||
                                ::chmod(socketPath.constData(), 0660) != 0)) {
        qWarning() << "Could not restrict the Mixxx socket to DJ_CONTROL_GID.";
        delete pServer;
    }
#else
    Q_UNUSED(pPlayerManager);
    Q_UNUSED(pParent);
#endif
}

LocalDjServer::LocalDjServer(PlayerManager* pPlayerManager, QObject* pParent)
        : QLocalServer(pParent),
          m_pPlayerManager(pPlayerManager),
          m_pLoadTimeout(new QTimer(this)),
          m_pDjTimer(new QTimer(this)) {
    m_visualClock.start();
    m_pDjTimer->setInterval(15);
    connect(m_pDjTimer, &QTimer::timeout, this, &LocalDjServer::reportDjResults);
    m_pLoadTimeout->setSingleShot(true);
    connect(m_pLoadTimeout, &QTimer::timeout, this, [this] {
        finishLoad(QStringLiteral("load_failed"));
    });
    setSocketOptions(QLocalServer::UserAccessOption);
    setMaxPendingConnections(kMaxClients);
    connect(this, &QLocalServer::newConnection, this, &LocalDjServer::acceptClients);
    connect(pPlayerManager,
            &PlayerManagerInterface::numberOfDecksChanged,
            this,
            [this] {
                watchDecks();
                publish(QStringLiteral("decks_changed"));
                publishVisual(QStringLiteral("decks_changed"));
            });
    connect(pPlayerManager,
            &PlayerManager::trackAnalyzerProgress,
            this,
            [this](TrackId trackId, AnalyzerProgress progress) {
                if (progress == kAnalyzerProgressDone) {
                    publish(QStringLiteral("analysis_finished"),
                            {{QStringLiteral("track_id"), trackId.toString()}});
                }
            });
    auto* pCrossfader = new ControlProxy(ConfigKey(QStringLiteral("[Master]"), "crossfader"), this);
    pCrossfader->connectValueChanged(this,
            [this](double) { publishVisual(QStringLiteral("mix_changed"), -1, false); },
            Qt::QueuedConnection);
    watchDecks();
}

LocalDjServer::~LocalDjServer() {
#ifdef Q_OS_LINUX
    if (m_tbSocket >= 0) {
        ::close(m_tbSocket);
    }
#endif
    for (auto* pClient : m_clients) {
        pClient->disconnect(this);
    }
}

void LocalDjServer::watchDecks() {
    for (int index = 0; index < m_pPlayerManager->numberOfDecks(); ++index) {
        auto* pDeck = m_pPlayerManager->getDeckBase(index);
        if (!pDeck || m_decks.contains(pDeck)) {
            continue;
        }
        m_decks.insert(pDeck);
        const auto group = PlayerManager::groupForDeck(index);
        auto* pPlay = new ControlProxy(ConfigKey(group, "play"), pDeck);
        pPlay->connectValueChanged(this,
                [this, index](double) {
                    publish(QStringLiteral("play_changed"), {{QStringLiteral("deck"), index + 1}});
                    publishVisual(QStringLiteral("play_changed"), index);
                },
                Qt::QueuedConnection);
        auto* pRate = new ControlProxy(ConfigKey(group, "rate_ratio"), pDeck);
        pRate->connectValueChanged(this,
                [this, index](double) { publishVisual(QStringLiteral("rate_changed"), index); },
                Qt::QueuedConnection);
        auto* pSync = new ControlProxy(ConfigKey(group, "sync_enabled"), pDeck);
        pSync->connectValueChanged(this,
                [this, index](double) {
                    publish(QStringLiteral("sync_changed"), {{QStringLiteral("deck"), index + 1}});
                    publishVisual(QStringLiteral("sync_changed"), index, false);
                },
                Qt::QueuedConnection);
        auto* pPosition = new ControlProxy(ConfigKey(group, "playposition"), pDeck);
        pPosition->connectValueChanged(this,
                [this, index](double fraction) { observePosition(index, fraction); },
                Qt::QueuedConnection);
        for (const auto* key : {"volume", "orientation"}) {
            auto* pMixControl = new ControlProxy(ConfigKey(group, key), pDeck);
            pMixControl->connectValueChanged(this,
                    [this, index](double) { publishVisual(QStringLiteral("mix_changed"), index, false); },
                    Qt::QueuedConnection);
        }
        connect(pDeck, &QObject::destroyed, this, [this, pDeck, index] {
            m_decks.remove(pDeck);
            m_positionSamples.remove(index);
        });
        connect(pDeck, &BaseTrackPlayer::newTrackLoaded, this, [this, index](TrackPointer track) {
            if (!m_loadPath.isEmpty() && index == m_nextDeck && track &&
                    QFileInfo(track->getLocation()).canonicalFilePath() == m_loadPath) {
                finishLoad();
            }
            publish(QStringLiteral("track_loaded"), {{QStringLiteral("deck"), index + 1}});
            publishVisual(QStringLiteral("track_loaded"), index);
        });
        connect(pDeck, &BaseTrackPlayer::playerEmpty, this, [this, index] {
            if (!m_loadPath.isEmpty() && index == m_nextDeck) {
                finishLoad(QStringLiteral("load_failed"));
            }
            publish(QStringLiteral("deck_empty"), {{QStringLiteral("deck"), index + 1}});
            publishVisual(QStringLiteral("deck_empty"), index);
        });
    }
}

QJsonObject LocalDjServer::status(bool visual, int melodyDeck) const {
    QJsonArray decks;
    if (m_pPlayerManager) {
        for (int index = 0; index < m_pPlayerManager->numberOfDecks(); ++index) {
            if (melodyDeck && index + 1 != melodyDeck) {
                continue;
            }
            const auto group = PlayerManager::groupForDeck(index);
            const auto* pDeck = m_pPlayerManager->getDeckBase(index);
            const auto pTrack = pDeck ? pDeck->getLoadedTrack() : TrackPointer{};
            QJsonObject deck{
                    {QStringLiteral("deck"), index + 1},
                    {QStringLiteral("loaded"), bool(pTrack)},
                    {QStringLiteral("playing"), ControlObject::toBool(ConfigKey(group, "play"))},
                    {QStringLiteral("beatgrid"), pTrack && bool(pTrack->getBeats())},
                    {QStringLiteral("rate"), ControlObject::get(ConfigKey(group, "rate_ratio"))},
                    {QStringLiteral("sync"), ControlObject::toBool(ConfigKey(group, "sync_enabled"))},
            };
            deck.insert(QStringLiteral("levels"),
                    QJsonObject{{QStringLiteral("volume"), ControlObject::get(ConfigKey(group, "volume"))},
                            {QStringLiteral("bass"), ControlObject::get(ConfigKey(group, "filterLow"))},
                            {QStringLiteral("mid"), ControlObject::get(ConfigKey(group, "filterMid"))},
                            {QStringLiteral("treble"), ControlObject::get(ConfigKey(group, "filterHigh"))}});
            if (ControlObject::toBool(ConfigKey(group, "live_source"))) {
                deck.insert(QStringLiteral("live_source"), true);
                const double phase = ControlObject::get(ConfigKey(group, "live_beat_phase"));
                if (phase >= 0. && phase < 1.) {
                    deck.insert(QStringLiteral("live_beat_phase"), phase);
                }
                const double bpm = ControlObject::get(ConfigKey(group, "live_bpm"));
                if (bpm > 0.) {
                    deck.insert(QStringLiteral("bpm"), bpm);
                }
            }
            if (pTrack) {
                if (const auto id = pTrack->getId(); id.isValid()) {
                    deck.insert(QStringLiteral("track_id"), id.toString());
                }
                deck.insert(QStringLiteral("artist"), pTrack->getArtist().left(160));
                deck.insert(QStringLiteral("title"), pTrack->getTitle().left(160));
                const double bpm = ControlObject::get(ConfigKey(group, "bpm"));
                if (std::isfinite(bpm) && bpm > 0) {
                    deck.insert(QStringLiteral("bpm"), bpm);
                }
                const double trackBpm = pTrack->getBpm();
                if (std::isfinite(trackBpm) && trackBpm > 0) {
                    deck.insert(QStringLiteral("track_bpm"), trackBpm);
                }
                const double fraction = ControlObject::get(ConfigKey(group, "playposition"));
                const double duration = pTrack->getDuration();
                if (std::isfinite(fraction) && std::isfinite(duration) && duration > 0) {
                    deck.insert(QStringLiteral("position_us"),
                            std::round(std::clamp(fraction, 0.0, 1.0) * duration * 1e6));
                }
                if (visual) {
                    deck.insert(QStringLiteral("path"), pTrack->getLocation());
                    if (melodyDeck) {
                        const auto grid = mixxx::melodyGridUs(pTrack->getBeats(), duration);
                        if (!grid.isEmpty()) {
                            deck.insert(QStringLiteral("bar_grid"),
                                    QJsonObject{{QStringLiteral("beat_timestamps_us"), grid}});
                        }
                    }
                    if (std::isfinite(duration) && duration > 0) {
                        deck.insert(QStringLiteral("duration_us"), std::round(duration * 1e6));
                    }
                    deck.insert(QStringLiteral("volume"), ControlObject::get(ConfigKey(group, "volume")));
                    deck.insert(QStringLiteral("orientation"), ControlObject::get(ConfigKey(group, "orientation")));
                }
            }
            decks.append(deck);
        }
    }
    QJsonObject result{{QStringLiteral("v"), 1}, {QStringLiteral("ok"), true}, {QStringLiteral("decks"), decks}};
    if (visual) {
        result.insert(QStringLiteral("crossfader"),
                ControlObject::get(ConfigKey(QStringLiteral("[Master]"), "crossfader")));
    }
    return result;
}

void LocalDjServer::acceptClients() {
    while (auto* pClient = nextPendingConnection()) {
        if (m_clients.size() == kMaxClients) {
            pClient->abort();
            pClient->deleteLater();
            continue;
        }
        m_clients.insert(pClient);
        pClient->setReadBufferSize(kMaxCommandBytes);
        connect(pClient, &QLocalSocket::disconnected, this, [this, pClient] {
            m_clients.remove(pClient);
            m_watchers.remove(pClient);
            m_visualWatchers.remove(pClient);
            pClient->deleteLater();
        });
        connect(pClient, &QLocalSocket::readyRead, this, [this, pClient] {
            readCommand(pClient);
        });
        QTimer::singleShot(kCommandTimeoutMs, this, [this, client = QPointer<QLocalSocket>(pClient)] {
            if (client && !m_watchers.contains(client.data()) &&
                    !m_visualWatchers.contains(client.data()) && client != m_loadClient) {
                client->abort();
            }
        });
        readCommand(pClient);
    }
}

void LocalDjServer::readCommand(QLocalSocket* pClient) {
    if (m_watchers.contains(pClient) || m_visualWatchers.contains(pClient)) {
        if (pClient->bytesAvailable() > 0) {
            pClient->abort();
        }
        return;
    }
    if (!pClient->canReadLine()) {
        if (pClient->bytesAvailable() >= kMaxCommandBytes) {
            pClient->abort();
        }
        return;
    }
    const auto command = pClient->readLine(kMaxCommandBytes + 1).trimmed();
    if (pClient == m_loadClient) {
        pClient->abort();
        return;
    }
    if (command == "watch" && pClient->bytesAvailable() == 0) {
        m_watchers.insert(pClient);
        auto initial = status();
        initial.insert(QStringLiteral("event"), QStringLiteral("snapshot"));
        reply(pClient, initial);
        return;
    }
    if (command == "watch_visuals" && pClient->bytesAvailable() == 0) {
        auto initial = status(true);
        if (m_visualWatchers.isEmpty()) {
            m_positionSamples.clear();
            const auto decks = initial.value(QStringLiteral("decks")).toArray();
            for (const auto& value : decks) {
                const auto deck = value.toObject();
                rememberPosition(deck.value(QStringLiteral("deck")).toInt() - 1, deck);
            }
        }
        m_visualWatchers.insert(pClient);
        initial.insert(QStringLiteral("event"), QStringLiteral("snapshot"));
        reply(pClient, initial);
        return;
    }
    if (command == "status") {
        reply(pClient, status());
    } else if (command.startsWith("melody ") && command.size() == 8 &&
            command.at(7) >= '1' && command.at(7) <= '4' && !pClient->bytesAvailable()) {
        reply(pClient, status(true, command.at(7) - '0'));
    } else if (command == "ping") {
        reply(pClient, {{QStringLiteral("v"), 1}, {QStringLiteral("ok"), true}});
    } else if (command.startsWith("play ") && pClient->bytesAvailable() == 0) {
        reply(pClient, setPlayback(command.mid(5)));
    } else if (command.startsWith("speed ") && pClient->bytesAvailable() == 0) {
        reply(pClient, setSpeed(command.mid(6)));
    } else if (command.startsWith("range ") && pClient->bytesAvailable() == 0) {
        reply(pClient, pitchRange(command.mid(6)));
    } else if (command.startsWith("sync ") && pClient->bytesAvailable() == 0) {
        reply(pClient, setSync(command.mid(5)));
    } else if (command.startsWith("seek ") && pClient->bytesAvailable() == 0) {
        reply(pClient, scheduleSeek(command.mid(5)));
    } else if (command.startsWith("curve ") && pClient->bytesAvailable() == 0) {
        reply(pClient, scheduleCurve(command.mid(6)));
    } else if (command.startsWith("chain ") && pClient->bytesAvailable() == 0) {
        reply(pClient, scheduleChain(command.mid(6)));
    } else if (command.startsWith("load ") && pClient->bytesAvailable() == 0) {
        loadTrack(pClient, command.mid(5));
        return;
    } else {
        replyError(pClient, QStringLiteral("unknown command"));
    }
    pClient->disconnectFromServer();
}

void LocalDjServer::rememberPosition(int index, const QJsonObject& deck) {
    const double positionUs = deck.value(QStringLiteral("position_us")).toDouble(-1.);
    const double durationUs = deck.value(QStringLiteral("duration_us")).toDouble(0.);
    if (std::isfinite(positionUs) && positionUs >= 0. &&
            std::isfinite(durationUs) && durationUs > 0.) {
        m_positionSamples.insert(index, {positionUs / durationUs, m_visualClock.elapsed()});
    } else {
        m_positionSamples.remove(index);
    }
}

void LocalDjServer::observePosition(int index, double fraction) {
    if (m_visualWatchers.isEmpty() || !m_pPlayerManager || !std::isfinite(fraction)) {
        return;
    }
    const auto* pDeck = m_pPlayerManager->getDeckBase(index);
    const auto track = pDeck ? pDeck->getLoadedTrack() : TrackPointer{};
    if (!track || track->getDuration() <= 0) {
        m_positionSamples.remove(index);
        return;
    }
    const auto now = m_visualClock.elapsed();
    const auto last = m_positionSamples.constFind(index);
    if (last != m_positionSamples.cend()) {
        const auto group = PlayerManager::groupForDeck(index);
        const bool playing = ControlObject::toBool(ConfigKey(group, "play"));
        const double rate = playing ? ControlObject::get(ConfigKey(group, "rate_ratio")) : 0.;
        const double advance = (fraction - last->fraction) * track->getDuration();
        const double expected = rate * (now - last->timeMs) / 1000.;
        if ((playing && std::abs(advance - expected) > .12) ||
                (!playing && std::abs(advance) > .0005)) {
            publishVisual(QStringLiteral("position_changed"), index);
        }
    }
    m_positionSamples.insert(index, {fraction, now});
}

void LocalDjServer::publishVisual(const QString& event, int index, bool timing, QJsonObject fields) {
    if (m_visualWatchers.isEmpty()) {
        return;
    }
    auto snapshot = status(true);
    snapshot.insert(QStringLiteral("event"), event);
    for (auto iter = fields.constBegin(); iter != fields.constEnd(); ++iter) {
        snapshot.insert(iter.key(), iter.value());
    }
    if (index >= 0) {
        snapshot.insert(QStringLiteral("deck"), index + 1);
    }
    QJsonArray filtered;
    const auto decks = snapshot.value(QStringLiteral("decks")).toArray();
    for (const auto& value : decks) {
        auto deck = value.toObject();
        const int deckIndex = deck.value(QStringLiteral("deck")).toInt() - 1;
        if (!timing || (index >= 0 && deckIndex != index)) {
            deck.remove(QStringLiteral("position_us"));
        } else if (index >= 0) {
            rememberPosition(deckIndex, deck);
        }
        filtered.append(deck);
    }
    snapshot.insert(QStringLiteral("decks"), filtered);
    const auto clients = m_visualWatchers;
    for (auto* pClient : clients) {
        if (pClient->bytesToWrite() > kMaxPendingBytes) {
            pClient->abort();
        } else {
            reply(pClient, snapshot);
        }
    }
}

QJsonObject LocalDjServer::setSync(const QByteArray& payload) {
    const auto request = QJsonDocument::fromJson(payload).object();
    const int deck = request.value(QStringLiteral("deck")).toInt();
    const auto enabled = request.value(QStringLiteral("enabled"));
    if (deck < 1 || deck > 4 || !enabled.isBool()) {
        return errorResponse(QStringLiteral("invalid_sync"));
    }
    if (!m_pPlayerManager || deck > m_pPlayerManager->numberOfDecks() ||
            !m_pPlayerManager->getDeckBase(deck - 1)) {
        return errorResponse(QStringLiteral("deck_unavailable"));
    }
    const auto group = PlayerManager::groupForDeck(deck - 1);
    if (enabled.toBool() && ControlObject::toBool(ConfigKey(group, "passthrough"))) {
        return errorResponse(QStringLiteral("sync_passthrough"));
    }
    const ConfigKey key(group, "sync_enabled");
    ControlObject::set(key, enabled.toBool() ? 1. : 0.);
    return {{QStringLiteral("v"), 1}, {QStringLiteral("ok"), true},
            {QStringLiteral("deck"), deck},
            {QStringLiteral("confirmed"), ControlObject::toBool(key) == enabled.toBool()}};
}

QJsonObject LocalDjServer::pitchRange(const QByteArray& payload) {
    const auto request = QJsonDocument::fromJson(payload).object();
    const int deck = request.value(QStringLiteral("deck")).toInt();
    const auto percent = request.value(QStringLiteral("percent"));
    if (deck < 1 || deck > 4 || (!percent.isUndefined() &&
            (percent.toInt() < 1 || percent.toInt() > 100))) {
        return errorResponse(QStringLiteral("invalid_range"));
    }
    if (!m_pPlayerManager || deck > m_pPlayerManager->numberOfDecks() ||
            !m_pPlayerManager->getDeckBase(deck - 1)) {
        return errorResponse(QStringLiteral("deck_unavailable"));
    }
    const auto group = PlayerManager::groupForDeck(deck - 1);
    const ConfigKey key(group, "rateRange");
    if (!percent.isUndefined()) {
        if (ControlObject::toBool(ConfigKey(group, "passthrough")) ||
                ControlObject::toBool(ConfigKey(group, "live_source"))) {
            return errorResponse(QStringLiteral("range_passthrough"));
        }
        const double range = percent.toInt() / 100.;
        const double rate = ControlObject::get(ConfigKey(group, "rate_ratio"));
        // RateControl repositions the slider. Never force it past an endpoint.
        if (!std::isfinite(rate) || std::abs(rate - 1.) > range + 1e-9) {
            return errorResponse(QStringLiteral("range_too_small"));
        }
        ControlObject::set(key, range);
    }
    return {{QStringLiteral("v"), 1}, {QStringLiteral("ok"), true},
            {QStringLiteral("deck"), deck},
            {QStringLiteral("percent"), ControlObject::get(key) * 100.}};
}

QJsonObject LocalDjServer::setSpeed(const QByteArray& payload) {
    const auto request = QJsonDocument::fromJson(payload).object();
    const int deck = request.value(QStringLiteral("deck")).toInt();
    const double bpm = request.value(QStringLiteral("bpm")).toDouble();
    const auto pitch = request.value(QStringLiteral("pitch"));
    if (deck < 1 || deck > 4 || !(bpm > 0 && bpm <= 10000) || !pitch.isBool()) {
        return errorResponse(QStringLiteral("invalid_speed"));
    }
    if (!m_pPlayerManager || deck > m_pPlayerManager->numberOfDecks()) {
        return errorResponse(QStringLiteral("deck_unavailable"));
    }
    const auto* pDeck = m_pPlayerManager->getDeckBase(deck - 1);
    const auto track = pDeck ? pDeck->getLoadedTrack() : TrackPointer{};
    const auto group = PlayerManager::groupForDeck(deck - 1);
    if (ControlObject::toBool(ConfigKey(group, "passthrough")) ||
            ControlObject::toBool(ConfigKey(group, "live_source"))) {
        return errorResponse(QStringLiteral("speed_passthrough"));
    }
    if (!track || !ControlObject::toBool(ConfigKey(group, "track_loaded"))) {
        return errorResponse(QStringLiteral("deck_not_ready"));
    }
    if (ControlObject::toBool(ConfigKey(group, "sync_mode"))) {
        return errorResponse(QStringLiteral("speed_synced"));
    }
    double localBpm = ControlObject::get(ConfigKey(group, "local_bpm"));
    if (!std::isfinite(localBpm) || localBpm <= 0.) {
        localBpm = track->getBpm();
    }
    if (!std::isfinite(localBpm) || localBpm <= 0.) {
        return errorResponse(QStringLiteral("bpm_unknown"));
    }
    const double ratio = bpm / localBpm;
    const double range = ControlObject::get(ConfigKey(group, "rateRange"));
    if (!std::isfinite(ratio) || !(range > 0.) || std::abs(ratio - 1.) > range + 1e-9) {
        return errorResponse(QStringLiteral("speed_out_of_range"));
    }

    const ConfigKey keyLock(group, "keylock");
    const ConfigKey rate(group, "rate_ratio");
    ControlObject::set(keyLock, pitch.toBool() ? 0. : 1.);
    ControlObject::set(rate, ratio);
    const double actualRatio = ControlObject::get(rate);
    return {{QStringLiteral("v"), 1}, {QStringLiteral("ok"), true},
            {QStringLiteral("deck"), deck},
            {QStringLiteral("bpm"), localBpm * actualRatio},
            {QStringLiteral("rate"), actualRatio},
            {QStringLiteral("keylock"), ControlObject::toBool(keyLock)}};
}

QJsonObject LocalDjServer::scheduleSeek(const QByteArray& payload) {
    const auto request = QJsonDocument::fromJson(payload).object();
    const int reference = request.value(QStringLiteral("ref_deck")).toInt();
    const int target = request.value(QStringLiteral("deck")).toInt();
    const auto when = request.value(QStringLiteral("ref_us")).toInteger(-1);
    const auto position = request.value(QStringLiteral("target_us")).toInteger(-1);
    if (reference != 1 || target < 2 || target > 4 || when < 0 || position < 0) {
        return errorResponse(QStringLiteral("invalid_seek"));
    }
    if (!m_pPlayerManager || target > m_pPlayerManager->numberOfDecks()) {
        return errorResponse(QStringLiteral("deck_unavailable"));
    }
    auto* pReference = m_pPlayerManager->getDeck(reference - 1);
    auto* pTarget = m_pPlayerManager->getDeck(target - 1);
    if (!pReference || !pTarget) {
        return errorResponse(QStringLiteral("deck_unavailable"));
    }
    const auto referenceTrack = pReference->getLoadedTrack();
    const auto targetTrack = pTarget->getLoadedTrack();
    if (!referenceTrack || !targetTrack) {
        return errorResponse(QStringLiteral("deck_not_ready"));
    }
    if (ControlObject::toBool(ConfigKey(PlayerManager::groupForDeck(target - 1), "play"))) {
        return errorResponse(QStringLiteral("deck_playing"));
    }
    if (when >= referenceTrack->getDuration() * 1e6 || position >= targetTrack->getDuration() * 1e6) {
        return errorResponse(QStringLiteral("invalid_seek"));
    }
    auto* from = pReference->getEngineDeck();
    auto* to = pTarget->getEngineDeck();
    const unsigned id = m_nextDjId++;
    if (m_pendingDjSeeks.size() >= 16 || !m_pPlayerManager->queueDjSeek({
            from, to, from->getEngineBuffer()->djTrackGeneration(),
            to->getEngineBuffer()->djTrackGeneration(), when, position, id})) {
        return errorResponse(QStringLiteral("queue_full"));
    }
    m_pendingDjSeeks.insert(id, request);
    m_pDjTimer->start();
    return {{QStringLiteral("v"), 1}, {QStringLiteral("ok"), true},
            {QStringLiteral("id"), static_cast<qint64>(id)}};
}

void LocalDjServer::reportDjResults() {
    djtransport::Result result{};
    while (m_pPlayerManager && m_pPlayerManager->nextDjResult(&result)) {
        auto fields = m_pendingDjSeeks.take(result.id);
        const int index = fields.take(QStringLiteral("deck")).toInt() - 1;
        fields.insert(QStringLiteral("id"), static_cast<qint64>(result.id));
        if (result.started) {
            fields.insert(QStringLiteral("offset_frames"), result.offset);
        }
        publishVisual(result.started ? QStringLiteral("seek_started") : QStringLiteral("seek_cancelled"),
                index, result.started, fields);
    }
    updateCurves();
    updateChains();
    if (m_pendingDjSeeks.isEmpty() && m_curves.isEmpty() && m_chains.isEmpty()) {
        m_pDjTimer->stop();
    }
}

QJsonObject LocalDjServer::scheduleChain(const QByteArray& payload) {
    const auto request = QJsonDocument::fromJson(payload).object();
    const int instance = request.value(QStringLiteral("instance")).toInt();
    const auto delay = request.value(QStringLiteral("delay_us")).toInteger(-1);
    const auto patterns = request.value(QStringLiteral("patterns")).toArray();
    if (instance < 1 || instance > 16 || delay < 0 || delay >= 360000000000 ||
            patterns.isEmpty() || patterns.size() > 16) {
        return errorResponse(QStringLiteral("invalid_chain"));
    }

    QByteArray lines;
    for (const auto& pattern : patterns) {
        const auto text = pattern.toString();
        if (text.isEmpty() || text.size() > 256 ||
                std::any_of(text.begin(), text.end(), [](QChar ch) {
                    return !QStringLiteral("XYABCDEFG#0123456789~!/- \t").contains(ch);
                })) {
            return errorResponse(QStringLiteral("invalid_chain"));
        }
        lines += '\n';
        lines += text.toLatin1();
    }

    const auto* ref = m_pPlayerManager ? m_pPlayerManager->getDeck(0) : nullptr;
    const auto track = ref ? ref->getLoadedTrack() : TrackPointer{};
    if (!track) {
        return errorResponse(QStringLiteral("deck_not_ready"));
    }
    const auto beats = track->getBeats();
    const double position = deckPositionUs(0, track);
    const double earliest = std::max(0., position) + delay;
    const auto when = nextBarUs(beats, earliest, track->getDuration() * 1e6);
    if (!std::isfinite(position) || !when) {
        return errorResponse(QStringLiteral("tb_chain_grid"));
    }

    const auto path = tbSocketPath(instance);
#ifdef Q_OS_LINUX
    if (!path.isEmpty() && m_tbSocket < 0) {
        m_tbSocket = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    }
#endif
    if (path.isEmpty() || m_tbSocket < 0) {
        return errorResponse(QStringLiteral("tb_unavailable"));
    }
    const auto old = std::find_if(m_chains.begin(), m_chains.end(),
            [instance](const auto& chain) { return chain.instance == instance; });
    if (old != m_chains.end()) {
        publishVisual(QStringLiteral("chain_cancelled"), 0, false,
                {{QStringLiteral("id"), static_cast<qint64>(old->id)},
                 {QStringLiteral("instance"), instance}});
        m_chains.erase(old);
    }
    const unsigned id = m_nextDjId++;
    m_chains.append({id, instance, path, std::move(lines),
            ref->getEngineDeck()->getEngineBuffer()->djTrackGeneration(),
            beats, earliest, *when, position, m_visualClock.elapsed()});
    m_pDjTimer->start();
    return {{QStringLiteral("v"), 1}, {QStringLiteral("ok"), true},
            {QStringLiteral("id"), static_cast<qint64>(id)},
            {QStringLiteral("ref_us"), static_cast<qint64>(std::llround(*when))}};
}

void LocalDjServer::updateChains() {
    if (m_chains.isEmpty()) {
        return;
    }
    const auto* ref = m_pPlayerManager ? m_pPlayerManager->getDeck(0) : nullptr;
    const auto track = ref ? ref->getLoadedTrack() : TrackPointer{};
    const auto group = PlayerManager::groupForDeck(0);
    const bool playing = track && ControlObject::toBool(ConfigKey(group, "play"));
    const double position = track ? deckPositionUs(0, track) : 0.;
    const double rate = std::abs(ControlObject::get(ConfigKey(group, "rate_ratio")));
    const auto now = m_visualClock.elapsed();
    for (auto iter = m_chains.begin(); iter != m_chains.end();) {
        auto& chain = *iter;
        const double elapsedUs = (now - chain.previousMs) * 1000.;
        const bool jumped = position - chain.previousUs > elapsedUs * rate + 120000. ||
                position + 3000. < chain.previousUs;
        chain.previousUs = position;
        chain.previousMs = now;
        bool cancelled = !track || !std::isfinite(position) ||
                ref->getEngineDeck()->getEngineBuffer()->djTrackGeneration() != chain.referenceGeneration ||
                jumped;
        if (!cancelled) {
            const auto beats = track->getBeats();
            if (beats != chain.beatgrid) {
                const auto when = nextBarUs(
                        beats, std::max(chain.earliestUs, position), track->getDuration() * 1e6);
                if (when) {
                    chain.beatgrid = beats;
                    chain.whenUs = *when;
                } else {
                    cancelled = true;
                }
            }
        }
        if (!cancelled && (!playing || position < chain.whenUs)) {
            ++iter;
            continue;
        }
        const double bpm = ControlObject::get(ConfigKey(group, "bpm"));
        bool delivered = false;
        if (!cancelled && bpm >= 20. && bpm <= 300.) {
            const QByteArray packet = "s" + QByteArray::number(std::lround(bpm * 1000.)) + chain.patternLines;
            delivered = sendTbPacket(m_tbSocket, chain.path, packet);
        }
        publishVisual(delivered ? QStringLiteral("chain_started") : QStringLiteral("chain_cancelled"), 0, false,
                {{QStringLiteral("id"), static_cast<qint64>(chain.id)},
                 {QStringLiteral("instance"), chain.instance},
                 {QStringLiteral("ref_us"), static_cast<qint64>(std::llround(chain.whenUs))}});
        iter = m_chains.erase(iter);
    }
}

QJsonObject LocalDjServer::scheduleCurve(const QByteArray& payload) {
    const auto request = QJsonDocument::fromJson(payload).object();
    const int reference = request.value(QStringLiteral("ref_deck")).toInt();
    const int target = request.value(QStringLiteral("deck")).toInt();
    const auto name = request.value(QStringLiteral("control")).toString();
    const char tbControl = tbCurveControl(name);
    const bool tempo = tbControl == 't';
    const bool external = tbControl != 0;
    const auto key = external ? name : curveControl(name);
    const auto points = request.value(QStringLiteral("points")).toArray();
    if (reference < 1 || reference > 4 || target < 1 || target > (external ? 16 : 4) ||
            key.isEmpty() || points.isEmpty() || points.size() > 32) {
        return errorResponse(QStringLiteral("invalid_curve"));
    }
    if (!m_pPlayerManager ||
            (external ? reference : std::max(reference, target)) > m_pPlayerManager->numberOfDecks()) {
        return errorResponse(QStringLiteral("deck_unavailable"));
    }
    const auto* pReference = m_pPlayerManager->getDeck(reference - 1);
    const auto track = pReference ? pReference->getLoadedTrack() : TrackPointer{};
    if (!track || (!external && !ControlObject::getControl(
                                       ConfigKey(PlayerManager::groupForDeck(target - 1), key)))) {
        return errorResponse(QStringLiteral("deck_not_ready"));
    }
    const double position = deckPositionUs(reference - 1, track);
    const double durationUs = track->getDuration() * 1e6;
    constexpr qint64 kMaxMicros = 360000000000;
    if (!std::isfinite(position) || !std::isfinite(durationUs) || durationUs <= 0 ||
            (external && (position < 0 || position >= kMaxMicros))) {
        return errorResponse(QStringLiteral("invalid_curve"));
    }
    const qint64 origin = external ? static_cast<qint64>(std::ceil(position)) : 0;
    QByteArray tbPath;
    if (external) {
        tbPath = tbSocketPath(target);
#ifdef Q_OS_LINUX
        if (!tbPath.isEmpty() && m_tbSocket < 0) {
            m_tbSocket = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        }
#endif
        if (tbPath.isEmpty() || m_tbSocket < 0) {
            return errorResponse(QStringLiteral("tb_unavailable"));
        }
    }
    QVector<CurvePoint> curve;
    qint64 previous = -1;
    for (const auto& value : points) {
        const auto point = value.toArray();
        if (point.size() != 2) {
            return errorResponse(QStringLiteral("invalid_curve"));
        }
        const auto inputTime = point.at(0).toInteger(-1);
        if (inputTime < 0 || (external && inputTime >= kMaxMicros)) {
            return errorResponse(QStringLiteral("invalid_curve"));
        }
        const auto time = origin + inputTime;
        const double level = point.at(1).toDouble(-1);
        const bool validLevel = tempo ? (level >= 20 && level <= 300 && level == std::floor(level))
                                      : (level >= 0 && level <= 1);
        if (time <= previous || time >= durationUs || !validLevel) {
            return errorResponse(QStringLiteral("invalid_curve"));
        }
        curve.append({time, level});
        previous = time;
    }
    if (curve.first().timeUs < position) {
        return errorResponse(QStringLiteral("invalid_curve"));
    }
    const auto old = std::find_if(m_curves.begin(), m_curves.end(), [target, &key](const auto& item) {
        return item.target == target - 1 && item.key == key;
    });
    if (old != m_curves.end()) {
        publishVisual(QStringLiteral("curve_cancelled"),
                old->tbPath.isEmpty() ? old->target : old->reference, false,
                {{QStringLiteral("id"), static_cast<qint64>(old->id)}});
        m_curves.erase(old);
    }
    const unsigned id = m_nextDjId++;
    m_curves.append({id, reference - 1, target - 1, key, name, std::move(tbPath), std::move(curve),
            pReference->getEngineDeck()->getEngineBuffer()->djTrackGeneration(),
            position, m_visualClock.elapsed()});
    m_pDjTimer->start();
    return {{QStringLiteral("v"), 1}, {QStringLiteral("ok"), true},
            {QStringLiteral("id"), static_cast<qint64>(id)}};
}

void LocalDjServer::updateCurves() {
    const auto now = m_visualClock.elapsed();
    for (auto iter = m_curves.begin(); iter != m_curves.end();) {
        auto& curve = *iter;
        const auto* ref = m_pPlayerManager ? m_pPlayerManager->getDeck(curve.reference) : nullptr;
        const auto track = ref ? ref->getLoadedTrack() : TrackPointer{};
        const bool external = !curve.tbPath.isEmpty();
        const int eventDeck = external ? curve.reference : curve.target;
        const ConfigKey key(PlayerManager::groupForDeck(eventDeck), curve.key);
        const auto group = PlayerManager::groupForDeck(curve.reference);
        const bool playing = ControlObject::toBool(ConfigKey(group, "play"));
        const double position = track ? deckPositionUs(curve.reference, track) : 0.;
        const double elapsedUs = (now - curve.previousMs) * 1000.;
        const double rate = std::abs(ControlObject::get(ConfigKey(group, "rate_ratio")));
        const bool jumped = position - curve.previousUs > elapsedUs * rate + 120000. ||
                position + 3000. < curve.previousUs;
        curve.previousMs = now;
        curve.previousUs = position;
        QJsonObject fields{{QStringLiteral("id"), static_cast<qint64>(curve.id)},
                {QStringLiteral("ref_deck"), curve.reference + 1},
                {QStringLiteral("control"), curve.control}};
        if (external) {
            fields.insert(QStringLiteral("instance"), curve.target + 1);
        }
        if (!track || ref->getEngineDeck()->getEngineBuffer()->djTrackGeneration() != curve.referenceGeneration ||
                (jumped && (curve.started || position >= curve.points.first().timeUs)) ||
                (!external && curve.started && std::abs(ControlObject::get(key) - curve.lastWritten) > 1e-5)) {
            publishVisual(QStringLiteral("curve_cancelled"), eventDeck, false, fields);
            iter = m_curves.erase(iter);
            continue;
        }
        if (!playing || position < curve.points.first().timeUs) {
            ++iter;
            continue;
        }
        if (!curve.started) {
            curve.started = true;
            publishVisual(QStringLiteral("curve_started"), eventDeck, false, fields);
        }
        const auto next = std::upper_bound(curve.points.cbegin(), curve.points.cend(), position,
                [](double time, const auto& point) { return time < point.timeUs; });
        const bool finished = next == curve.points.cend();
        double value = curve.points.last().value;
        if (!finished) {
            const auto& last = *(next - 1);
            const double t = (position - last.timeUs) / (next->timeUs - last.timeUs);
            value = std::lerp(last.value, next->value, t * t * (3 - 2 * t));
        }
        if (external && !sendTbValue(m_tbSocket, curve.tbPath, tbCurveControl(curve.control), value)) {
            publishVisual(QStringLiteral("curve_cancelled"), eventDeck, false, fields);
            iter = m_curves.erase(iter);
            continue;
        }
        if (!external) {
            ControlObject::set(key, value);
            curve.lastWritten = ControlObject::get(key);
        }
        if (finished) {
            publishVisual(QStringLiteral("curve_finished"), eventDeck, false, fields);
            iter = m_curves.erase(iter);
        } else {
            ++iter;
        }
    }
}

QJsonObject LocalDjServer::setPlayback(const QByteArray& payload) {
    const auto states = payload.split(' ');
    if (states.size() < 2 || states.size() > 4 ||
            std::any_of(states.cbegin(), states.cend(), [](const QByteArray& state) {
                return state != "0" && state != "1";
            })) {
        return errorResponse(QStringLiteral("invalid_playback"));
    }

    for (int index = 0; index < states.size(); ++index) {
        if (!m_pPlayerManager || index >= m_pPlayerManager->numberOfDecks() ||
                !m_pPlayerManager->getDeckBase(index)) {
            return errorResponse(QStringLiteral("deck_unavailable"));
        }
        if (states.at(index) == "1" &&
                ((index == m_nextDeck && !m_loadPath.isEmpty()) ||
                        !ControlObject::toBool(ConfigKey(
                                PlayerManager::groupForDeck(index), "track_loaded")))) {
            return errorResponse(QStringLiteral("deck_not_ready"));
        }
    }

    for (int value = 0; value <= 1; ++value) {
        for (int index = 0; index < states.size(); ++index) {
            if (states.at(index).at(0) == '0' + value) {
                ControlObject::set(ConfigKey(PlayerManager::groupForDeck(index), "play"), value);
            }
        }
    }
    return {{QStringLiteral("v"), 1}, {QStringLiteral("ok"), true}};
}

void LocalDjServer::loadTrack(QLocalSocket* pClient, const QByteArray& payload) {
    const auto path = QJsonDocument::fromJson(payload).object().value(QStringLiteral("path")).toString();
    const QFileInfo file(path);
    const auto canonicalPath = file.canonicalFilePath();
    QString error;
    if (!QDir::isAbsolutePath(path) || path.contains(QChar::Null) || !file.isFile() ||
            !file.isReadable() || canonicalPath.isEmpty() ||
            !SoundSourceProxy::isFileNameSupported(canonicalPath)) {
        error = QStringLiteral("invalid_file");
    } else if (!m_loadPath.isEmpty()) {
        error = QStringLiteral("load_pending");
    } else if (!m_pPlayerManager || !m_pPlayerManager->getDeckBase(m_nextDeck)) {
        error = QStringLiteral("deck_unavailable");
    } else if (ControlObject::toBool(ConfigKey(PlayerManager::groupForDeck(m_nextDeck), "play"))) {
        error = QStringLiteral("deck_playing");
    }
    if (!error.isEmpty()) {
        replyError(pClient, error);
        pClient->disconnectFromServer();
        return;
    }

    m_loadClient = pClient;
    m_loadPath = canonicalPath;
    m_pLoadTimeout->start(kLoadTimeoutMs);
    m_pPlayerManager->slotLoadToDeck(canonicalPath, m_nextDeck + 1);
}

void LocalDjServer::finishLoad(const QString& error) {
    m_pLoadTimeout->stop();
    m_loadPath.clear();
    const auto client = m_loadClient;
    m_loadClient.clear();
    const int deck = m_nextDeck + 1;
    if (error.isEmpty()) {
        m_nextDeck = 1 - m_nextDeck;
    }
    if (!client || client->state() != QLocalSocket::ConnectedState) {
        return;
    }
    if (error.isEmpty()) {
        reply(client, {{QStringLiteral("v"), 1},
                              {QStringLiteral("ok"), true},
                              {QStringLiteral("deck"), deck}});
    } else {
        replyError(client, error);
    }
    client->disconnectFromServer();
}

void LocalDjServer::publish(const QString& event, QJsonObject fields) {
    if (m_watchers.isEmpty()) {
        return;
    }
    auto snapshot = status();
    snapshot.insert(QStringLiteral("event"), event);
    for (auto item = fields.constBegin(); item != fields.constEnd(); ++item) {
        snapshot.insert(item.key(), item.value());
    }
    const auto clients = m_watchers;
    for (auto* pClient : clients) {
        if (pClient->bytesToWrite() > kMaxPendingBytes) {
            pClient->abort();
        } else {
            reply(pClient, snapshot);
        }
    }
}
