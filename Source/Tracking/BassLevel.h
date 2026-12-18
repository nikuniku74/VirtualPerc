#pragma once

#include <algorithm>
#include <cmath>

namespace vp
{

/** What a later publication says about a bass octave request.

    `setUserOctave` is applied on the worker. Until a measured hypothesis
    comes back near `expected`, the entry wait stays shut. A publication that
    is still the pre-request tempo is not an answer. Any other measured tempo
    means the level moved on its own. */
enum class BassAck { waiting, confirmed, moved };

inline BassAck classifyBassAck (float bpm, float expected, float previous,
                                float coverage, float steadyLog2) noexcept
{
    if (! (coverage > 0.0f) || ! (bpm > 1.0f))
        return BassAck::waiting;
    const auto near = [steadyLog2] (float reading, float ref) noexcept
    {
        return ref > 1.0f && std::fabs (std::log2 (reading / ref)) <= steadyLog2;
    };
    if (near (bpm, expected))
        return BassAck::confirmed;
    if (near (bpm, previous))
        return BassAck::waiting;
    return BassAck::moved;
}


/** Bass-envelope octave hint, used only before the part enters.

    A lowpassed envelope (about 160 Hz, 15 ms) turns a bass note into one
    attack. Five or more of those attacks, equally spaced, are compared with
    the neural quarter:

    - every four quarters, strong and weak in turn: the neural grid is
      counting the bass notes as beats, so the quarter should be halved;
    - every one quarter, the same alternation, and the note still present
      between the attacks: the neural quarter is a long bass note and may
      be doubled.

    The two sides are medians, so one loud hit does not invent the pattern,
    and the two weaker attacks have to agree with each other. After the
    analysis highpass the real alternation is only about 1.6 to 1.8; a
    kick on one and three is about 1.2. A double also requires every
    quarter to still be sounding: a kick with the bass only under the
    off-beat fills two gaps and leaves the other two empty, and a median
    of those gaps looks sustained. Silence longer than the gap between
    two notes drops the attacks. No title and no BPM is named here. The
    caller rejects a shift that would leave the playing tempo outside
    the range AUTO already uses. */
class BassLevel
{
public:
    void prepare (double sampleRate) noexcept
    {
        sr = sampleRate > 1.0 ? sampleRate : 48000.0;
        const double w = 2.0 * 3.14159265358979323846 * 160.0 / sr;
        const double c = std::cos (w), s = std::sin (w);
        const double alpha = s / (2.0 * 0.707), a0 = 1.0 + alpha;
        b0 = static_cast<float> ((1.0 - c) * 0.5 / a0);
        b1 = static_cast<float> ((1.0 - c) / a0);
        b2 = b0;
        a1 = static_cast<float> (-2.0 * c / a0);
        a2 = static_cast<float> ((1.0 - alpha) / a0);
        envCoef = static_cast<float> (1.0 - std::exp (-1.0 / (sr * 0.015)));
        hopSamples = std::max (1, static_cast<int> (std::lround (sr * 0.005)));
        reset();
    }

    void reset() noexcept
    {
        x1 = x2 = y1 = y2 = 0.0f;
        env = 0.0f;
        hopFill = 0;
        hopSum = 0.0f;
        hopWrite = 0;
        hopCount = 0;
        onsetWrite = 0;
        onsetCount = 0;
        clock = 0.0;
        priorBpm = 0.0f;
        priorTime = 0.0;
        quietSec = 0.0;
        minSince = 1.0e9f;
        std::fill (hops, hops + kHist, 0.0f);
        std::fill (rises, rises + kHist, 0.0f);
    }

    void process (const float* mono, int n) noexcept
    {
        if (mono == nullptr || n <= 0 || sr <= 1.0)
            return;
        for (int i = 0; i < n; ++i)
        {
            const float x = mono[i];
            const float y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
            x2 = x1; x1 = x; y2 = y1; y1 = y;
            const float a = y < 0.0f ? -y : y;
            env += (a - env) * envCoef;
            hopSum += env;
            if (++hopFill >= hopSamples)
            {
                pushHop (hopSum / static_cast<float> (hopFill));
                hopSum = 0.0f;
                hopFill = 0;
            }
            clock += 1.0 / sr;
        }
    }

    int storedOnsets() const noexcept { return onsetCount; }

    // A fast reading is ambiguous only if the network had already measured
    // a slower pulse in this phrase. Keep its time on the bass sample clock.
    void rememberSlowerLevel (float bpm) noexcept
    {
        priorBpm = bpm;
        priorTime = clock;
    }

