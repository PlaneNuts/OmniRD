#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <cstdint>

namespace sonic {

// High-Resolution QPC Clock Utilities
struct QpcClock {
    static inline int64_t Frequency() {
        static int64_t freq = []() {
            LARGE_INTEGER li;
            QueryPerformanceFrequency(&li);
            return li.QuadPart;
        }();
        return freq;
    }

    static inline int64_t NowMicroseconds() {
        LARGE_INTEGER li;
        QueryPerformanceCounter(&li);
        int64_t freq = Frequency();
        int64_t seconds = li.QuadPart / freq;
        int64_t remainder = li.QuadPart % freq;
        return seconds * 1'000'000 + (remainder * 1'000'000) / freq;
    }

    static inline double TicksToMilliseconds(int64_t ticks) {
        return (static_cast<double>(ticks) * 1000.0) / static_cast<double>(Frequency());
    }
};

} // namespace sonic
