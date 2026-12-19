#pragma once

#include <QApplication>
#include <QMessageBox>
#include <QPushButton>
#include <QStringList>
#include <cmath>

namespace mixxx {
inline bool confirmSongLoad(const QString& title, int deck, double seconds, double bpm, double midi) {
    QStringList reasons;
    if (seconds > 0 && seconds < 180) {
        reasons << QMessageBox::tr("Duration: %1:%2 (under 3:00).")
                           .arg(int(seconds) / 60)
                           .arg(int(seconds) % 60, 2, 10, QLatin1Char('0'));
    }
    if (bpm > 0 && midi > 0 && std::isfinite(bpm) && std::isfinite(midi) &&
            std::abs(bpm - midi) > 20) {
        reasons << QMessageBox::tr("Track: %1 BPM. Global MIDI: %2 BPM.")
                           .arg(bpm, 0, 'f', 2)
                           .arg(midi, 0, 'f', 2);
    }
    if (reasons.isEmpty()) {
        return true;
    }
    QMessageBox dialog(QMessageBox::Warning,
            QMessageBox::tr("Track warning"),
            QMessageBox::tr("Load “%1” onto Deck %2?").arg(title).arg(deck),
            QMessageBox::Cancel,
            QApplication::activeWindow());
    dialog.setTextFormat(Qt::PlainText);
    dialog.setInformativeText(reasons.join(QLatin1Char('\n')));
    auto* load = dialog.addButton(QMessageBox::tr("Load anyway"), QMessageBox::AcceptRole);
    dialog.setDefaultButton(QMessageBox::Cancel);
    dialog.exec();
    return dialog.clickedButton() == load;
}
}
