#include "mixer/playermanager.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QProcess>
#include <QRegularExpression>
#include <QScopedValueRollback>

#include "audio/types.h"
#include "control/controlobject.h"
#include "control/controlproxy.h"
#include "control/controlpushbutton.h"
#include "engine/controls/deckbeatcontrol.h"
#include "engine/controls/deckbeatfile.h"
#include "effects/effectsmanager.h"
#include "engine/channels/enginedeck.h"
#include "engine/enginebuffer.h"
#include "engine/enginemixer.h"
#include "library/library.h"
#include "library/trackcollectionmanager.h"
#include "mixer/auxiliary.h"
#include "mixer/deck.h"
#include "mixer/melodygrid.h"
#include "mixer/microphone.h"
#include "mixer/previewdeck.h"
#include "mixer/sampler.h"
#include "mixer/samplerbank.h"
#include "mixer/songwarning.h"
#include "moc_playermanager.cpp"
#include "preferences/dialog/dlgprefdeck.h"
#include "soundio/soundmanager.h"
#include "track/track.h"
#include "track/beats.h"
#include "util/assert.h"
#include "util/defs.h"
#include "util/logger.h"

namespace {

const mixxx::Logger kLogger("PlayerManager");
const QString kAppGroup = QStringLiteral("[App]");
const QString kLegacyGroup = QStringLiteral("[Master]");

// Utilize half of the available cores for adhoc analysis of tracks
const int kNumberOfAnalyzerThreads = math_max(1, QThread::idealThreadCount() / 2);

const QRegularExpression kDeckRegex(QStringLiteral("^\\[Channel(\\d+)\\]$"));
const QRegularExpression kSamplerRegex(QStringLiteral("^\\[Sampler(\\d+)\\]$"));
const QRegularExpression kPreviewDeckRegex(QStringLiteral("^\\[PreviewDeck(\\d+)\\]$"));

bool extractIntFromRegex(const QRegularExpression& regex, const QString& group, int* number) {
    const QRegularExpressionMatch match = regex.match(group);
    DEBUG_ASSERT(match.isValid());
    if (!match.hasMatch()) {
        return false;
    }
    // The regex is expected to contain a single capture group with the number
    constexpr int capturedNumberIndex = 1;
    DEBUG_ASSERT(match.lastCapturedIndex() <= capturedNumberIndex);
    if (match.lastCapturedIndex() < capturedNumberIndex) {
        qWarning() << "No number found in group" << group;
        return false;
    }
    if (number) {
        const QString capturedNumber = match.captured(capturedNumberIndex);
        DEBUG_ASSERT(!capturedNumber.isNull());
        bool okay = false;
        const int numberFromMatch = capturedNumber.toInt(&okay);
        VERIFY_OR_DEBUG_ASSERT(okay) {
            return false;
        }
        *number = numberFromMatch;
    }
    return true;
}

/// Returns the first object from a list of `BaseTrackPlayer` instances where
/// the corresponding `play` CO is set to 0.
template<class T>
T* findFirstStoppedPlayerInList(const QList<T*>& players) {
    for (T* pPlayer : players) {
        VERIFY_OR_DEBUG_ASSERT(pPlayer != nullptr) {
            continue;
        }

        ControlObject* pPlayControl = ControlObject::getControl(
                ConfigKey(pPlayer->getGroup(), "play"));
        VERIFY_OR_DEBUG_ASSERT(pPlayControl != nullptr) {
            continue;
        }

        if (!pPlayControl->toBool()) {
            return pPlayer;
        }
    }

    // There is no stopped player in the list.
    return nullptr;
}

inline QString getDefaultSamplerPath(UserSettingsPointer pConfig) {
    return pConfig->getSettingsPath() + QStringLiteral("/samplers.xml");
}

} // anonymous namespace

class DeckBeatEditor final : public QObject {
  public:
    explicit DeckBeatEditor(Deck* deck)
            : QObject(deck),
              m_deck(deck),
              m_group(deck->getGroup()),
              m_anchor(m_group),
              m_marked(ConfigKey(m_group, "deck_beat_marked")),
              m_firstSaved(ConfigKey(m_group, "deck_first_saved_beat")),
              m_add(ConfigKey(m_group, "mark_deck_beat_one")),
              m_remove(ConfigKey(m_group, "clear_deck_beat_one")),
              m_snap(ConfigKey(m_group, "snap_one_to_midi")),
              m_snapMidi(ConfigKey(m_group, "snap_midi_to_one")),
              m_target(ConfigKey(m_group, "deck_one_midi_target")) {
        connect(&m_target, &ControlObject::valueChanged, this, [this](double v) {
            if (v > 0) {
                m_target.set(0);
                edit(false, v);
            }
        });
        m_marked.setReadOnly();
        m_firstSaved.setReadOnly();
        m_firstSaved.forceSet(-2);
        connect(deck, &BaseTrackPlayer::newTrackLoaded, this, &DeckBeatEditor::load);
        connect(deck, &BaseTrackPlayer::trackUnloaded, this, [this] { load({}); });
        connect(&m_add, &ControlObject::valueChanged, this, [this](double v) {
            if (v > 0) edit(false);
        });
        connect(&m_remove, &ControlObject::valueChanged, this, [this](double v) {
            if (v > 0) edit(true);
        });
        auto* previous = new ControlProxy(m_group, QStringLiteral("beat_prev"), this);
        previous->connectValueChanged(this, [this](double) { updateAnchor(); });
        auto* loadCue = new ControlProxy(m_group, QStringLiteral("load_cue_position"), this);
        loadCue->connectValueChanged(this, [this](double) { rebuild(); });
    }

  private:
    void load(TrackPointer track) {
        disconnect(m_gridConnection);
        m_track = track;
        m_previousGrid.reset();
        m_marks.clear();
        if (track) {
            m_marks = deckbeat::read(track->getLocation()).value_or(deckbeat::Marks{});
            m_gridConnection = connect(track.get(), &Track::beatsUpdated,
                    this, &DeckBeatEditor::rebuild);
        }
        rebuild();
    }

