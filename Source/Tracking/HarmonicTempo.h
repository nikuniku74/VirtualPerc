#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace vp
{

/**
    How long a beat is, from the harmony alone.

    Everything else in this engine times something percussive. The network is
    trained on beat activations, the kick channel is one drum, the comb folds an
    onset envelope. Point all of that at a voice with a guitar behind it and
    there is very little to work with: no kick to time, no snare to count from,
    and an activation curve BeatNet was never trained on.

    `HarmonicChange` already reads the one thing that survives - the harmony
    moving - and the app already uses it, for the **bar**: which of the four
    quarters is the one. This asks it the other question, which nothing in the
    app could answer without percussion:

        how long is a beat?

    **How.** Chords change on bar lines. So every interval between two changes
    is a whole number of bars, and the bar length that makes all of them come
    out whole is the one the band is playing. One change says almost nothing - the
    detector's window is 170 ms, which at 118 BPM is a twelfth of a bar - but
    twenty of them agreeing is a tempo.

    **Phase coherence, not intervals between consecutive changes.** That was
    tried first and measured 1 case in 7. The detector reports far more changes
    than the music has - 74 where the arrangement has 28, because a window that
    half-catches a chord reports it twice and a busy bar reports one that is not
    there - so most consecutive intervals lie between two things that are not
    chord changes. A period fitted to those is a period fitted to noise.

    What survives a high false-positive rate is the phase. Against the true bar
    length every real change has nearly the same phase and a spurious one has
    any phase at all, so summing unit vectors adds the real ones up and averages
    the false ones away. It never has to decide which changes are real, which is
    the whole point: nothing here can.

    Measured with `VPSing`, against the tempo the material was rendered at:

        voce e chitarra   92 BPM   0.43%       coerenza 0.90
                         100       0.74                 1.00
                         118       0.59                 1.00
                         132       0.65                 0.89
                         152       0.51                 1.00
        band che vaga    118       0.58                 0.97
        tempo umano      118       0.72                 0.46
        pad tenuti       118       MAI                  -
        con la batteria  118       MAI                  -

    The last two are where it breaks and they are named rather than left out. A
    sustained accompaniment - strings, an organ, anything that holds through the
    bar line - blurs the change until the detector cannot place it, and the
    scatter goes from 34 ms to 552. A recent run of six regular prominent
    changes can still recover the pulse after a cluttered introduction. With drums in the signal the scatter is just
    as bad, and there it does not matter: that is the case the network and the
    kick channel already have.

    **Cost.** The search is a grid over one number, and it is spread across
    blocks rather than run at once - a full sweep completes in about a third of
    a second, at a few dozen candidates per block, so no single audio callback
    pays for it. Nothing allocates after `prepare`.
*/
class HarmonicTempo
{
public:
    void prepare (double sr) noexcept
    {
        sampleRate = sr > 1.0 ? sr : 48000.0;
        reset();
        prepared = true;
    }

    /** `reset` clears the estimate and keeps this. An unprepared instance
        must not be asked to advance time. */
    bool isPrepared() const noexcept { return prepared; }

    void reset() noexcept
    {
        count = 0;
        write = 0;
        absPos = 0;
        scan = 0;
        bestR = 0.0f;
        bestBar = 0.0f;
        runR = 0.0f;
        runBar = 0.0f;
        runBarScore = 0.0f;
        settledBpm = 0.0f;
        settledR = 0.0f;
        originSeconds = 0.0;
        lastChangeSeconds = -1.0;
    }

    /** A change the detector has just reported, at `offset` samples into the
        block that is being processed now. Cheap: a store and a counter. */
    void addChange (int offset, float strength) noexcept
    {
        if (! std::isfinite (strength) || strength <= 0.0f)
            return;
        const double t = static_cast<double> (absPos + offset) / sampleRate;
        if (t <= 0.0)
            return;
        at[write] = t;
        lastChangeSeconds = t;
        w[write] = std::max (0.05f, std::min (1.0f, strength));
        write = (write + 1) % kKeep;
        if (count < kKeep)
            ++count;

        // Before the general sweep, require every change to mark one
        // consecutive bar. Recheck on each date, including the eighth,
        // so an invalidated early fit cannot leak into the normal search.
        if (count >= kEarlyChanges && count <= kLeastChanges)
        {
            settledBpm = settledR = 0.0f;
            if (fitConsecutive (at, count, 0.02))
                settledR = coherenceAt (static_cast<float> (240.0 / settledBpm));
        }
    }

    /** One block of time passing, and a slice of the search.
    
        Called once per audio callback. The sweep is amortised: `kPerBlock`
        candidates are scored here and the answer is published when the sweep
        wraps, so the cost per callback is bounded and does not depend on how
        many changes have been collected beyond the ring's own size. */
    void process (int numSamples) noexcept
    {
        absPos += numSamples;
        // A sustained chord provides no new timing evidence. Expire the
        // hypothesis after two trusted bars. Without a trusted rate,
        // keep the evidence for up to 12 s to avoid losing slow changes.
        if (lastChangeSeconds >= 0.0 && ageSeconds() > freshnessSeconds())
        {
            count = write = scan = 0;
            settledBpm = settledR = runR = runBar = 0.0f;
            lastChangeSeconds = -1.0;
        }
        if (count < kLeastChanges)
            return;

        for (int i = 0; i < kPerBlock; ++i)
        {
            const float bar = kShortestBar
                            + static_cast<float> (scan) * kBarStep;
            const float r = coherenceAt (bar);
            // The longest period that explains the run, not the best-scoring
            // one. A period that puts every change on a bar line also puts them
            // on a half bar line and a third of one, so the score peaks at
            // every division of the answer; the true bar is the longest of
            // them. Same choice BeatDecoder::userOctave makes, and for the same
            // reason - a metrical level is not decided by which peak is tallest.
            runR = std::max (runR, r);
            // Choose the longest distinct peak, then its summit. Choosing
            // every longer near-tie picked the skirt (98 instead of 100 BPM);
            // choosing only the first near-tie picked its other skirt (102).
            if (r >= runR * kCloseEnough
                && (runBar <= 0.0f || bar > runBar * 1.4f
                    || (bar < runBar * 1.15f && r > runBarScore)))
            {
                runBar = bar;
                runBarScore = r;
            }

            if (++scan >= kCandidates)
            {
                scan = 0;
                bestR = runR;
                bestBar = runBar;
                runR = 0.0f;
                runBar = 0.0f;
                runBarScore = 0.0f;
                if (bestR >= kCoherentEnough && bestBar > 0.0f)
                {
                    settledBpm = 4.0f * 60.0f / bestBar;
                    // runR may belong to the shorter candidate, whereas
                    // bestBar was extended by the longest-period preference.
                    // Phase confidence must score the period actually used.
                    settledR = coherenceAt (bestBar);
                    double re = 0.0, im = 0.0;
                    for (int k = 0; k < count; ++k)
                    {
                        const double ph = kTwoPi * at[k] / bestBar;
                        re += w[k] * std::cos (ph);
                        im += w[k] * std::sin (ph);
                    }
                    originSeconds = std::atan2 (im, re) * bestBar / kTwoPi;
                }
                else
                {
                    settledBpm = 0.0f;
                    settledR = bestR;
                }
                if (settledR < kPhaseConfidence)
                    tryRecentBars();
                break;
            }
        }
    }

    /** The tempo the harmony implies, in BPM, or zero when the changes do not
        land on any period well enough to be worth saying. Zero is the important
        half of the contract: a number returned from incoherent changes is worse
        than none, because the caller would take it. */
    float bpm() const noexcept { return settledBpm; }

    /** How well the changes line up on that period, 0..1. */
    float coherence() const noexcept { return settledR; }

    /** How many changes the estimate is standing on. */
    int changes() const noexcept { return count; }

    // Compare ages, since the bass and harmony readers can start at different
    // times. Chords only on the bass accents cannot disambiguate the pulse.
    bool supportsBassPairs (double spacing, double bassAge) const noexcept
    {
        if (! (spacing > 0.0) || count < 3)
            return false;
        const double now = absPos / sampleRate;
        int matches = 0, sides = 0;
        double aligned = 0.0, total = 0.0;
        int newest = 0, oldest = 0;
        for (int i = 0; i < std::min (count, 8); ++i)
        {
            const int j = (write + kKeep - 1 - i) % kKeep;
            const double age = now - at[j];
            if (age - bassAge > 6.0 * spacing)
                break;
            total += w[j];
            const double beats = (age - bassAge) * 2.0 / spacing;
            const int beat = static_cast<int> (std::lround (beats));
            if (std::abs (beats - beat) > 0.125)
                continue;
            if (matches == 0)
                newest = beat;
            else if (oldest == beat)
                continue;
            oldest = beat;
            sides |= 1 << (beat & 1);
            aligned += w[j];
            ++matches;
        }
        return matches >= 3 && 2.0 * aligned > total && sides == 3 && oldest - newest >= 4;
    }

    double ageSeconds() const noexcept
    {
        return lastChangeSeconds < 0 ? 1e9 : absPos / sampleRate - lastChangeSeconds;
    }
    double freshnessSeconds() const noexcept
    {
        // An untrusted fast subdivision must not erase the next slow bar.
        return settledBpm > 0 && settledR >= kPhaseConfidence ? std::min (12.0, 480.0 / settledBpm) : 12.0;
    }
    bool phaseValid() const noexcept
    {
        return settledBpm >= 50 && settledR >= kPhaseConfidence && count >= kEarlyChanges
               && ageSeconds() <= freshnessSeconds();
    }
    /** Absolute quarter position, referred to the beginning of this callback. */
    double beatPosition (int numSamples) const noexcept
    {
        return ((absPos - numSamples) / sampleRate - originSeconds) * settledBpm / 60.0;
    }

private:
    // The fitted line uses all dates so endpoint jitter cannot set the rate.
    bool fitConsecutive (const double* dates, int n, double tolerance) noexcept
    {
        const double mid = 0.5 * (n - 1);
        double sum = 0.0, slope = 0.0, norm = 0.0;
        for (int i = 0; i < n; ++i)
        {
            const double x = i - mid;
            sum += dates[i];
            slope += x * dates[i];
            norm += x * x;
        }
        const double bar = slope / norm;
        if (bar < kShortestBar || bar > 240.0 / 50.0)
            return false;
        const double origin = sum / n - mid * bar;
        for (int i = 0; i < n; ++i)
            if (std::abs (dates[i] - origin - i * bar) > tolerance * bar)
                return false;
        originSeconds = origin;
        settledBpm = static_cast<float> (240.0 / bar);
        return true;
    }

    // A weak passing note can spoil the full history. Only use the latest
    // six prominent changes when they describe consecutive bars to within
    // an eighth of a quarter. Dense runs are not evidence of bar length.
    void tryRecentBars() noexcept
    {
        double dates[kEarlyChanges];
        int n = 0;
        for (int i = 0; i < std::min (count, kLeastChanges); ++i)
        {
            const int j = (write + kKeep - 1 - i) % kKeep;
            if (w[j] <= 0.5f)
                continue;
            dates[kEarlyChanges - 1 - n] = at[j];
            ++n;
            if (n == kEarlyChanges)
            {
                // Weak events do not renew the two-bar lease.
                const double elapsed = absPos / sampleRate - dates[n - 1];
                const double meanBar = (dates[n - 1] - dates[0]) / (n - 1);
                if (elapsed <= 2.0 * meanBar && fitConsecutive (dates, n, 1.0 / 32.0))
                    settledR = coherenceAt (static_cast<float> (240.0 / settledBpm), dates, n);
                return;
            }
        }
    }

    float coherenceAt (float bar) const noexcept
    {
        return coherenceAt (bar, at, count, w);
    }

    static float coherenceAt (float bar, const double* dates, int n,
                              const float* weights = nullptr) noexcept
    {
        if (bar <= 0.0f)
            return 0.0f;
        double re = 0.0, im = 0.0, sum = 0.0;
        for (int k = 0; k < n; ++k)
        {
            const double ph = kTwoPi * dates[k] / static_cast<double> (bar);
            const double wk = weights ? static_cast<double> (weights[k]) : 1.0;
            re += wk * std::cos (ph);
            im += wk * std::sin (ph);
            sum += wk;
        }
        if (sum <= 0.0)
            return 0.0f;
        return static_cast<float> (std::sqrt (re * re + im * im) / sum);
    }

    static constexpr double kTwoPi = 6.283185307179586;
    /** A bar at four four, from 200 BPM down to 50. */
    static constexpr float kShortestBar = 1.20f;
    static constexpr float kBarStep = 0.002f;
    static constexpr int   kCandidates = 1800;
    /** How much of the sweep one audio callback pays for. A full sweep is then
        about a third of a second, which is far faster than the harmony can
        change its mind and slow enough to disappear into the callback. */
    static constexpr int   kPerBlock = 32;
    /** Changes kept. Two minutes at a chord a bar, which is long enough to
        measure and short enough that a song which really changes tempo is not
        held back by what it was doing at the top. */
    static constexpr int   kKeep = 64;
    static constexpr int   kEarlyChanges = 6;
    /** Irregular and skipped changes need the full period search. */
    static constexpr int   kLeastChanges = 8;
    static constexpr float kPhaseConfidence = 0.80f;
    /** Below this the changes are not on a period at all. Measured: the cases
        that work sit at 0.89 and above, the human-timing case at 0.46, and the
        two that cannot work below 0.35. */
    static constexpr float kCoherentEnough = 0.42f;
    static constexpr float kCloseEnough = 0.95f;

    double sampleRate = 48000.0;
    bool prepared = false;
    double at[kKeep] {};
    float  w[kKeep] {};
    int    count = 0;
    int    write = 0;
    std::int64_t absPos = 0;

    int   scan = 0;
    float runR = 0.0f, runBar = 0.0f;
    float runBarScore = 0.0f;
    float bestR = 0.0f, bestBar = 0.0f;
    float settledBpm = 0.0f, settledR = 0.0f;
    double originSeconds = 0.0, lastChangeSeconds = -1.0;
};

} // namespace vp
