#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <mutex>
#include <numbers>
#include <vector>
#include <soundtouch/BPMDetect.h>

#include "util/types.h"

class LiveTempo {
  public:
    struct Snapshot {
        int sampleRate = 0;
        std::vector<float> samples;
    };
    struct BeatHint {
        double bpm = 0.;
        double phase = -1.;
    };

    BeatHint followTaps(double tappedBpm) const {
        if (!(tappedBpm >= 40. && tappedBpm <= 300.)) {
            return {};
        }
        const auto end = m_write.load(std::memory_order_acquire);
        if (m_lastGuideEnd.exchange(end, std::memory_order_relaxed) == end) {
            return {};
        }
        const auto window = snapshot(5, 6);
        if (window.samples.empty()) {
            return {};
        }
        const auto hop = static_cast<size_t>(window.sampleRate / 200);
        const double hopsPerMinute = 60. * window.sampleRate / static_cast<double>(hop);
        std::vector<double> onset;
        onset.reserve(window.samples.size() / hop);
        double low = 0., energy = 0., previous = 0., smoothed = 0.;
        const double alpha = 1. - std::exp(-550. / window.sampleRate);
        const auto offset = window.samples.size() % hop;
        for (size_t i = offset; i < window.samples.size(); ++i) {
            const double sample = window.samples[i];
            low += alpha * (sample - low);
            energy += .999 * low * low + .001 * sample * sample;
            if ((i - offset + 1) % hop == 0) {
                const double level = std::log1p(5000. * energy / static_cast<double>(hop));
                smoothed = .6 * smoothed + std::max(0., level - previous);
                onset.push_back(smoothed);
                previous = level;
                energy = 0.;
            }
        }
        if (*std::max_element(onset.end() - static_cast<ptrdiff_t>(hopsPerMinute / 60.),
                    onset.end()) < .03) {
            return {};
        }
        std::array<double, 65> scores{};
        std::array<double, 65> phases{};
        for (size_t index = 0; index < scores.size(); ++index) {
            const double ratio = .96 + .08 * static_cast<double>(index) / (scores.size() - 1);
            const double angularStep = 2. * std::numbers::pi * tappedBpm * ratio / hopsPerMinute;
            double sine = 0., cosine = 0., weight = 0.;
            for (size_t i = 1; i < onset.size(); ++i) {
                const double angle = angularStep *
                        (static_cast<double>(i) + 1. - static_cast<double>(onset.size()));
                const double w = onset[i] * onset[i];
                sine += w * std::sin(angle);
                cosine += w * std::cos(angle);
                weight += w;
            }
            scores[index] = weight > 0. ? std::hypot(sine, cosine) / weight : 0.;
            phases[index] = -std::atan2(sine, cosine) / (2. * std::numbers::pi);
        }
        const auto best = std::max_element(scores.begin(), scores.end());
        const auto index = static_cast<size_t>(best - scores.begin());
        if (index == 0 || index + 1 == scores.size() || *best < .25 ||
                *best - std::min(scores.front(), scores.back()) < .08) {
            return {};
        }
        const double bpm = tappedBpm * (.96 + .08 * static_cast<double>(index) / (scores.size() - 1));
        const double phase = phases[index];
        return {bpm, phase - std::floor(phase)};
    }

    void reset() {
        const std::lock_guard lock(m_analysisMutex);
        m_reset.store(true, std::memory_order_release);
        m_previousEnd = m_write.load(std::memory_order_acquire);
        m_candidate = 0.;
        m_agreements = 0;
        m_bpm = 0.;
    }