    void followGridTranslation(const mixxx::BeatsPointer& beats) {
        const auto previous = m_previousGrid;
        m_previousGrid = beats;
        if (!previous || !beats || previous == beats || m_marks.isEmpty() ||
                previous->getSampleRate() != beats->getSampleRate()) {
            return;
        }
        const auto delta = beats->getLastMarkerPosition() - previous->getLastMarkerPosition();
        const double rate = beats->getSampleRate().toDouble();
        if (!delta || rate <= 0) {
            return;
        }
        const auto translated = previous->tryTranslate(delta);
        if (!translated || **translated != *beats) {
            return;
        }
        deckbeat::Marks shifted;
        for (auto us : std::as_const(m_marks)) {
            const auto oldBeat = previous->findClosestBeat(mixxx::audio::FramePos(us * 1e-6 * rate));
            if (!oldBeat.isValid()) {
                return;
            }
            const auto stamp = qMax<qint64>(0, qRound64((oldBeat.value() + delta) * 1e6 / rate));
            if (stamp > 86400000000LL || (!shifted.isEmpty() && stamp <= shifted.last())) {
                return;
            }
            shifted.append(stamp);
        }
        const auto path = m_track->getLocation();
        const auto saved = deckbeat::read(path);
        if (saved && *saved != m_marks) {
            m_marks = *saved;
            return;
        }
        if (shifted != m_marks && !deckbeat::save(path, shifted)) {
            qWarning() << "Cannot persist shifted deck beat marks" << path;
        }
        m_marks = shifted;
    }

    void rebuild() {
        QList<int> indices;
        int firstSaved = -2;
        const auto beats = m_track ? m_track->getBeats() : nullptr;
        followGridTranslation(beats);
        if (beats && beats->firstBeat().isValid() && beats->getSampleRate().toDouble() > 0) {
            const auto first = beats->iteratorFrom(beats->firstBeat());
            for (auto us : std::as_const(m_marks)) {
                const auto pos = mixxx::audio::FramePos(us * 1e-6 * beats->getSampleRate().toDouble());
                const auto closest = beats->findClosestBeat(pos);
                if (closest.isValid()) {
                    indices.append(beats->iteratorFrom(closest) - first);
                }
            }
            if (!indices.isEmpty()) {
                firstSaved = indices.first();
            }
            const auto cue = mixxx::audio::FramePos::fromEngineSamplePosMaybeInvalid(
                    ControlObject::get(ConfigKey(m_group, "load_cue_position")));
            const auto downbeat = beats->findClosestBeat(
                    cue.isValid() ? cue : mixxx::audio::kStartFramePos);
            if (downbeat.isValid()) {
                const int index = beats->iteratorFrom(downbeat) - first;
                if (indices.isEmpty() || index < indices.first()) {
                    indices.prepend(index);
                }
            }
        }
        m_anchor.setIndices(indices);
        m_firstSaved.forceSet(firstSaved);
        m_marked.forceSet(firstSaved != -2 ? 1 : 0);
        updateAnchor();
    }

    void updateAnchor() {
        const auto grid = ControlObject::get(ConfigKey(m_group, "beatgrid_position"));
        m_anchor.forceSet(DeckBeatControl::anchor(m_anchor.indices(), qFloor(grid)));
    }

    void edit(bool remove, double midiFirst = 0) {
        const auto beats = m_track ? m_track->getBeats() : nullptr;
        const double grid = ControlObject::get(ConfigKey(m_group, "beatgrid_position"));
        if (!beats || !beats->firstBeat().isValid() || beats->getSampleRate().toDouble() <= 0 ||
                !std::isfinite(grid) || grid < -1) {
            return;
        }
        auto beat = mixxx::audio::kInvalidFramePos;
        auto replacedBeat = mixxx::audio::kInvalidFramePos;
        if (midiFirst > 0) {
            const int length = static_cast<int>(
                    ControlObject::get(ConfigKey("[InternalClock]", "midi_clock_beats")));
            const auto indices = m_anchor.indices();
            if (indices.isEmpty() || length < 1 || length > 127 ||
                    midiFirst < 1 || midiFirst >= length + 1) {
                return;
            }
            const int replaced = DeckBeatControl::anchor(indices, qFloor(grid));
            const double phase = midiFirst - 1;
            int index = qRound(phase) + length * qRound((replaced - phase) / length);
            auto first = beats->iteratorFrom(beats->firstBeat());
            const int leftIndex = index + qFloor(phase) - qRound(phase);
            const auto left = *(first + leftIndex);
            const auto right = *(first + leftIndex + 1);
            if (!left.isValid() || !right.isValid()) return;
            const auto shift = m_track->isBpmLocked() ? 0 :
                    qRound64((phase - qRound(phase)) * (right - left));
            beat = *(first + index);
            if (beat.isValid() && beat.value() + shift < 0) {
                index += length;
                beat = *(first + index);
            }
            if (!beat.isValid() || beat.value() + shift < 0) return;
            replacedBeat = *(first + replaced);
            if (shift) {
                const auto translated = beats->tryTranslate(shift);
                if (!translated || !m_track->trySetBeats(*translated)) return;
                beat = (*translated)->findClosestBeat(beat + shift);
                replacedBeat = (*translated)->findClosestBeat(replacedBeat + shift);
            }
        } else if (!remove && !m_track->isBpmLocked()) {
            const auto* buffer = m_deck->getEngineDeck()->getEngineBuffer();
            if (!buffer || buffer->getLoadedTrack() != m_track) {
                return;
            }
            const auto position = buffer->getExactPlayPos().toLowerFrameBoundary();
            if (!position.isValid() || position.value() < 0) {
                return;
            }
            beat = beats->findClosestBeat(position);
            if (!beat.isValid()) {
                return;
            }
            if (beat != position) {
                const auto translated = beats->tryTranslate(position - beat);
                if (!translated || !m_track->trySetBeats(*translated)) {
                    return;
                }
                beat = (*translated)->findClosestBeat(position);
            }
        } else {
            beat = *(beats->iteratorFrom(beats->firstBeat()) + qRound(grid));
        }
        if (!beat.isValid() || beat.value() < 0) {
            return;
        }
        const auto path = m_track->getLocation();
        auto marks = deckbeat::read(path).value_or(m_marks);
        const auto us = qRound64(beat.value() * 1e6 / beats->getSampleRate().toDouble());
        if (remove) {
            if (marks.isEmpty()) return;
            const auto nearest = std::min_element(marks.begin(), marks.end(), [us](auto a, auto b) {
                return std::abs(a - us) < std::abs(b - us);
            });
            marks.erase(nearest);
        } else {
            const auto currentBeats = m_track->getBeats();
            const auto rate = currentBeats->getSampleRate().toDouble();
            marks.removeIf([&](qint64 stamp) {
                const auto pos = mixxx::audio::FramePos(stamp * 1e-6 * rate);
                const auto closest = currentBeats->findClosestBeat(pos);
                return closest == beat || (replacedBeat.isValid() && closest == replacedBeat);
            });
            marks.insert(std::lower_bound(marks.begin(), marks.end(), us), us);
        }
        if (!deckbeat::save(path, marks)) {
            qWarning() << "Cannot persist deck beat marks" << path;
        }
        m_marks = marks;
        rebuild();
    }