    // A weak note between two accents can hide the alternation from suggest().
    // This relaxed reading needs independent chord evidence before it may vote.
    // Return the observed half-note spacing and age, never a clock position.
    bool alternatingPairs (float bpm, double& spacing, double& age) const noexcept
    {
        if (onsetCount < 5 || ! (bpm > 0.0f))
            return false;
        const double target = 240.0 / bpm;
        if (std::abs (priorBpm * 2.0f / bpm - 1.0f) > 0.10f || clock - priorTime > 6.0 * target)
            return false;
        const auto recent = [&] (int i) -> const Onset&
        {
            return onsets[(onsetWrite + kOnsets - 1 - i) % kOnsets];
        };
        // At most one passing note after the last accent.
        for (int start = 0; start <= 1; ++start)
        {
            const auto& last = recent (start);
            if (clock - last.t > 1.5 * target)
                break;
            float peak[5] { last.rise };
            float weakest = last.rise;
            float skipped = start ? recent (0).rise : 0.0f;
            int n = 1;
            double span = 0.0;
            for (int i = start + 1; i < onsetCount && n < 5; ++i)
            {
                const auto& note = recent (i);
                const double distance = last.t - note.t;
                if (distance > (n + 0.10) * target)
                    break;
                if (distance < (n - 0.10) * target)
                {
                    skipped = std::max (skipped, note.rise);
                    continue;
                }
                // A short echo can occur inside the same timing window.
                const Onset* accent = &note;
                while (i + 1 < onsetCount && last.t - recent (i + 1).t <= (n + 0.10) * target)
                {
                    const auto& other = recent (++i);
                    skipped = std::max (skipped, std::min (accent->rise, other.rise));
                    if (other.rise > accent->rise)
                        accent = &other;
                }
                peak[n++] = accent->rise;
                weakest = std::min (weakest, accent->rise);
                span = last.t - accent->t;
            }
            if (n != 5 || weakest < 0.003f || skipped * 2.0f >= weakest)
                continue;
            // Each pair must agree on the stronger side. One loud hit
            // cannot establish a second, slower pulse.
            const float hi = std::min (peak[1], peak[3]);
            const float lo = std::max (peak[1], peak[3]);
            const bool odd = hi > 1.25f * std::max (peak[2], peak[4]);
            const bool even = std::min (peak[0], peak[2]) > 1.25f * lo;
            if (! odd && ! even)
                continue;
            spacing = span / 4.0;
            age = clock - last.t;
            return true;
        }
        return false;
    }

    /** -1 halve, +1 double, 0 leave the neural quarter alone. */
    int suggest (float neuralBpm) const noexcept
    {
        if (! std::isfinite (neuralBpm) || neuralBpm < 30.0f || neuralBpm > 400.0f
            || onsetCount < 5)
            return 0;
        const float quarter = 60.0f / neuralBpm;
        Onset last[5];
        for (int k = 0; k < 5; ++k)
            last[k] = onsets[(onsetWrite - 5 + k + kOnsets) % kOnsets];

        float gaps[4];
        for (int k = 0; k < 4; ++k)
            gaps[k] = static_cast<float> (last[k + 1].t - last[k].t);
        float ordered[4];
        std::copy (gaps, gaps + 4, ordered);
        std::nth_element (ordered, ordered + 2, ordered + 4);
        const float med = ordered[2];
        if (! (med > 0.05f))
            return 0;
        // The next attack of a live grid arrives within about one and a half
        // of these gaps. Five old accents with nothing after them are a phrase
        // that already ended.
        if (clock - last[4].t > static_cast<double> (med) * 1.5)
            return 0;
        for (float g : gaps)
            if (std::fabs (g / med - 1.0f) > 0.10f)
                return 0;

        const float inQuarters = med / quarter;
        const bool four = std::fabs (inQuarters - 4.0f) <= 0.12f * 4.0f;
        const bool one  = std::fabs (inQuarters - 1.0f) <= 0.12f;
        if (! four && ! one)
            return 0;
        // Each gap must also sit on that same neural multiple, not only
        // agree with each other at some other period.
        const float target = (four ? 4.0f : 1.0f) * quarter;
        for (float g : gaps)
            if (std::fabs (g / target - 1.0f) > 0.12f)
                return 0;

        auto medianOf = [] (float* v, int n) noexcept
        {
            std::nth_element (v, v + n / 2, v + n);
            if ((n & 1) == 1)
                return v[n / 2];
            const float hi = v[n / 2];
            const float lo = *std::max_element (v, v + n / 2);
            return 0.5f * (lo + hi);
        };
        float even[3], odd[2];
        float evenMin = last[0].rise, evenMax = last[0].rise;
        float oddMin = last[1].rise, oddMax = last[1].rise;
        int nEven = 0, nOdd = 0;
        for (int k = 0; k < 5; ++k)
        {
            const float r = last[k].rise;
            if ((k & 1) == 0)
            {
                even[nEven++] = r;
                evenMin = std::min (evenMin, r);
                evenMax = std::max (evenMax, r);
            }
            else
            {
                odd[nOdd++] = r;
                oddMin = std::min (oddMin, r);
                oddMax = std::max (oddMax, r);
            }
        }
        const float oddA = nOdd > 0 ? odd[0] : 0.0f;
        const float oddB = nOdd > 1 ? odd[1] : 0.0f;
        const float evenMed = medianOf (even, nEven);
        const float oddMed = medianOf (odd, nOdd);
        // The pair is an average, so one loud accent between two weak ones
        // clears a median. Both of them have to be the strong side.
        const bool oddBoth = nOdd == 2 && oddA >= evenMed * 1.60f && oddB >= evenMed * 1.60f;
        const bool evenStrong = evenMed >= oddMed * 1.60f && oddMin >= 0.003f;
        const bool oddStrong = oddMed >= evenMed * 1.60f && evenMin >= 0.003f && oddBoth;
        if (! evenStrong && ! oddStrong)
            return 0;
        // Both weak attacks are notes. One near-silent ripple must not
        // pull the pair down and invent the alternation.
        const float weakMin = evenStrong ? oddMin : evenMin;
        const float weakMax = evenStrong ? oddMax : evenMax;
        if (weakMax > weakMin * 2.5f)
            return 0;

        if (four)
            return -1;

        // Every quarter is still sounding, not the median of them. A kick
        // on the beat with the bass only under the off-beat fills two gaps
        // and leaves the other two empty; the median then looks sustained.
        for (int k = 0; k < 4; ++k)
            if (last[k + 1].trough < 0.28f)
                return 0;
        return 1;
    }

private:
    struct Onset
    {
        double t = 0.0;
        float rise = 0.0f;
        float trough = 0.0f;
    };

