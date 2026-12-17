#pragma once

#include <QList>
#include <QString>
#include <cstdint>
#include <memory>

class LiveDeckBuffer;

class PipewireLiveCapture {
  public:
    struct Source {
        uint32_t node;
        quint64 serial;
        QString name;
        bool application;
    };

    PipewireLiveCapture();
    ~PipewireLiveCapture();
    QList<Source> sources();
    QString open(uint32_t node, quint64 serial, std::shared_ptr<LiveDeckBuffer> buffer);
    bool connected();

    static constexpr unsigned int kCaptureRate = 48000;

  private:
    class Impl;
    const std::unique_ptr<Impl> m_impl;
};