    Deck* const m_deck;
    QString m_group;
    DeckBeatControl m_anchor;
    ControlObject m_marked;
    ControlObject m_firstSaved;
    ControlPushButton m_add;
    ControlPushButton m_remove;
    ControlPushButton m_snap;
    ControlPushButton m_snapMidi;
    ControlObject m_target;
    TrackPointer m_track;
    QMetaObject::Connection m_gridConnection;
    mixxx::BeatsPointer m_previousGrid;
    deckbeat::Marks m_marks;
};

class DeckMelodyQueue final : public QObject {
  public:
    explicit DeckMelodyQueue(QObject* parent)
            : QObject(parent) {
        const auto dir = QCoreApplication::applicationDirPath();
        m_worker.setProgram(dir + QStringLiteral("/melody-venv/bin/python"));
        m_script = dir + QStringLiteral("/../tools/cache_melody.py");
        m_worker.setProcessChannelMode(QProcess::ForwardedChannels);
        connect(&m_worker, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
            if (code || status != QProcess::NormalExit) {
                qWarning() << "Deck melody analysis failed" << code;
            }
            next();
        });
        connect(&m_worker, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) {
                qWarning() << "Deck melody worker unavailable" << m_worker.errorString();
                next();
            }
        });
    }

    ~DeckMelodyQueue() override {
        disconnect(&m_worker, nullptr, this, nullptr);
    }

    void clear(const QString& path) {
        if (!QDir::isAbsolutePath(path)) {
            return;
        }
        m_pending.remove(path);
        if (m_active == path) {
            m_clearActive = true;
        }
        removeCache(path);
    }

    void enqueue(const TrackPointer& track) {
        if (!track || !QFileInfo::exists(m_worker.program()) || !QFileInfo::exists(m_script)) {
            return;
        }
        const auto path = track->getLocation();
        if (!QDir::isAbsolutePath(path) || (m_active == path && !m_clearActive)) {
            return;
        }
        m_pending.insert(path, track);
        if (m_active.isEmpty()) {
            next();
        }
    }

  private:
    static void removeCache(const QString& path) {
        QFile file(path + QStringLiteral(".mixxx.json"));
        const QFileInfo info(file);
        constexpr qint64 maxBytes = 16 * 1024 * 1024;
        if (!info.isFile() || info.isSymLink() || info.size() > maxBytes) {
            return;
        }
        if (!file.open(QIODevice::ReadOnly)) {
            qWarning() << "Cannot read deck melody cache" << file.errorString();
            return;
        }
        const auto data = QJsonDocument::fromJson(file.read(maxBytes + 1)).object();
        if (data.value(QStringLiteral("version")).toInt() != 1 ||
                !data.value(QStringLiteral("deck_melody_cache")).isObject()) {
            return;
        }
        if (!file.remove()) {
            qWarning() << "Cannot clear deck melody cache" << file.errorString();
        }
    }

    void next() {
        if (m_clearActive) {
            removeCache(m_active);
            m_clearActive = false;
        }
        m_active.clear();
        if (m_pending.isEmpty()) {
            return;
        }
        m_active = m_pending.firstKey();
        const auto track = m_pending.take(m_active);
        const auto grid = mixxx::melodyGridUs(track->getBeats(), track->getDuration());
        m_worker.setArguments({QStringLiteral("-I"), QStringLiteral("-B"), m_script, m_active});
        m_worker.start();
        m_worker.write(QJsonDocument(grid).toJson(QJsonDocument::Compact));
        m_worker.closeWriteChannel();
    }

    QProcess m_worker;
    bool m_clearActive = false;
    QString m_script;
    QString m_active;
    QMap<QString, TrackPointer> m_pending;
};

bool PlayerManager::queueDjSeek(const djtransport::Seek& seek) {
    return m_pEngine->queueDjSeek(seek);
}

bool PlayerManager::nextDjResult(djtransport::Result* result) {
    return m_pEngine->nextDjResult(result);
}

