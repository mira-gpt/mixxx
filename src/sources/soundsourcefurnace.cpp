#include "sources/soundsourcefurnace.h"

#include <QCache>
#include <QCryptographicHash>
#include <QMutex>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <sys/resource.h>
#include <unistd.h>

#include "sources/soundsourcesndfile.h"

namespace mixxx {
namespace {

class SoundSourceFurnace final : public SoundSourceSndFile {
  public:
    SoundSourceFurnace(const QUrl& url, const QString& executable)
            : SoundSourceSndFile(url),
              m_executable(executable) {
    }

    std::pair<ImportResult, QDateTime> importTrackMetadataAndCoverImage(
            TrackMetadata*, QImage*, bool) const override {
        QFile file(getLocalFileName());
        if (!file.open(QIODevice::ReadOnly)) {
            return {ImportResult::Failed, {}};
        }
        return {ImportResult::Unavailable, getFileSynchronizedAt(file)};
    }

    std::pair<ExportResult, QDateTime> exportTrackMetadata(
            const TrackMetadata&) const override {
        return {ExportResult::Unsupported, {}};
    }

  private:
    OpenResult tryOpen(OpenMode, const OpenParams&) override {
        const QFileInfo input(getLocalFileName());
        if (!input.isFile() || !input.isReadable() || input.size() <= 0) {
            return OpenResult::Failed;
        }
        QFile file(input.absoluteFilePath());
        QCryptographicHash digest(QCryptographicHash::Sha256);
        if (!file.open(QIODevice::ReadOnly) || !digest.addData(&file)) {
            return OpenResult::Failed;
        }
        const auto key = digest.result();
        static QMutex cacheMutex;
        static QMutex renderMutex;
        static QCache<QByteArray, QTemporaryDir> cache(256 * 1024);
        QMutexLocker cacheLock(&cacheMutex);
        const auto name = QStringLiteral("render.wav");
        if (auto* cached = cache.object(key)) {
            return openFile(cached->filePath(name));
        }
        cacheLock.unlock();
        const QMutexLocker renderLock(&renderMutex);
        cacheLock.relock();
        if (auto* cached = cache.object(key)) {
            return openFile(cached->filePath(name));
        }
        cacheLock.unlock();
        auto temp = std::make_unique<QTemporaryDir>();
        if (!temp->isValid()) {
            return OpenResult::Failed;
        }
        const auto output = temp->filePath(name);
        if (!render(input, temp->path(), output)) {
            return OpenResult::Failed;
        }
        const auto result = openFile(output);
        if (result == OpenResult::Succeeded &&
                input.lastModified() == QFileInfo(input.absoluteFilePath()).lastModified()) {
            cacheLock.relock();
            cache.insert(key, temp.release(), (QFileInfo(output).size() + 1023) / 1024);
        }
        return result;
    }

    bool render(const QFileInfo& input, const QString& directory, const QString& output) const {
        QProcess renderer;
        renderer.setWorkingDirectory(directory);
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("XDG_CONFIG_HOME"), directory);
        renderer.setProcessEnvironment(env);
        renderer.setStandardInputFile(QProcess::nullDevice());
        renderer.setStandardOutputFile(QProcess::nullDevice());
        renderer.setStandardErrorFile(QProcess::nullDevice());
        renderer.setChildProcessModifier([] {
            constexpr rlim_t kMaxBytes = 256 * 1024 * 1024;
            const rlimit limit{kMaxBytes, kMaxBytes};
            if (setrlimit(RLIMIT_FSIZE, &limit) != 0) {
                _exit(1);
            }
        });
        renderer.start(m_executable,
                {QStringLiteral("-noreport"),
                        QStringLiteral("-loops"), QStringLiteral("0"),
                        QStringLiteral("-outformat"), QStringLiteral("s16"),
                        QStringLiteral("-output"), output, input.absoluteFilePath()});
        if (!renderer.waitForStarted(3000) || !renderer.waitForFinished(30000)) {
            qWarning() << "Furnace render failed:" << renderer.errorString();
            renderer.kill();
            renderer.waitForFinished(1000);
            return false;
        }
        if (renderer.exitStatus() != QProcess::NormalExit || renderer.exitCode() != 0 ||
                QFileInfo(output).size() <= 44) {
            qWarning() << "Furnace could not render" << input.fileName();
            return false;
        }
        return true;
    }

    const QString m_executable;
};

class SoundSourceProviderFurnace final : public SoundSourceProvider {
  public:
    explicit SoundSourceProviderFurnace(const QString& executable)
            : m_executable(executable) {
    }
    QString getDisplayName() const override {
        return QStringLiteral("Furnace");
    }
    QStringList getSupportedFileTypes() const override {
        return {QStringLiteral("fur")};
    }
    SoundSourcePointer newSoundSource(const QUrl& url) override {
        return std::make_shared<SoundSourceFurnace>(url, m_executable);
    }

  private:
    const QString m_executable;
};

}

SoundSourceProviderPointer makeFurnaceProvider() {
    auto executable = qEnvironmentVariable("MIXXX_FURNACE_EXECUTABLE");
#ifdef FURNACE_EXECUTABLE
    if (executable.isEmpty()) {
        executable = QStringLiteral(FURNACE_EXECUTABLE);
    }
#endif
    if (executable.isEmpty() || !QFileInfo(executable).isExecutable()) {
        executable = QStandardPaths::findExecutable(QStringLiteral("furnace"));
    }
    if (executable.isEmpty()) {
        return {};
    }
    return std::make_shared<SoundSourceProviderFurnace>(executable);
}

}
