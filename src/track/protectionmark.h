#pragma once

#include <QString>

namespace mixxx::protection {
inline bool marked(const QString& grouping) {
    return grouping == QStringLiteral("§§§") || grouping.startsWith(QStringLiteral("§§§ "));
}

inline QString displayTitle(const QString& title, const QString& grouping) {
    return marked(grouping) ? QStringLiteral("§§§ ") + title : title;
}

inline QString setMarked(const QString& grouping, bool enabled) {
    if (enabled == marked(grouping)) {
        return grouping;
    }
    if (!enabled) {
        return grouping.mid(4);
    }
    return grouping.isEmpty() ? QStringLiteral("§§§") : QStringLiteral("§§§ ") + grouping;
}
}