PlayerManager::PlayerManager(UserSettingsPointer pConfig,
        SoundManager* pSoundManager,
        EffectsManager* pEffectsManager,
        EngineMixer* pEngine)
        : m_mutex(QRecursiveMutex()),
          m_pConfig(pConfig),
          m_pLibrary(nullptr),
          m_pSoundManager(pSoundManager),
          m_pEffectsManager(pEffectsManager),
          m_pEngine(pEngine),
          // NOTE(XXX) LegacySkinParser relies on these controls being Controls
          // and not ControlProxies.
          m_pCONumDecks(std::make_unique<ControlObject>(
                  ConfigKey(kAppGroup, QStringLiteral("num_decks")), true, true)),
          m_pCONumSamplers(std::make_unique<ControlObject>(
                  ConfigKey(kAppGroup, QStringLiteral("num_samplers")), true, true)),
          m_pCONumPreviewDecks(std::make_unique<ControlObject>(
                  ConfigKey(kAppGroup, QStringLiteral("num_preview_decks")), true, true)),
          m_pCONumMicrophones(std::make_unique<ControlObject>(
                  ConfigKey(kAppGroup, QStringLiteral("num_microphones")), true, true)),
          m_pCONumAuxiliaries(std::make_unique<ControlObject>(
                  ConfigKey(kAppGroup, QStringLiteral("num_auxiliaries")), true, true)),
          m_pTrackAnalysisScheduler(TrackAnalysisScheduler::NullPointer()),
          m_pMelodyQueue(new DeckMelodyQueue(this)) {
    m_pCONumDecks->addAlias(ConfigKey(kLegacyGroup, QStringLiteral("num_decks")));
    m_pCONumDecks->connectValueChangeRequest(this,
            &PlayerManager::slotChangeNumDecks, Qt::DirectConnection);
    m_pCONumSamplers->addAlias(ConfigKey(kLegacyGroup, QStringLiteral("num_samplers")));
    m_pCONumSamplers->connectValueChangeRequest(this,
            &PlayerManager::slotChangeNumSamplers, Qt::DirectConnection);
    m_pCONumPreviewDecks->addAlias(ConfigKey(kLegacyGroup, QStringLiteral("num_preview_decks")));
    m_pCONumPreviewDecks->connectValueChangeRequest(this,
            &PlayerManager::slotChangeNumPreviewDecks, Qt::DirectConnection);
    m_pCONumMicrophones->addAlias(ConfigKey(kLegacyGroup, QStringLiteral("num_microphones")));
    m_pCONumMicrophones->connectValueChangeRequest(this,
            &PlayerManager::slotChangeNumMicrophones, Qt::DirectConnection);
    m_pCONumAuxiliaries->addAlias(ConfigKey(kLegacyGroup, QStringLiteral("num_auxiliaries")));
    m_pCONumAuxiliaries->connectValueChangeRequest(this,
            &PlayerManager::slotChangeNumAuxiliaries, Qt::DirectConnection);

    // This is parented to the PlayerManager so does not need to be deleted
    m_pSamplerBank = new SamplerBank(m_pConfig, this);

    m_cloneTimer.start();
}

PlayerManager::~PlayerManager() {
    kLogger.debug() << "Destroying";

    const auto locker = QMutexLocker(&m_mutex);

    m_pSamplerBank->saveSamplerBankToPath(getDefaultSamplerPath(m_pConfig));
    // No need to delete anything because they are all parented to us and will
    // be destroyed when we are destroyed.
    m_players.clear();
    m_decks.clear();
    m_samplers.clear();
    m_microphones.clear();
    m_auxiliaries.clear();
    // We need to delete m_pTrackAnalysisScheduler here immediately synchronously,
    // waiting for pending threads to have finished, to not kill them during exit
    delete m_pTrackAnalysisScheduler.release();
}

void PlayerManager::bindToLibrary(Library* pLibrary) {
    m_pLibrary = pLibrary;
    const auto locker = QMutexLocker(&m_mutex);
    connect(pLibrary, &Library::loadTrackToPlayer, this, &PlayerManager::slotLoadTrackToPlayer);
    connect(pLibrary, &Library::clearDeckMelody, m_pMelodyQueue, &DeckMelodyQueue::clear);
    connect(pLibrary,
            &Library::loadTrack,
            this,
            &PlayerManager::slotLoadTrackIntoNextAvailableDeck);
    connect(this,
            &PlayerManager::loadLocationToPlayer,
            pLibrary,
            &Library::slotLoadLocationToPlayer);

    DEBUG_ASSERT(!m_pTrackAnalysisScheduler);
    m_pTrackAnalysisScheduler = pLibrary->createTrackAnalysisScheduler(
            kNumberOfAnalyzerThreads,
            AnalyzerModeFlags::WithWaveform);

    connect(m_pTrackAnalysisScheduler.get(), &TrackAnalysisScheduler::trackProgress,
            this, &PlayerManager::onTrackAnalysisProgress);
    connect(m_pTrackAnalysisScheduler.get(), &TrackAnalysisScheduler::finished,
            this, &PlayerManager::onTrackAnalysisFinished);

    // Connect the player to the analyzer queue so that loaded tracks are
    // analyzed.
    foreach(Deck* pDeck, m_decks) {
        connect(pDeck, &BaseTrackPlayer::newTrackLoaded, this, &PlayerManager::slotAnalyzeTrack);
    }

    // Connect the player to the analyzer queue so that loaded tracks are
    // analyzed.
    foreach(Sampler* pSampler, m_samplers) {
        connect(pSampler, &BaseTrackPlayer::newTrackLoaded, this, &PlayerManager::slotAnalyzeTrack);
    }

    // Connect the player to the analyzer queue so that loaded tracks are
    // analyzed.
    foreach (PreviewDeck* pPreviewDeck, m_previewDecks) {
        connect(pPreviewDeck,
                &BaseTrackPlayer::newTrackLoaded,
                this,
                &PlayerManager::slotAnalyzeTrack);
    }
}

QStringList PlayerManager::getVisualPlayerGroups() {
    QStringList groups;
    for (const auto& pDeck : std::as_const(m_decks)) {
        groups.append(pDeck->getGroup());
    }
    for (const auto& pPreview : std::as_const(m_previewDecks)) {
        groups.append(pPreview->getGroup());
    }
    for (const auto& pSampler : std::as_const(m_samplers)) {
        groups.append(pSampler->getGroup());
    }
    return groups;
}

// static
bool PlayerManager::isDeckGroup(const QString& group, int* number) {
    return extractIntFromRegex(kDeckRegex, group, number);
}

// static
bool PlayerManager::isSamplerGroup(const QString& group, int* number) {
    return extractIntFromRegex(kSamplerRegex, group, number);
}

// static
bool PlayerManager::isPreviewDeckGroup(const QString& group, int* number) {
    return extractIntFromRegex(kPreviewDeckRegex, group, number);
}