    void pushHop (float e) noexcept
    {
        const int prev = hopCount > 0 ? (hopWrite + kHist - 1) % kHist : hopWrite;
        const float rise = hopCount > 0 ? e - hops[prev] : 0.0f;
        hops[hopWrite] = e;
        rises[hopWrite] = rise;
        const int at = hopWrite;
        hopWrite = (hopWrite + 1) % kHist;
        hopCount = std::min (kHist, hopCount + 1);

        // A rest longer than the gap between two bass notes. The attacks
        // from the phrase that just ended must not still be the last five
        // when the next phrase starts.
        if (e < 2.0e-4f)
            quietSec += static_cast<double> (hopSamples) / sr;
        else
            quietSec = 0.0;
        if (quietSec >= 1.5 && onsetCount > 0)
        {
            onsetWrite = 0;
            onsetCount = 0;
            priorBpm = 0.0f;
            minSince = 1.0e9f;
            quietSec = 0.0;
            return;
        }

        if (e < minSince)
            minSince = e;
        if (hopCount < 3)
            return;

        // The rise one hop back can now be seen as a local peak.
        const int i = (at + kHist - 1) % kHist;
        const int older = (i + kHist - 1) % kHist;
        const int newer = at;
        const float r = rises[i];
        if (! (r > rises[older] && r >= rises[newer] && r > 0.0f))
            return;

        const int nRise = std::min (80, hopCount);
        float absRise[80];
        for (int k = 0; k < nRise; ++k)
        {
            const float v = rises[(i - k + kHist) % kHist];
            absRise[k] = v < 0.0f ? -v : v;
        }
        const int p70 = (nRise - 1) * 70 / 100;
        std::nth_element (absRise, absRise + p70, absRise + nRise);
        const float riseGate = std::max (absRise[p70], 1.0e-5f) * 1.15f;

        const int nEnv = std::min (40, hopCount);
        float envWin[40];
        for (int k = 0; k < nEnv; ++k)
            envWin[k] = hops[(i - k + kHist) % kHist];
        std::nth_element (envWin, envWin + nEnv / 2, envWin + nEnv);
        const float envGate = envWin[nEnv / 2] * 1.15f;
        if (r <= riseGate || hops[i] <= envGate)
            return;

        const double t = clock - static_cast<double> (hopSamples) / sr;
        if (onsetCount > 0)
        {
            const Onset& prevOn = onsets[(onsetWrite + kOnsets - 1) % kOnsets];
            if (t - prevOn.t < 0.12)
                return;
        }
        Onset o;
        o.t = t;
        o.rise = r;
        o.trough = onsetCount > 0 && hops[i] > 1.0e-8f
                       ? std::min (minSince / hops[i], 1.0f) : 0.0f;
        onsets[onsetWrite] = o;
        onsetWrite = (onsetWrite + 1) % kOnsets;
        onsetCount = std::min (kOnsets, onsetCount + 1);
        minSince = hops[i];
    }

    static constexpr int kHist = 96;
    static constexpr int kOnsets = 12;

    double sr = 48000.0;
    float priorBpm = 0.0f;
    double priorTime = 0.0;
    double clock = 0.0;
    double quietSec = 0.0;
    int hopSamples = 240;
    int hopFill = 0;
    int hopWrite = 0;
    int hopCount = 0;
    int onsetWrite = 0;
    int onsetCount = 0;
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    float env = 0, envCoef = 0, hopSum = 0;
    float minSince = 1.0e9f;
    float hops[kHist] {};
    float rises[kHist] {};
    Onset onsets[kOnsets] {};
};

} // namespace vp
