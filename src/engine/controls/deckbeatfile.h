#pragma once

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <optional>

namespace deckbeat {

inline QString fileName(const QString& track) {
    return track + QStringLiteral(".beat1.json");
}

using Marks = QList<qint64>;

inline std::optional<Marks> read(const QString& track) {
    QFile file(fileName(track));
    const QFileInfo info(file);
    if (!QDir::isAbsolutePath(track) || info.isSymLink()) {
        return {};
    }
    if (!info.exists()) {
        return Marks{};
    }
    if (!info.isFile() || info.size() > 65536 || !file.open(QIODevice::ReadOnly)) {
        return {};
    }
    const auto json = QJsonDocument::fromJson(file.read(65537)).object();
    const auto stamps = json.value(QStringLiteral("beat_one_us"));
    if (json.value(QStringLiteral("mixxx_deck_beat")).toInt() != 1 ||
            !stamps.isArray()) {
        return {};
    }
    Marks marks;
    for (const auto stamp : stamps.toArray()) {
        const auto us = stamp.toInteger(-1);
        if (us < 0 || us > 86400000000LL || (!marks.isEmpty() && us <= marks.last())) {
            return {};
        }
        marks.append(us);
    }
    return marks;
}

inline bool save(const QString& track, const Marks& marks) {
    const auto path = fileName(track);
    const QFileInfo info(path);
    if (!read(track)) {
        return false;
    }
    if (marks.isEmpty()) {
        return !info.exists() || QFile::remove(path);
    }
    QJsonArray stamps;
    for (auto us : marks) {
        stamps.append(us);
    }
    const auto data = QJsonDocument(QJsonObject{
            {QStringLiteral("mixxx_deck_beat"), 1},
            {QStringLiteral("beat_one_us"), stamps}}).toJson(QJsonDocument::Compact);
    QSaveFile file(path);
    return data.size() <= 65536 && file.open(QIODevice::WriteOnly) &&
            file.write(data) == data.size() && file.commit();
}

} // namespace deckbeat