void PlayerManager::slotChangeNumDecks(double v) {
    const auto locker = QMutexLocker(&m_mutex);
    int num = (int)v;

    VERIFY_OR_DEBUG_ASSERT(num <= kMaxNumberOfDecks) {
        qWarning() << "Number of decks exceeds the maximum we expect."
                   << num << "vs" << kMaxNumberOfDecks
                   << " Refusing to add another deck. Please update util/defs.h";
        return;
    }

    // Update the soundmanager config even if the number of decks has been
    // reduced.
    m_pSoundManager->setConfiguredDeckCount(num);

    if (num < m_decks.size()) {
        // The request was invalid -- reset the value.
        kLogger.debug() << "Ignoring request to reduce the number of decks to" << num;
        return;
    }

    if (m_decks.size() < num) {
        do {
            addDeckInner();
        } while (m_decks.size() < num);
        m_pCONumDecks->setAndConfirm(m_decks.size());
        emit numberOfDecksChanged(m_decks.count());
    }
}

void PlayerManager::slotChangeNumSamplers(double v) {
    const auto locker = QMutexLocker(&m_mutex);
    int num = (int)v;
    if (num < m_samplers.size()) {
        // The request was invalid -- don't set the value.
        kLogger.debug() << "Ignoring request to reduce the number of samplers to" << num;
        return;
    }

    while (m_samplers.size() < num) {
        addSamplerInner();
    }
    m_pCONumSamplers->setAndConfirm(m_samplers.size());
    emit numberOfSamplersChanged(m_samplers.count());
}

void PlayerManager::slotChangeNumPreviewDecks(double v) {
    const auto locker = QMutexLocker(&m_mutex);
    int num = (int)v;
    if (num < m_previewDecks.size()) {
        // The request was invalid -- don't set the value.
        kLogger.debug() << "Ignoring request to reduce the number of preview decks to" << num;
        return;
    }
    while (m_previewDecks.size() < num) {
        addPreviewDeckInner();
    }
    m_pCONumPreviewDecks->setAndConfirm(m_previewDecks.size());
}

void PlayerManager::slotChangeNumMicrophones(double v) {
    const auto locker = QMutexLocker(&m_mutex);
    int num = (int)v;
    if (num < m_microphones.size()) {
        // The request was invalid -- don't set the value.
        kLogger.debug() << "Ignoring request to reduce the number of microphones to" << num;
        return;
    }
    while (m_microphones.size() < num) {
        addMicrophoneInner();
    }
    m_pCONumMicrophones->setAndConfirm(m_microphones.size());
}

void PlayerManager::slotChangeNumAuxiliaries(double v) {
    const auto locker = QMutexLocker(&m_mutex);
    int num = (int)v;
    if (num < m_auxiliaries.size()) {
        // The request was invalid -- don't set the value.
        kLogger.debug() << "Ignoring request to reduce the number of auxiliaries to" << num;
        return;
    }
    while (m_auxiliaries.size() < num) {
        addAuxiliaryInner();
    }
    m_pCONumAuxiliaries->setAndConfirm(m_auxiliaries.size());
}

void PlayerManager::addDeck() {
    const auto locker = QMutexLocker(&m_mutex);
    double count = m_pCONumDecks->get() + 1;
    slotChangeNumDecks(count);
}

void PlayerManager::addConfiguredDecks() {
    slotChangeNumDecks(m_pSoundManager->getConfiguredDeckCount());
}

void PlayerManager::addDeckInner() {
    // Do not lock m_mutex here.
    ChannelHandleAndGroup handleGroup =
            m_pEngine->registerChannelGroup(groupForDeck(m_decks.count()));
    VERIFY_OR_DEBUG_ASSERT(!m_players.contains(handleGroup.handle())) {
        return;
    }

    int deckIndex = m_decks.count();

    Deck* pDeck = new Deck(this,
            m_pConfig,
            m_pEngine,
            m_pEffectsManager,
            deckIndex % 2 == 1 ? EngineChannel::RIGHT : EngineChannel::LEFT,
            handleGroup);
    new DeckBeatEditor(pDeck);
    connect(pDeck, &BaseTrackPlayer::newTrackLoaded,
            m_pMelodyQueue, &DeckMelodyQueue::enqueue, Qt::QueuedConnection);
    connect(pDeck->getEngineDeck(),
            &EngineDeck::noPassthroughInputConfigured,
            this,
            &PlayerManager::noDeckPassthroughInputConfigured);
    connect(pDeck,
            &BaseTrackPlayer::noVinylControlInputConfigured,
            this,
            &PlayerManager::noVinylControlInputConfigured);
    connect(pDeck,
            &BaseTrackPlayer::trackUnloaded,
            this,
            &PlayerManager::slotSaveEjectedTrack);

    if (m_pTrackAnalysisScheduler) {
        connect(pDeck,
                &BaseTrackPlayer::newTrackLoaded,
                this,
                &PlayerManager::slotAnalyzeTrack);
    }

    m_players[handleGroup.handle()] = pDeck;
    m_decks.append(pDeck);

    // Register the deck output with SoundManager.
    m_pSoundManager->registerOutput(
            AudioOutput(AudioPathType::Deck,
                    0,
                    mixxx::audio::ChannelCount::stereo(),
                    deckIndex),
            m_pEngine);

    // Register vinyl input signal with deck for passthrough support.
    EngineDeck* pEngineDeck = pDeck->getEngineDeck();
    m_pSoundManager->registerInput(AudioInput(AudioPathType::VinylControl,
                                           0,
                                           mixxx::audio::ChannelCount::stereo(),
                                           deckIndex),
            pEngineDeck);

    // Setup equalizer and QuickEffect chain for this deck.
    m_pEffectsManager->addDeck(handleGroup);

#ifdef __STEM__
    // Setup stem QuickEffect chain for this deck
    for (int i = 0; i < 4; i++) {
        ChannelHandleAndGroup stemHandleGroup =
                m_pEngine->registerChannelGroup(groupForDeckStem(deckIndex, i));
        pDeck->getEngineDeck()->addStemHandle(stemHandleGroup);
        m_pEffectsManager->addStem(stemHandleGroup);
    }
#endif

    // Setup EQ ControlProxies used for resetting EQs on track load
    pDeck->setupEqControls();
}

