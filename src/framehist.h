// Reticle - whole-session frame statistics in fixed memory.
//
// A game session can run for hours, so its frames aren't stored: each one lands in a histogram bin,
// about 8 KB however long you play. Bins are the top 16 bits of the frame time as a float (128 steps
// per doubling, under 0.8% wide), so binning is a shift, with no math library. The average is exact;
// the 1% and 0.1% lows come from the bin midpoints, within 0.4%.
#pragma once
#include <cstdint>
#include <cstring>
#include <algorithm>

struct FrameHist {
    static constexpr uint32_t kFirst = 15820;   // top 16 bits of 0.1f
    static constexpr int kBins = 2001;          // up to 5000 ms
    uint32_t bins[kBins];
    uint64_t frames;
    double totalMs;
    float minMs, maxMs;

    FrameHist() { Clear(); }
    void Clear() {
        std::memset(bins, 0, sizeof(bins));
        frames = 0;
        totalMs = 0;
        minMs = 1e9f;
        maxMs = 0;
    }
    static int Bin(float ms) {
        uint32_t u;
        std::memcpy(&u, &ms, 4);
        int b = (int)(u >> 16) - (int)kFirst;
        return std::clamp(b, 0, kBins - 1);
    }
    static double Center(int b) {
        uint32_t u = ((uint32_t)(b + kFirst) << 16) | 0x8000u;
        float f;
        std::memcpy(&f, &u, 4);
        return f;
    }
    void Add(float ms) {
        if (!(ms > 0)) return;
        ++bins[Bin(ms)];
        ++frames;
        totalMs += ms;
        minMs = std::min(minMs, ms);
        maxMs = std::max(maxMs, ms);
    }
    double AvgFps() const { return totalMs > 0 ? frames * 1000.0 / totalMs : 0; }
    // average FPS of the slowest `share` of frames (0.01 = 1% low), the same definition as frames::Summarize
    double Low(double share) const {
        if (!frames) return 0;
        uint64_t k = std::max<uint64_t>(1, (uint64_t)(frames * share)), left = k;
        double ms = 0;
        for (int b = kBins - 1; b >= 0 && left; --b) {
            if (!bins[b]) continue;
            uint64_t take = std::min<uint64_t>(left, bins[b]);
            ms += take * Center(b);
            left -= take;
        }
        return ms > 0 ? 1000.0 * k / ms : 0;
    }
};
