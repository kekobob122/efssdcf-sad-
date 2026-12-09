#pragma once
#include <array>
#include <atomic>
#include <cmath>
#include <algorithm>

// Monophones Auto-Tune: YIN-Tonerkennung + periodensynchrones Pitch-Shifting
class Tuner {
public:
    void prepare(double sampleRate) {
        sr = sampleRate; buf.fill(0.f); w = 0; count = 0; fade = 0;
        corr = target = 0.f; period = (float)(sr / 200.0); delay = minD + period * 0.5f;
    }
    std::atomic<float> shownNote { 0.f }, shownTarget { 0.f };
    int latency() const { return (int)(minD + sr / 400.0); }

    float process(float in, int key, int scale, float speedMs, float amount,
                  int noteMask, float refHz, float vibCents, float vibRate) {
        buf[w] = in;
        enabled = noteMask; ref = refHz;
        if (++count >= 256) { count = 0; analyse(key, scale); }

        float c = speedMs < 0.5f ? 1.f : 1.f - std::exp(-1.f / (float)(speedMs * 0.001 * sr));
        corr += (target - corr) * c;
        vibPhase += 6.2831853f * vibRate / (float) sr;
        if (vibPhase > 6.2831853f) vibPhase -= 6.2831853f;
        float vib = (target != 0.f || corr != 0.f) ? vibCents * 0.01f * std::sin(vibPhase) : 0.f;
        float ratio = std::pow(2.f, (corr * amount + vib) / 12.f);

        delay += 1.f - ratio;
        if (fade > 0) oldDelay += 1.f - ratio;
        else if (delay < minD)                  jump(period);
        else if (delay > minD + period + 32.f)  jump(-period);

        float out = read(delay);
        if (fade > 0) {
            float a = (float)fade / fadeLen;
            out = out * (1.f - a) + read(oldDelay) * a;
            --fade;
        }
        w = (w + 1) & mask;
        return out;
    }

private:
    static constexpr int size = 8192, mask = size - 1, win = 1024, fadeLen = 64;
    static constexpr float minD = 96.f;

    void jump(float d) { oldDelay = delay; delay += d; fade = fadeLen; }

    float read(float d) const {
        d = std::clamp(d, 1.f, (float)size - 2.f);
        float pos = (float)w - d + (float)size;
        int i = (int)pos; float f = pos - (float)i;
        return buf[i & mask] * (1.f - f) + buf[(i + 1) & mask] * f;
    }

    void analyse(int key, int scale) {
        const int tMin = (int)(sr / 800.0);
        const int tMax = std::min((int)(sr / 70.0), (int)d.size() - 1);
        const int start = (w - win - tMax + size) & mask;
        float sum = 0.f; int best = -1;
        d[0] = 1.f;
        for (int t = 1; t <= tMax; ++t) {
            float diff = 0.f;
            for (int i = 0; i < win; ++i) {
                float x = buf[(start + i) & mask] - buf[(start + i + t) & mask];
                diff += x * x;
            }
            sum += diff;
            d[t] = sum > 0.f ? diff * (float)t / sum : 1.f;
        }
        for (int t = tMin; t < tMax; ++t)
            if (d[t] < 0.15f) {
                while (t + 1 < tMax && d[t + 1] < d[t]) ++t;
                best = t; break;
            }
        if (best < 0) { target = 0.f; shownNote = 0.f; shownTarget = 0.f; return; } // stimmlos / Stille

        float a = d[best - 1], b = d[best], c = d[best + 1];
        float den = a - 2.f * b + c;
        period = (float)best + (std::abs(den) > 1e-9f ? 0.5f * (a - c) / den : 0.f);
        float note = 69.f + 12.f * std::log2((float)sr / period / ref);

        static const int masks[3] = { 0xFFF, 0xAB5, 0x5AD }; // chromatisch, Dur, Moll
        float bestDist = 100.f;
        for (int n = (int)note - 3; n <= (int)note + 3; ++n) {
            int pc = ((n - key) % 12 + 12) % 12;
            if (((masks[scale] >> pc) & 1) && ((enabled >> (((n % 12) + 12) % 12)) & 1))
                if (std::abs((float)n - note) < std::abs(bestDist)) bestDist = (float)n - note;
        }
        target = bestDist == 100.f ? 0.f : bestDist;
        shownNote = note;
        shownTarget = bestDist == 100.f ? 0.f : note + bestDist;
    }

    std::array<float, size> buf{};
    std::array<float, 2800> d{};
    double sr = 44100.0;
    int enabled = 0xFFF;
    float ref = 440.f, vibPhase = 0.f;
    int w = 0, count = 0, fade = 0;
    float corr = 0, target = 0, period = 220, delay = 200, oldDelay = 200;
};