void PlayerManager::loadSamplers() {
    m_pSamplerBank->loadSamplerBankFromPath(getDefaultSamplerPath(m_pConfig));
}

void PlayerManager::addSampler() {
    const auto locker = QMutexLocker(&m_mutex);
    double count = m_pCONumSamplers->get() + 1;
    slotChangeNumSamplers(count);
}

void PlayerManager::addSamplerInner() {
    // Do not lock m_mutex here.
    ChannelHandleAndGroup handleGroup =
            m_pEngine->registerChannelGroup(groupForSampler(m_samplers.count()));
    VERIFY_OR_DEBUG_ASSERT(!m_players.contains(handleGroup.handle())) {
        return;
    }

    // All samplers are in the center
    EngineChannel::ChannelOrientation orientation = EngineChannel::CENTER;

    Sampler* pSampler = new Sampler(this,
            m_pConfig,
            m_pEngine,
            m_pEffectsManager,
            orientation,
            handleGroup);
    if (m_pTrackAnalysisScheduler) {
        connect(pSampler,
                &BaseTrackPlayer::newTrackLoaded,
                this,
                &PlayerManager::slotAnalyzeTrack);
    }
    connect(pSampler,
            &BaseTrackPlayer::trackUnloaded,
            this,
            &PlayerManager::slotSaveEjectedTrack);

    m_players[handleGroup.handle()] = pSampler;
    m_samplers.append(pSampler);
}

void PlayerManager::addPreviewDeck() {
    const auto locker = QMutexLocker(&m_mutex);
    slotChangeNumPreviewDecks(m_pCONumPreviewDecks->get() + 1);
}

void PlayerManager::addPreviewDeckInner() {
    // Do not lock m_mutex here.
    ChannelHandleAndGroup handleGroup = m_pEngine->registerChannelGroup(
            groupForPreviewDeck(m_previewDecks.count()));
    VERIFY_OR_DEBUG_ASSERT(!m_players.contains(handleGroup.handle())) {
        return;
    }

    // All preview decks are in the center
    EngineChannel::ChannelOrientation orientation = EngineChannel::CENTER;

    PreviewDeck* pPreviewDeck = new PreviewDeck(this,
            m_pConfig,
            m_pEngine,
            m_pEffectsManager,
            orientation,
            handleGroup);
    if (m_pTrackAnalysisScheduler) {
        connect(pPreviewDeck,
                &BaseTrackPlayer::newTrackLoaded,
                this,
                &PlayerManager::slotAnalyzeTrack);
    }

    m_players[handleGroup.handle()] = pPreviewDeck;
    m_previewDecks.append(pPreviewDeck);
}

void PlayerManager::addMicrophone() {
    const auto locker = QMutexLocker(&m_mutex);
    slotChangeNumMicrophones(m_pCONumMicrophones->get() + 1);
}

void PlayerManager::addMicrophoneInner() {
    // Do not lock m_mutex here.
    int index = m_microphones.count();
    QString group = groupForMicrophone(index);
    Microphone* pMicrophone = new Microphone(this,
            group,
            index,
            m_pSoundManager,
            m_pEngine,
            m_pEffectsManager);
    connect(pMicrophone,
            &Microphone::noMicrophoneInputConfigured,
            this,
            &PlayerManager::noMicrophoneInputConfigured);
    m_microphones.append(pMicrophone);
}

void PlayerManager::addAuxiliary() {
    const auto locker = QMutexLocker(&m_mutex);
    slotChangeNumAuxiliaries(m_pCONumAuxiliaries->get() + 1);
}

void PlayerManager::addAuxiliaryInner() {
    // Do not lock m_mutex here.
    int index = m_auxiliaries.count();
    QString group = groupForAuxiliary(index);

    auto* pAuxiliary = new Auxiliary(
            this, group, index, m_pSoundManager, m_pEngine, m_pEffectsManager);
    connect(pAuxiliary,
            &Auxiliary::noAuxiliaryInputConfigured,
            this,
            &PlayerManager::noAuxiliaryInputConfigured);
    m_auxiliaries.append(pAuxiliary);
}

BaseTrackPlayer* PlayerManager::getPlayer(const QString& group) const {
    return getPlayer(m_pEngine->registerChannelGroup(group).handle());
}

BaseTrackPlayer* PlayerManager::getPlayer(const ChannelHandle& handle) const {
    const auto locker = QMutexLocker(&m_mutex);

    if (m_players.contains(handle)) {
        return m_players[handle];
    }
    return nullptr;
}

Deck* PlayerManager::getDeck(int deckIndex) const {
    const auto locker = QMutexLocker(&m_mutex);
    VERIFY_OR_DEBUG_ASSERT(deckIndex >= 0 && deckIndex < m_decks.size()) {
        qWarning() << "getDeck() called with invalid index:" << deckIndex;
        return nullptr;
    }
    return m_decks[deckIndex];
}

BaseTrackPlayer* PlayerManager::getDeckBase(int deckIndex) const {
    return getDeck(deckIndex);
}

PreviewDeck* PlayerManager::getPreviewDeck(int previewDeckIndex) const {
    const auto locker = QMutexLocker(&m_mutex);
    VERIFY_OR_DEBUG_ASSERT(previewDeckIndex >= 0 && previewDeckIndex < m_previewDecks.size()) {
        kLogger.warning() << "Warning getPreviewDeck() called with invalid index: "
                          << previewDeckIndex;
        return nullptr;
    }
    return m_previewDecks[previewDeckIndex];
}

Sampler* PlayerManager::getSampler(int samplerIndex) const {
    const auto locker = QMutexLocker(&m_mutex);
    VERIFY_OR_DEBUG_ASSERT(samplerIndex >= 0 && samplerIndex < m_samplers.size()) {
        kLogger.warning() << "Warning getSampler() called with invalid index: "
                          << samplerIndex;
        return nullptr;
    }
    return m_samplers[samplerIndex];
}

TrackPointer PlayerManager::getLastEjectedTrack() const {
    VERIFY_OR_DEBUG_ASSERT(m_pLibrary != nullptr) {
        return nullptr;
    }
    return m_pLibrary->trackCollectionManager()->getTrackById(m_lastEjectedTrackId);
}