    void feed(const CSAMPLE* stereo, size_t frames, double sampleRate) {
        auto cursor = m_write.load(std::memory_order_relaxed);
        if (m_reset.exchange(false, std::memory_order_acquire) || sampleRate != m_rate) {
            m_rate = sampleRate;
            m_hopSize = sampleRate >= kEnvelopeRate
                    ? static_cast<size_t>(sampleRate / kEnvelopeRate)
                    : 1;
            m_ringRate.store(sampleRate / static_cast<double>(m_hopSize), std::memory_order_relaxed);
            m_sum = 0.f;
            m_frame = 0;
            m_epoch.store(cursor, std::memory_order_relaxed);
        }
        for (size_t i = 0; i < frames; ++i) {
            m_sum += .5f * (stereo[2 * i] + stereo[2 * i + 1]);
            if (++m_frame == m_hopSize) {
                m_ring[cursor % m_ring.size()].store(
                        m_sum / static_cast<float>(m_hopSize), std::memory_order_relaxed);
                ++cursor;
                m_frame = 0;
                m_sum = 0.f;
            }
        }
        m_write.store(cursor, std::memory_order_release);
    }

    double poll() {
        const std::lock_guard lock(m_analysisMutex);
        const auto end = m_write.load(std::memory_order_acquire);
        if (end == m_previousEnd) {
            return m_bpm;
        }
        m_previousEnd = end;
        const Snapshot window = snapshot();
        if (window.samples.empty()) {
            return m_bpm;
        }
        const auto latest = window.samples.end() - window.sampleRate;
        if (std::none_of(latest, window.samples.end(), [](float v) { return std::abs(v) > 1e-4f; })) {
            m_candidate = 0.;
            m_agreements = 0;
            return m_bpm;
        }
        soundtouch::BPMDetect detector(1, window.sampleRate);
        detector.inputSamples(window.samples.data(), static_cast<int>(window.samples.size()));
        const double raw = detector.getBpm();
        const double estimate = raw >= 55. && raw <= 220. ? raw : 0.;
        if (estimate > 0. && std::abs(estimate - m_candidate) < 1.5) {
            m_candidate = .7 * m_candidate + .3 * estimate;
            m_agreements = std::min(m_agreements + 1, 32);
        } else {
            m_candidate = estimate;
            m_agreements = estimate > 0. ? 1 : 0;
        }
        const int required = m_bpm == 0. ? 3 :
                (std::abs(m_candidate - m_bpm) > 5. ? 32 : 3);
        if (m_agreements >= required) {
            if (m_bpm == 0. || std::abs(m_candidate - m_bpm) > 2.) {
                m_bpm = m_candidate;
            } else if (std::abs(m_candidate - m_bpm) >= .25) {
                m_bpm = .8 * m_bpm + .2 * m_candidate;
            }
        }
        return m_bpm;
    }

    Snapshot snapshot(size_t minimumSeconds = 10, size_t maximumSeconds = 16) const {
        const auto end = m_write.load(std::memory_order_acquire);
        const auto epoch = m_epoch.load(std::memory_order_relaxed);
        const auto rate = static_cast<size_t>(std::lround(m_ringRate.load(std::memory_order_relaxed)));
        if (rate < 8000 || m_reset.load(std::memory_order_acquire) || end < epoch ||
                end - epoch < rate * minimumSeconds) {
            return {};
        }
        const auto count = std::min({end - epoch, rate * maximumSeconds, m_ring.size()});
        Snapshot out{static_cast<int>(rate), std::vector<float>(count)};
        for (size_t i = 0; i < count; ++i) {
            out.samples[i] = m_ring[(end - count + i) % m_ring.size()].load(
                    std::memory_order_relaxed);
        }
        if (m_epoch.load(std::memory_order_acquire) != epoch ||
                m_write.load(std::memory_order_acquire) - (end - count) > m_ring.size()) {
            return {};
        }
        return out;
    }

  private:
    static constexpr size_t kEnvelopeRate = 12000;
    std::array<std::atomic<float>, 262144> m_ring{};
    std::atomic<size_t> m_write{0};
    std::atomic<size_t> m_epoch{0};
    mutable std::atomic<size_t> m_lastGuideEnd{0};
    std::atomic<bool> m_reset{true};
    std::atomic<double> m_ringRate{kEnvelopeRate};
    std::mutex m_analysisMutex;
    size_t m_frame = 0;
    size_t m_hopSize = 480;
    double m_rate = 0.;
    float m_sum = 0.f;
    size_t m_previousEnd = 0;
    double m_bpm = 0.;
    double m_candidate = 0.;
    int m_agreements = 0;
};
