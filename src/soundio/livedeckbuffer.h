#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "util/types.h"

class LiveDeckBuffer {
  public:
    void write(const CSAMPLE* samples, size_t frames) {
        const auto cursor = m_written.load(std::memory_order_relaxed);
        const auto free = kCapacity - (cursor - m_read.load(std::memory_order_acquire));
        frames = std::min(frames, free);
        for (size_t i = 0; i < frames; ++i) {
            m_frames[(cursor + i) % kCapacity] = {samples[2 * i], samples[2 * i + 1]};
        }
        m_written.store(cursor + frames, std::memory_order_release);
    }

    void discard() {
        m_reset.store(true, std::memory_order_release);
    }

    void read(CSAMPLE* output, size_t frames, double outputRate, double inputRate) {
        const auto written = m_written.load(std::memory_order_acquire);
        auto cursor = m_read.load(std::memory_order_relaxed);
        if (m_reset.exchange(false, std::memory_order_acquire)) {
            cursor = written;
            m_fraction = 0.;
            m_primed = false;
        }
        const double target = std::min<double>(kCapacity / 4,
                std::max(inputRate * .025, 2. * frames * inputRate / outputRate));
        if (written - cursor > 3. * target) {
            cursor = written - static_cast<size_t>(target) - 2;
            m_fraction = 0.;
        }
        const size_t available = written - cursor;
        const double correction = std::clamp((available - target) / (target * 64.), -.005, .005);
        const double step = inputRate / outputRate * (1. + correction);
        if (!m_primed && available >= target + 2.) {
            m_primed = true;
        }
        size_t i = 0;
        if (m_primed) {
            for (; i < frames && written - cursor >= 2; ++i) {
                const auto& a = m_frames[cursor % kCapacity];
                const auto& b = m_frames[(cursor + 1) % kCapacity];
                for (size_t ch = 0; ch < 2; ++ch) {
                    output[2 * i + ch] = a[ch] +
                            (b[ch] - a[ch]) * static_cast<CSAMPLE>(m_fraction);
                }
                const double next = m_fraction + step;
                const auto whole = static_cast<size_t>(next);
                cursor += std::min(whole, written - cursor);
                m_fraction = next - whole;
            }
        }
        if (i < frames) {
            m_primed = false;
            std::fill(output + 2 * i, output + 2 * frames, CSAMPLE{0});
        }
        m_read.store(cursor, std::memory_order_release);
    }

  private:
    static constexpr size_t kCapacity = 32768;
    std::array<std::array<CSAMPLE, 2>, kCapacity> m_frames{};
    std::atomic<size_t> m_written{0};
    std::atomic<size_t> m_read{0};
    std::atomic<bool> m_reset{false};
    double m_fraction = 0.;
    bool m_primed = false;
};