TrackPointer PlayerManager::getSecondLastEjectedTrack() const {
    VERIFY_OR_DEBUG_ASSERT(m_pLibrary != nullptr) {
        return nullptr;
    }
    return m_pLibrary->trackCollectionManager()->getTrackById(m_secondLastEjectedTrackId);
}

Microphone* PlayerManager::getMicrophone(unsigned int microphone) const {
    const auto locker = QMutexLocker(&m_mutex);
    if (microphone < 1 || microphone >= static_cast<unsigned int>(m_microphones.size())) {
        kLogger.warning() << "Warning getMicrophone() called with invalid index: "
                   << microphone;
        return nullptr;
    }
    return m_microphones[microphone - 1];
}

Auxiliary* PlayerManager::getAuxiliary(unsigned int auxiliary) const {
    const auto locker = QMutexLocker(&m_mutex);
    if (auxiliary < 1 || auxiliary > static_cast<unsigned int>(m_auxiliaries.size())) {
        kLogger.warning() << "Warning getAuxiliary() called with invalid index: "
                   << auxiliary;
        return nullptr;
    }
    return m_auxiliaries[auxiliary - 1];
}

bool PlayerManager::confirmDeckLoad(const TrackPointer& track, const QString& group) {
    int number = 0;
    if (!track || !isDeckGroup(group, &number) ||
            !m_pConfig->getValue(kConfigKeyWarnMismatchingSongs, true)) {
        return true;
    }
    if (m_confirmingDeckLoad) {
        return false;
    }
    QScopedValueRollback<bool> guard(m_confirmingDeckLoad, true);
    const auto title = track->getTitle();
    return mixxx::confirmSongLoad(title.isEmpty() ? QFileInfo(track->getLocation()).fileName() : title,
            number, track->getDuration(), track->getBpm(),
            ControlObject::get(ConfigKey("[InternalClock]", "midi_clock_bpm")));
}

void PlayerManager::slotCloneDeck(const QString& source_group, const QString& target_group) {
    BaseTrackPlayer* pPlayer = getPlayer(target_group);

    if (pPlayer == nullptr) {
        qWarning() << "Invalid group argument " << target_group << " to slotCloneDeck.";
        return;
    }

    pPlayer->slotCloneFromGroup(source_group);
}

