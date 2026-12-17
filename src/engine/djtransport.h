#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

class EngineDeck;

namespace djtransport {

struct Seek {
    EngineDeck* reference;
    EngineDeck* target;
    std::uint64_t referenceGeneration;
    std::uint64_t targetGeneration;
    std::int64_t whenUs;
    std::int64_t targetUs;
    unsigned id;
};

struct Result {
    unsigned id;
    int offset;
    bool started;
};

struct Span {
    double beginUs{0};
    double endUs{0};
    bool valid{false};
    bool afterSeek{false};
};

inline int frameOffset(const Span& span, double when, std::size_t frames) {
    if (!span.valid || span.beginUs > when || span.endUs < when ||
            span.endUs <= span.beginUs) {
        return -1;
    }
    return static_cast<int>(std::llround(
            (when - span.beginUs) * frames / (span.endUs - span.beginUs)));
}

} // namespace djtransport