#ifdef __STEM__
void PlayerManager::slotLoadTrackToPlayer(TrackPointer pTrack,
        const QString& group,
        mixxx::StemChannelSelection stemMask,
        bool play) {
#else
void PlayerManager::slotLoadTrackToPlayer(
        TrackPointer pTrack, const QString& group, bool play) {
#endif
    // Do not lock mutex in this method unless it is changed to access
    // PlayerManager state.
    BaseTrackPlayer* pPlayer = getPlayer(group);

    if (pPlayer == nullptr) {
        kLogger.warning() << "Invalid group argument " << group << " to slotLoadTrackToPlayer.";
        return;
    }

    bool clone = false;
    if (isDeckGroup(group)) {
        mixxx::Duration elapsed = m_cloneTimer.restart();
        // If not present in the config, use & set the default value
        bool cloneOnDoubleTap = m_pConfig->getValue(
                ConfigKey("[Controls]", "CloneDeckOnLoadDoubleTap"), kDefaultCloneDeckOnLoad);

        // If AutoDJ is enabled, prevent it from cloning decks if the same track
        // is in the AutoDJ queue twice in a row. This can happen when the option to
        // repeat the AutoDJ queue is enabled and the user presses the "Skip now"
        // button repeatedly.
        // AutoDJProcessor is initialized after PlayerManager, so check that the
        // ControlProxy is pointing to the real ControlObject.
        if (!m_pAutoDjEnabled) {
            m_pAutoDjEnabled = make_parented<ControlProxy>("[AutoDJ]", "enabled", this);
        }
        bool autoDjSkipClone = m_pAutoDjEnabled->toBool() &&
                (pPlayer == m_decks.at(0) || pPlayer == m_decks.at(1));

        if (cloneOnDoubleTap && m_lastLoadedPlayer == group &&
                elapsed < mixxx::Duration::fromSeconds(0.5) &&
                !autoDjSkipClone) {
            // load was pressed twice quickly while [Controls],CloneDeckOnLoadDoubleTap is TRUE,
            // so clone another playing deck instead of loading the selected track
            clone = true;
        }
        if (!clone && !autoDjSkipClone && !confirmDeckLoad(pTrack, group)) {
            m_lastLoadedPlayer.clear();
            return;
        }

#ifdef __STEM__
        // Reset the QuickFx of stem to their default value
        if (m_pConfig->getValue(
                    ConfigKey("[Mixer Profile]", "stem_auto_reset"), true)) {
            ChannelHandleAndGroup handleGroup =
                    m_pEngine->getChannelGroup(groupForDeck(m_decks.count()));
            // Setup stem QuickEffect chain for this deck
            for (int stemIdx = 0; stemIdx < mixxx::kMaxSupportedStems; stemIdx++) {
                ChannelHandleAndGroup stemHandleGroup =
                        m_pEngine->registerChannelGroup(groupForDeckStem(group, stemIdx));
                m_pEffectsManager->resetStemQuickFxKnob(stemHandleGroup);
            }
        }
#endif
    } else if (isPreviewDeckGroup(group) && play) {
        // This extends/overrides the behaviour of [PreviewDeckN],LoadSelectedTrackAndPlay:
        // if the track is already loaded, toggle play/pause.
        if (pTrack == pPlayer->getLoadedTrack()) {
            auto* pPlay =
                    ControlObject::getControl(ConfigKey(group, QStringLiteral("play")));
            double newPlay = pPlay->toBool() ? 0.0 : 1.0;
            pPlay->set(newPlay);
            return;
        }
    }

    if (clone) {
        pPlayer->slotCloneDeck();
    } else {
#ifdef __STEM__
        pPlayer->slotLoadTrack(pTrack, stemMask, play);
#else
        pPlayer->slotLoadTrack(pTrack, play);
#endif
    }

    m_lastLoadedPlayer = group;
}

void PlayerManager::slotLoadLocationToPlayer(
        const QString& location, const QString& group, bool play) {
    // The library will get the track and then signal back to us to load the
    // track via slotLoadTrackToPlayer.
    emit loadLocationToPlayer(location, group, play);
}

void PlayerManager::slotLoadLocationToPlayerMaybePlay(
        const QString& location, const QString& group) {
    if (isDeckGroup(group) && m_pConfig->getValue(kConfigKeyAutoEjectOnDrop, false)) {
        m_lastLoadedPlayer.clear();
        slotLoadLocationToPlayer(location, group, false);
        return;
    }
    bool play = false;
    LoadWhenDeckPlaying loadWhenDeckPlaying = m_pConfig->getValue(
            kConfigKeyLoadWhenDeckPlaying, kDefaultLoadWhenDeckPlaying);
    switch (loadWhenDeckPlaying) {
    case LoadWhenDeckPlaying::AllowButStopDeck:
    case LoadWhenDeckPlaying::Reject:
        break;
    case LoadWhenDeckPlaying::Allow:
        if (ControlObject::get(ConfigKey(group, "play")) > 0.0) {
            // deck is currently playing, so immediately play new track
            play = true;
        }
        break;
    }
    slotLoadLocationToPlayer(location, group, play);
}

void PlayerManager::slotLoadToDeck(const QString& location, int deck) {
    slotLoadLocationToPlayer(location, groupForDeck(deck - 1), false);
}

void PlayerManager::slotLoadToPreviewDeck(const QString& location, int previewDeck) {
    slotLoadLocationToPlayer(location, groupForPreviewDeck(previewDeck - 1), false);
}

void PlayerManager::slotLoadToSampler(const QString& location, int sampler) {
    slotLoadLocationToPlayer(location, groupForSampler(sampler - 1), false);
}

void PlayerManager::slotLoadTrackIntoNextAvailableDeck(TrackPointer pTrack) {
    auto locker = QMutexLocker(&m_mutex);
    BaseTrackPlayer* pDeck = findFirstStoppedPlayerInList(m_decks);
    if (pDeck == nullptr) {
        qDebug() << "PlayerManager: No stopped deck found, not loading track!";
        return;
    }
    locker.unlock();
    if (!confirmDeckLoad(pTrack, pDeck->getGroup())) {
        return;
    }
#ifdef __STEM__
    // Reset the QuickFx of stem to their default value
    if (m_pConfig->getValue(
                ConfigKey("[Mixer Profile]", "stem_auto_reset"), true)) {
        ChannelHandleAndGroup handleGroup =
                m_pEngine->getChannelGroup(groupForDeck(m_decks.count()));
        // Setup stem QuickEffect chain for this deck
        for (int stemIdx = 0; stemIdx < mixxx::kMaxSupportedStems; stemIdx++) {
            ChannelHandleAndGroup stemHandleGroup =
                    m_pEngine->registerChannelGroup(groupForDeckStem(pDeck->getGroup(), stemIdx));
            m_pEffectsManager->resetStemQuickFxKnob(stemHandleGroup);
        }
    }
#endif

    pDeck->slotLoadTrack(pTrack,
#ifdef __STEM__
            mixxx::StemChannelSelection(),
#endif
            false);
}

void PlayerManager::slotLoadLocationIntoNextAvailableDeck(const QString& location, bool play) {
    auto locker = QMutexLocker(&m_mutex);
    BaseTrackPlayer* pDeck = findFirstStoppedPlayerInList(m_decks);
    if (pDeck == nullptr) {
        qDebug() << "PlayerManager: No stopped deck found, not loading track!";
        return;
    }

    const auto group = pDeck->getGroup();
    locker.unlock();
    slotLoadLocationToPlayer(location, group, play);
}

void PlayerManager::slotLoadTrackIntoNextAvailableSampler(TrackPointer pTrack) {
    auto locker = QMutexLocker(&m_mutex);
    BaseTrackPlayer* pSampler = findFirstStoppedPlayerInList(m_samplers);
    if (pSampler == nullptr) {
        qDebug() << "PlayerManager: No stopped sampler found, not loading track!";
        return;
    }
    locker.unlock();

#ifdef __STEM__
    pSampler->slotLoadTrack(pTrack, mixxx::StemChannelSelection(), false);
#else
    pSampler->slotLoadTrack(pTrack, false);
#endif
}

void PlayerManager::slotAnalyzeTrack(TrackPointer track) {
    VERIFY_OR_DEBUG_ASSERT(track) {
        return;
    }
    if (m_pTrackAnalysisScheduler) {
        if (m_pTrackAnalysisScheduler->scheduleTrack(track->getId())) {
            m_pTrackAnalysisScheduler->resume();
        }
        // The first progress signal will suspend a running batch analysis
        // until all loaded tracks have been analyzed. Emit it once just now
        // before any signals from the analyzer queue arrive.
        emit trackAnalyzerProgress(track->getId(), kAnalyzerProgressUnknown);
    }
}

void PlayerManager::slotSaveEjectedTrack(TrackPointer track) {
    VERIFY_OR_DEBUG_ASSERT(track) {
        return;
    }
    const TrackId id = track->getId();
    if (id == m_lastEjectedTrackId) {
        return;
    }
    m_secondLastEjectedTrackId = m_lastEjectedTrackId;
    m_lastEjectedTrackId = id;
}

void PlayerManager::onTrackAnalysisProgress(TrackId trackId, AnalyzerProgress analyzerProgress) {
    emit trackAnalyzerProgress(trackId, analyzerProgress);
}

void PlayerManager::onTrackAnalysisFinished() {
    emit trackAnalyzerIdle();
}

int PlayerManager::numberOfDecks() const {
    return static_cast<int>(m_pCONumDecks->get());
}

int PlayerManager::numberOfPreviewDecks() const {
    return static_cast<int>(m_pCONumPreviewDecks->get());
}

int PlayerManager::numberOfSamplers() const {
    return static_cast<int>(m_pCONumSamplers->get());
}
