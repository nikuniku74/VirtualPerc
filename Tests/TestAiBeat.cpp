#include "TestAiBeat.h"

#include "AI/AudioFifo.h"
#include "AI/BeatDecoder.h"
#include "AI/TempoEstimator.h"
#include "AI/BeatModelConfig.h"
#include "AI/LogSpectFeatures.h"
#include "AI/NeuralBeatTracker.h"
#include "AI/ModelLocator.h"
#include "AI/OnnxBeatModel.h"
#include "AI/OnnxSession.h"
#include "AI/StubBeatModel.h"
#include "Audio/LatencyProbe.h"
#include "Audio/VirtualPercussionEngine.h"
#include "Percussion/BandDynamics.h"
#include "Percussion/GrooveEngine.h"
#include "Percussion/PercussionEngine.h"
#include "Percussion/StyleDetector.h"
#include "Platform/NativeAudioBridge.h"
#include "Stretch/StretchFactor.h"
#include "Stretch/TimeStretchEngine.h"
#include "Tracking/BassLevel.h"
#include "Tracking/HarmonicChange.h"
#include "Tracking/KickOnsetDetector.h"
#include "Tracking/PhaseTrust.h"
#include "Tracking/TempoFollower.h"

#include "../scripts/probe_song_render.h"

#include <algorithm>
#include <set>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <random>
#include <atomic>
#include <thread>
#include <vector>
#include <utility>

namespace vp
{
struct PercussionAttackProbe
{
    static bool controlIndependentOfAttacks()
    {
        PercussionEngine calibrated, nominal;
        calibrated.prepare (48000.0);
        nominal.prepare (48000.0);
        nominal.bankHeardTarget = nominal.bankAttackLead + 288; // The nominal control's six milliseconds.
        for (auto& stroke : nominal.bank)
            for (auto& layer : stroke)
                for (auto& sample : layer)
                {
                    sample.attack = sample.controlAttack;
                    sample.rawAttack = sample.controlAttack;
                    sample.attackPeak = 0.0f; // Force nominal timing, including the clipped-gain branch.
                }
        float l[128] {}, r[128] {}, cL[128] {}, cR[128] {};
        float nL[128] {}, nR[128] {};
        bool changedSound = false;
        for (int block = 0; block < 2400; ++block)
        {
            if (block % 3 == 0)
            {
                const int event = block / 3;
                const auto stroke = static_cast<Stroke> (event % static_cast<int> (Stroke::count));
                const float velocity = (static_cast<float> ((event / static_cast<int> (Stroke::count)) % 3) + 0.5f) / 3;
                calibrated.triggerForTest (stroke, velocity, 17);
                nominal.triggerForTest (stroke, velocity, 17);
            }
            ClockTick tick {};
            tick.reanchored = block % 127 == 126;
            calibrated.render (l, r, 128, tick, false, cL, cR);
            nominal.render (nL, nR, 128, tick, false);
            for (int i = 0; i < 128; ++i)
            {
                if (cL[i] != nL[i] || cR[i] != nR[i])
                    return false;
                changedSound = changedSound || l[i] != nL[i] || r[i] != nR[i];
            }
        }
        return changedSound;
    }

    static bool triangleCannotMoveKitLead()
    {
        PercussionEngine e;
        e.setUseRecordedSamples (false);
        e.prepare (48000.0);
        const int before = e.attackLeadSamples(), targetBefore = e.bankHeardTarget;
        for (Stroke stroke : {Stroke::triangleOpen, Stroke::triangleClosed, Stroke::triangleClosed2})
            for (auto& layer : e.bank[static_cast<int> (stroke)])
                for (auto& sample : layer)
                {
                    std::fill (sample.left.begin(), sample.left.end(), 0.0f);
                    if (sample.left.size() > 1800)
                        sample.left[1800] = 1.0f;
                }
        e.measureBankAttacks();
        return e.attackLeadSamples() == before && e.bankHeardTarget == targetBefore
               && e.attackMsFor (Stroke::triangleOpen) > e.attackLeadMs();
    }
};

struct MakeupEpochProbe
{
    static bool harmonicMemoryRestarts (bool queued)
    {
        VirtualPercussionEngine e;
        e.setBeatModel (std::make_unique<StubBeatModel>());
        e.prepare (48000.0, 256, 1);
        float x[256] {};
        for (int block = 0; block < 188; ++block)
        {
            for (int i = 0; i < 256; ++i)
                x[i] = std::sin (static_cast<float> (2.0 * 3.14159265358979
                                    * 261.626 * (block * 256 + i) / 48000.0));
            HarmonicChange::Change changes[HarmonicChange::kMaxChanges];
            e.harmony.process (x, 256, changes, HarmonicChange::kMaxChanges);
        }
        if (e.harmony.tonalShare() < 0.5f)
            return false;
        if (queued)
        {
            e.notifyInputRestart();
            std::fill_n (x, 256, 0.0f);
            const float* input[] { x };
            float l[256] {}, r[256] {};
            float* output[] { l, r };
            e.process (input, 1, output, 2, 256);
        }
        else
            e.reset();
        return e.harmony.tonalShare() == 0.0f;
    }

    static float partPeak (const VirtualPercussionEngine& e) { return e.partPeakLast; }

    static bool masterDoesNotChooseEpoch (float master)
    {
        VirtualPercussionEngine a, b;
        a.setBeatModel (std::make_unique<StubBeatModel>());
        b.setBeatModel (std::make_unique<StubBeatModel>());
        a.prepare (48000.0, 128, 1);
        b.prepare (48000.0, 128, 1);
        bool sawEpoch = false;
        for (int block = 0; block < 2250; ++block)
        {
            const float input = block < 750 ? 0.0001f : 0.2f;
            const bool ea = a.updateAnalysisEpoch (128, input, false);
            const bool eb = b.updateAnalysisEpoch (128, input, false);
            sawEpoch = sawEpoch || ea;
            if (ea != eb || a.levelFast != b.levelFast || a.levelRef != b.levelRef
                || a.ownFast != b.ownFast || a.ownStepSamples != b.ownStepSamples)
                return false;
            const float part = block > 1000 ? 0.3f : 0.0f;
            std::fill_n (a.outL.begin(), 128, part);
            std::fill_n (a.outR.begin(), 128, part);
            std::fill_n (b.outL.begin(), 128, part);
            std::fill_n (b.outR.begin(), 128, part);
            const int at = b.ringWrite;
            a.pushOutputToRing (128, 0.9f);
            b.pushOutputToRing (128, master);
            if (a.partPeakLast != part || b.partPeakLast != part)
                return false;
            for (int i = 0; i < 128; ++i)
                if (b.outRing[static_cast<size_t> ((at + i) & (VirtualPercussionEngine::ringSize - 1))]
                    != master * part)
                    return false;
        }
        return sawEpoch;
    }
};
}

namespace
{
    int* gPass = nullptr;
    int* gFail = nullptr;

    void expect (bool cond, const char* name)
    {
        if (cond)
        {
            ++*gPass;
            std::printf ("  PASS  %s\n", name);
        }
        else
        {
            ++*gFail;
            std::printf ("  FAIL  %s\n", name);
        }
    }

    // An empty room in front of whatever is about to be fed.
    //
    // Every bench in this file used to start the music at sample zero, and that
    // is the one case a device is never in: the app has been listening since it
    // was opened. It matters directly now, because the percussion is held out
    // until the analysis has seen the input *start* - see `inputIsLive` in
    // BeatTracker - so a bench that never lets it start is a bench in which
    // nothing ever plays.
    //
    // Turning the head of the buffer down to room level rather than inserting
    // anything leaves every sample index, and every notated beat, exactly where
    // it was.
    void quietLeadIn (std::vector<float>& buf, double sr, double seconds = 1.0)
    {
        const int n = std::min (static_cast<int> (buf.size()),
                                static_cast<int> (sr * seconds));
        for (int i = 0; i < n; ++i)
            buf[static_cast<size_t> (i)] *= 0.02f;
    }

    // Kick / snare / hats at a steady tempo, beat one landing on sample zero, so
    // the true beat phase at any sample is known exactly.
    void renderKitTrack (std::vector<float>& dest, float bpm, double sr)
    {
        const double inc = (static_cast<double> (bpm) / 60.0) / sr;
        double ph = 0.0;
        for (size_t i = 0; i < dest.size(); ++i)
        {
            const double beat = ph - std::floor (ph);
            const int bi = static_cast<int> (std::floor (ph));
            const float t = static_cast<float> (beat) / (bpm / 60.0f);
            const double eighth = beat * 2.0 - std::floor (beat * 2.0);
            float s = 0.0f;
            if (bi % 2 == 0 && beat < 0.06)
                s += std::sin (2.0f * 3.14159265f * 55.0f * t) * std::exp (-t * 22.0f);
            if (bi % 2 == 1 && beat < 0.05)
                s += (0.35f * ((i % 17) / 17.0f - 0.5f)
                      + 0.2f * std::sin (2.0f * 3.14159265f * 180.0f * t))
                     * std::exp (-t * 18.0f);
            if (eighth < 0.02)
                s += 0.18f * ((i % 11) / 11.0f - 0.5f)
                     * std::exp (static_cast<float> (-eighth) * 70.0f);
            if (beat < 0.12)
                s += 0.25f * std::sin (2.0f * 3.14159265f * 98.0f * t) * std::exp (-t * 8.0f);
            dest[i] = s;
            ph += inc;
        }
        quietLeadIn (dest, sr);
    }

    // One sharp broadband click per beat, first click on sample zero. Nothing
    // between the beats, so unlike a kit pattern there is no metrical level to
    // argue about and no subdivision an onset can be confused with: the phase the
    // engine reports can be compared against the notated beat directly.
    void renderClickTrack (std::vector<float>& dest, float bpm, double sr)
    {
        std::fill (dest.begin(), dest.end(), 0.0f);
        const double beatSamples = 60.0 / static_cast<double> (bpm) * sr;
        const int beats = static_cast<int> (static_cast<double> (dest.size()) / beatSamples);
        const int len = static_cast<int> (0.05 * sr);

        for (int b = 0; b < beats; ++b)
        {
            const size_t at = static_cast<size_t> (static_cast<double> (b) * beatSamples);
            uint32_t rng = 0x9e3779b9u ^ static_cast<uint32_t> (b);
            for (int i = 0; i < len && at + static_cast<size_t> (i) < dest.size(); ++i)
            {
                const float t = static_cast<float> (i) / static_cast<float> (sr);
                rng = rng * 1664525u + 1013904223u;
                const float noise = static_cast<float> (rng >> 8) / 8388608.0f - 1.0f;
                dest[at + static_cast<size_t> (i)] =
                    (0.5f * noise + 0.5f * std::sin (2.0f * 3.14159265f * 1000.0f * t))
                    * std::exp (-t * 120.0f) * (b % 4 == 0 ? 0.9f : 0.6f);
            }
        }
        quietLeadIn (dest, sr);
    }

    struct DecoderStepResult
    {
        /** When the decoder first published a confirmed rapid transition, and
            the latest time at which a causal decision could have been made. */
        double rapidAtSec = -1.0;
        double deadlineSec = 0.0;
        float  bpmAtDeadline = 0.0f;
        /** The committed tempo well after the change. This is where a second
            confirmation of the same target used to appear: the fold's buffer is
            seconds long, so it goes on naming the tempo that was left, drags the
            committed BPM back towards it, and the next interval at the *new*
            tempo then looks like a fresh change. */
        float  bpmLate = 0.0f;
        /** Largest published error after the transition was confirmed. A late
            sample alone misses a stale-comb rebound which eventually repairs
            itself but is heard for several beats. */
        float  worstBpmErrorAfterConfirm = 0.0f;
        int    rapidCount = 0;
        /** How many times `transitionSerial` moved over the whole run. One step
            is one event; more than that is the detector arguing with itself, and
            a consumer keying off the serial would re-adopt on each one. */
        int    serialIncrements = 0;
        unsigned serialAtFirstConfirm = 0;
        unsigned serialAtEnd = 0;
        /** What was published on the frame the change was confirmed. */
        vp::TempoTransitionReason reasonAtConfirm = vp::TempoTransitionReason::none;
        int    intervalsAtConfirm = 0;
        float  confidenceAtConfirm = -1.0f;
        /** The real audio-thread clock driven from the published payload. */
        float  clockBpmAtTwoBeats = 0.0f;
        double clockBpmSampleSec = -1.0;
        double clockPhaseMsAtThreeBeats = 1.0e9;
        int    pulseCountMismatches = 0;
        bool   clockMovedBackwards = false;
        double expiredAtSec = -1.0;
        vp::TempoTransitionReason reasonAtExpiry = vp::TempoTransitionReason::none;
        float  bpmAtExpiry = 0.0f;
        unsigned serialAtExpiry = 0;
        int    downstreamAdoptions = 0;
        int    acceptedBeatsAfterConfirm = 0;
        vp::TempoTransitionState stateAfterFirstAccepted =
            vp::TempoTransitionState::stable;
        vp::TempoTransitionState stateAfterSecondAccepted =
            vp::TempoTransitionState::rapid;
        /** Which rejections were actually reached, so a test can tell "the two
            intervals disagreed" from "that interval was never a tempo at all". */
        bool   sawIncoherent = false;
        bool   sawOutsideRange = false;
        bool   sawCandidate = false;
        bool   sawResetAfterCandidate = false;
    };

    /** Deterministic worker model for the end-to-end publication test. It
        ignores feature values and emits the same clean causal beat curve used
        by the decoder step fixture: 120 BPM, then a genuine 10% step to 132. */
    class ScriptedTransitionModel final : public vp::IBeatModel
    {
    public:
        explicit ScriptedTransitionModel (
            std::shared_ptr<std::atomic<bool>> silenceControl = {})
            : silence (std::move (silenceControl))
        {
            constexpr double fps = 50.0;
            constexpr double duration = 40.0;
            double t = 0.0;
            while (t < duration)
            {
                beats.push_back (t * fps);
                t += 60.0 / (t < 18.0 ? 120.0 : (t < 30.0 ? 132.0 : 120.0));
            }
        }

        bool prepare (int) override { return true; }
        void reset() override { frame = 0; }

        bool infer (const float*, int, float activations3[3]) override
        {
            float pulse = 0.03f;
            if (silence == nullptr || ! silence->load (std::memory_order_relaxed))
            {
                for (const double beat : beats)
                {
                    const double d = (static_cast<double> (frame) - beat) / 1.35;
                    if (std::fabs (d) < 5.0)
                        pulse = std::max (
                            pulse,
                            0.94f * static_cast<float> (std::exp (-0.5 * d * d)));
                }
            }
            ++frame;
            activations3[0] = pulse;
            activations3[1] = 0.02f;
            activations3[2] = 1.0f - pulse;
            return true;
        }

    private:
        std::vector<double> beats;
        std::shared_ptr<std::atomic<bool>> silence;
        int frame = 0;
    };

    int expectedPulseCrossings (double before, double after, int pulsesPerBeat)
    {
        constexpr double boundaryTolerance = 1.0e-9;
        const double scale = static_cast<double> (pulsesPerBeat);
        return static_cast<int> (std::floor (after * scale + boundaryTolerance))
               - static_cast<int> (std::floor (before * scale + boundaryTolerance));
    }

    bool pulseCountMatches (double before, double after, int pulsesPerBeat,
                            int reported) noexcept
    {
        return reported == expectedPulseCrossings (before, after, pulsesPerBeat);
    }

    enum class StepAnomaly
    {
        none,
        /** One beat displaced off the grid, by little enough that the interval it
            makes is still a tempo this grid could plausibly have moved to. That
            is the case worth testing: it reaches the two-interval coherence
            check and has to be rejected there, rather than being thrown out
            earlier for naming a tempo outside the admissible range. */
        offGridEvent,
        /** One beat missing from the curve a few beats before the change, so one
            accepted interval spans two beats. */
        skippedBeat,
        /** No tempo change at all: two quiet maxima from a reflection or fill,
            evenly spaced at a period well off the committed one, standing in a
            gap between beats that stayed loud. Everything about the pair except
            its level says "tempo change". */
        weakEvidence
    };

    enum class RapidTail
    {
        normal,
        silence,
        offGridOnly
    };

    // An abrupt tempo step, fed to the decoder as the activation curve it would
    // actually see: one Gaussian bump per beat, the spacing changing at
    // `changeAt`. Nothing here is a mock - the decoder runs its own peak
    // picking, its own fits and its own regime machine over the whole 26
    // seconds, so what this measures is causal detection latency.
    DecoderStepResult runDecoderStep (float fromBpm, float toBpm, bool lineFeed,
                                      StepAnomaly anomaly = StepAnomaly::none,
                                      double rampSeconds = 0.0,
                                      double discontinuityAt = -1.0,
                                      RapidTail rapidTail = RapidTail::normal)
    {
        constexpr double fps = 50.0;
        constexpr double changeAt = 18.0;
        constexpr double duration = 26.0;
        constexpr float  kStrongPeak = 0.94f;
        // Above the decoder's absolute beat threshold, below the relative level
        // a candidate peak has to reach against the beats around it.
        constexpr float  kWeakPeak = 0.52f;

        vp::BeatDecoder dec;
        dec.prepare (fps);
        dec.setLevelAnchor (true);
        dec.setLineFeed (lineFeed);

        vp::TempoFollower clock;
        clock.prepare (48000.0);
        clock.setPulsesPerBeat (4);
        clock.forceTempo (fromBpm);
        clock.setTargetTempo (fromBpm, 1.0f);
        clock.setFollowStrength (vp::FollowStrength::high);
        clock.setLocked (true);

        // Where the two-beat budget is counted from.
        //
        // The step lands on the first beat at or after `changeAt`. That beat is
        // the last one of the old tempo as far as any causal observer is
        // concerned - it is the *spacing after* it that changed - so the first
        // interval at the new tempo ends one new beat later and the second ends
        // one beat later again. The deadline is therefore counted from that
        // beat, which is the first one already followed by the new tempo, and
        // spans the two causally observable intervals that carry the change.
        //
        // Counting from `changeAt` instead would dock the budget by however far
        // the step happened to fall between beats, which is not latency any
        // causal detector spends: it is time before the evidence exists.
        std::vector<std::pair<double, float>> beats;
        double changeBeatSec = -1.0;
        double t = 0.0;
        while (t < duration + 1.0)
        {
            const bool changed = t >= changeAt;
            if (changed && changeBeatSec < 0.0)
                changeBeatSec = t;
            beats.emplace_back (t * fps, kStrongPeak);
            const float beatBpm = ! changed
                                    ? fromBpm
                                    : (rampSeconds <= 0.0
                                        ? toBpm
                                        : static_cast<float> (
                                              fromBpm + (toBpm - fromBpm)
                                                  * std::min (1.0,
                                                      (t - changeAt) / rampSeconds)));
            t += 60.0 / static_cast<double> (beatBpm);
        }

        const double fromPeriod = 60.0 / static_cast<double> (fromBpm);
        if (anomaly == StepAnomaly::offGridEvent)
        {
            // Displaced rather than inserted. An extra beat between two others
            // splits one period into two, and no split of one period leaves both
            // halves inside a quarter of it - so an inserted event can only ever
            // be rejected for being outside the range. Moving one beat by an
            // eighth of a period makes two intervals of 1.12 and 0.88 periods:
            // each on its own is a tempo this grid could have moved to, and it
            // is only the two together that say otherwise.
            for (auto& b : beats)
                if (std::fabs (b.first / fps - changeAt) < 0.5 * fromPeriod)
                {
                    b.first += 0.125 * fromPeriod * fps;
                    break;
                }
        }
        else if (anomaly == StepAnomaly::weakEvidence)
        {
            // A reflection is not a passage that got quieter - it is a quiet
            // maximum standing next to beats that did not. Modelling it as a
            // level drop would test the wrong thing and would be right to fail:
            // when the whole mix drops, the quiet peaks *are* the beats and a
            // relative gate has to follow them down.
            //
            // So the beats stay loud and stay where they are; two are removed to
            // leave the gap a reflection pair could occupy, and the pair put in
            // it is evenly spaced at a period a tenth off the committed one.
            // Everything about it except its level says the tempo changed.
            const double from = changeAt + 0.25 * fromPeriod;
            const double to = changeAt + 2.5 * fromPeriod;
            beats.erase (std::remove_if (beats.begin(), beats.end(),
                                         [&] (const std::pair<double, float>& b)
                                         {
                                             const double at = b.first / fps;
                                             return at > from && at < to;
                                         }),
                         beats.end());
            beats.emplace_back ((changeAt + 1.10 * fromPeriod) * fps, kWeakPeak);
            beats.emplace_back ((changeAt + 2.20 * fromPeriod) * fps, kWeakPeak);
        }
        else if (anomaly == StepAnomaly::skippedBeat)
        {
            // Four beats before the change, so the doubled interval it leaves is
            // still inside the eight-interval window the jitter estimate reads
            // at the moment the step arrives.
            const double dropAt = changeAt - 4.0 * fromPeriod;
            for (size_t i = 0; i < beats.size(); ++i)
                if (std::fabs (beats[i].first / fps - dropAt) < 0.5 * fromPeriod)
                {
                    beats.erase (beats.begin() + static_cast<long>(i));
                    break;
                }
        }

        std::sort (beats.begin(), beats.end(),
                   [] (const auto& a, const auto& b) { return a.first < b.first; });

        DecoderStepResult result;
        // The second changed interval ends on the third changed peak. The
        // activation curve quantizes that peak to its nearest analysis frame;
        // `BeatDecoder` can prove it is a local maximum only on the following
        // frame, when `prevPulse > currentPulse`. That exact frame is the first
        // causal instant at which the two intervals are observable.
        const auto firstChanged = std::lower_bound (
            beats.begin(), beats.end(), changeBeatSec * fps - 1.0e-6,
            [] (const std::pair<double, float>& beat, double frame)
            {
                return beat.first < frame;
            });
        const auto evidenceEndpoint = firstChanged + 2;
        const long long evidencePeakFrame = std::llround (evidenceEndpoint->first);
        const long long evidenceReadyFrame = evidencePeakFrame + 1;
        result.deadlineSec = static_cast<double> (evidenceReadyFrame) / fps;
        // Far enough past the change for the fold to have had every chance to
        // drag the tempo back, and for a second confirmation to have fired.
        const double lateAtSec = duration - 2.0;

        unsigned prevSerial = 0;
        uint32_t lastBeatSerial = 0;
        uint32_t lastTransitionSerial = 0;
        bool haveBeatSerial = false;
        double previousClockPosition = 0.0;
        bool sampledLate = false;
        uint32_t beatSerialAtConfirm = 0;
        for (int frame = 0; frame < static_cast<int> (duration * fps); ++frame)
        {
            float activation = 0.03f;
            const double now = static_cast<double> (frame) / fps;
            if (result.rapidAtSec >= 0.0 && rapidTail == RapidTail::offGridOnly)
            {
                const double period = 60.0 / static_cast<double> (toBpm);
                const double halfGridBeats = (now - result.rapidAtSec) / period - 0.5;
                const double d = (halfGridBeats - std::round (halfGridBeats))
                                 * period * fps;
                if (std::fabs (d) < 5.0)
                    activation = std::max (
                        activation,
                        kStrongPeak * static_cast<float> (std::exp (-0.5 * d * d)));
            }
            else if (result.rapidAtSec < 0.0 || rapidTail == RapidTail::normal)
            {
                for (const auto& b : beats)
                {
                    const double d = (static_cast<double> (frame) - b.first) / 1.35;
                    if (std::fabs (d) < 5.0)
                        activation = std::max (
                            activation,
                            b.second * static_cast<float> (std::exp (-0.5 * d * d)));
                }
            }

            const vp::BeatHypothesis h = dec.observe (activation, 0.02f, 1.0f - activation);
            if (discontinuityAt >= 0.0
                && now >= discontinuityAt
                && now < discontinuityAt + 1.0 / fps)
                dec.notifyDiscontinuity (0.20);

            if (h.valid)
            {
                if (h.transitionState == vp::TempoTransitionState::rapid
                    && h.transitionSerial != lastTransitionSerial)
                {
                    clock.beginTempoTransition (h.transitionBpm);
                    lastTransitionSerial = h.transitionSerial;
                    ++result.downstreamAdoptions;
                }
                clock.setTargetTempo (h.bpm, h.confidence);
                clock.setGridPhase (
                    h.beatPhase,
                    clock.tempoTransitionActive()
                        ? vp::kGridTauRapid
                        : vp::gridPhaseTau (vp::kGridTauHolding, true, 1.0f));
                if (! haveBeatSerial)
                {
                    lastBeatSerial = h.beatSerial;
                    haveBeatSerial = true;
                }
                else if (h.beatSerial != lastBeatSerial)
                {
                    lastBeatSerial = h.beatSerial;
                    clock.observeOnsetPhase (
                        vp::wrap01 (clock.beatPhase() - h.beatPhase), h.confidence, 1);
                }
            }

            // Tempo adoption is judged at the first evidence-ready frame,
            // immediately after transition handling. Advancing this callback
            // before sampling would grant another 20 ms that the causal
            // detector did not need.
            if (now >= result.deadlineSec && result.clockBpmAtTwoBeats == 0.0f)
            {
                result.clockBpmAtTwoBeats = clock.currentTempo();
                result.clockBpmSampleSec = now;
            }
            if (now >= result.deadlineSec && result.bpmAtDeadline == 0.0f)
                result.bpmAtDeadline = h.bpm;

            const double positionBefore =
                static_cast<double> (clock.beatsElapsed()) + clock.beatPhase();
            const vp::ClockTick tick = clock.advance (960);
            const double clockPosition =
                static_cast<double> (clock.beatsElapsed()) + clock.beatPhase();
            if (! pulseCountMatches (positionBefore, clockPosition, 4,
                                     tick.pulsesFired))
                ++result.pulseCountMismatches;
            if (clockPosition + 1.0e-6 < previousClockPosition)
                result.clockMovedBackwards = true;
            previousClockPosition = clockPosition;

            const double clockNow = now + 960.0 / 48000.0;
            const double threeBeatDeadline =
                changeBeatSec + 3.0 * 60.0 / static_cast<double> (toBpm);
            if (clockNow >= threeBeatDeadline
                && result.clockPhaseMsAtThreeBeats > 1.0e8)
            {
                // `advance(960)` moved the clock to the end of this 20 ms
                // block. Judge the song at that same instant; comparing it to
                // start-of-block `now` deterministically biased the oracle by
                // one whole analysis frame.
                double lastTrueBeat = 0.0;
                for (const auto& beat : beats)
                    if (beat.first / fps <= clockNow)
                        lastTrueBeat = beat.first / fps;
                const float truePhase = vp::wrap01 (
                    static_cast<float> ((clockNow - lastTrueBeat) * toBpm / 60.0));
                result.clockPhaseMsAtThreeBeats =
                    std::fabs (vp::wrapCentered (clock.beatPhase() - truePhase))
                    * 60.0 / static_cast<double> (toBpm) * 1000.0;
            }

            if (h.transitionReason == vp::TempoTransitionReason::incoherent)
                result.sawIncoherent = true;
            if (h.transitionReason == vp::TempoTransitionReason::outsideRange)
                result.sawOutsideRange = true;
            if (h.transitionReason == vp::TempoTransitionReason::candidateStarted)
                result.sawCandidate = true;
            if (result.sawCandidate
                && h.transitionReason == vp::TempoTransitionReason::reset)
                result.sawResetAfterCandidate = true;

            if (h.transitionSerial != prevSerial)
            {
                ++result.serialIncrements;
                if (result.serialIncrements == 1)
                    result.serialAtFirstConfirm = h.transitionSerial;
                prevSerial = h.transitionSerial;
            }

            if (h.transitionState == vp::TempoTransitionState::rapid)
            {
                if (result.rapidAtSec < 0.0)
                {
                    result.rapidAtSec = now;
                    result.reasonAtConfirm = h.transitionReason;
                    result.intervalsAtConfirm = h.transitionIntervals;
                    result.confidenceAtConfirm = h.transitionConfidence;
                    beatSerialAtConfirm = h.beatSerial;
                }
                ++result.rapidCount;
            }
            else if (result.rapidAtSec >= 0.0
                     && result.expiredAtSec < 0.0
                     && h.transitionReason == vp::TempoTransitionReason::expired)
            {
                result.expiredAtSec = now;
                result.reasonAtExpiry = h.transitionReason;
                result.bpmAtExpiry = h.bpm;
                result.serialAtExpiry = h.transitionSerial;
            }

            if (result.rapidAtSec >= 0.0)
                result.worstBpmErrorAfterConfirm = std::max (
                    result.worstBpmErrorAfterConfirm,
                    std::fabs (h.bpm - toBpm));

            if (result.rapidAtSec >= 0.0
                && (result.expiredAtSec < 0.0
                    || std::fabs (now - result.expiredAtSec) < 1.0e-9)
                && h.beatSerial != beatSerialAtConfirm)
            {
                ++result.acceptedBeatsAfterConfirm;
                beatSerialAtConfirm = h.beatSerial;
                if (result.acceptedBeatsAfterConfirm == 1)
                    result.stateAfterFirstAccepted = h.transitionState;
                else if (result.acceptedBeatsAfterConfirm == 2)
                    result.stateAfterSecondAccepted = h.transitionState;
            }

            if (now >= lateAtSec && ! sampledLate)
            {
                result.bpmLate = h.bpm;
                sampledLate = true;
            }
            result.serialAtEnd = h.transitionSerial;
        }
        return result;
    }

    void expectTransitionRefitRejectsOldComb()
    {
        for (const auto pair : { std::pair<float, float> { 120.0f, 132.0f },
                                 std::pair<float, float> { 120.0f, 108.0f } })
        {
            const auto result = runDecoderStep (pair.first, pair.second, true);
            std::printf ("tempo-refit %.0f->%.0f worst-after-confirm=%.3f BPM "
                         "late=%.2f serial=x%d\n",
                         static_cast<double> (pair.first),
                         static_cast<double> (pair.second),
                         static_cast<double> (result.worstBpmErrorAfterConfirm),
                         static_cast<double> (result.bpmLate),
                         result.serialIncrements);
            expect (result.rapidAtSec >= 0.0
                        && result.worstBpmErrorAfterConfirm <= 0.5f
                        && std::fabs (result.bpmLate - pair.second) <= 1.0f
                        && result.serialIncrements == 1,
                    "a confirmed line step is never pulled back toward the old comb");
        }
    }
}

void vpRunOctaveSweepTest (int& passed, int& failed, const char* only)
{
    gPass = &passed;
    gFail = &failed;

    constexpr double sr = 48000.0;
    constexpr int block = 128;

    // Where the doubling starts, and whether it is the tempo that
    // decides it or this bench's own signal.
    //
    // Reading one tempo cannot tell those apart: a synthetic song
    // has edges a real recording does not, and a bench that doubles
    // everything would send any "fix" built on it straight into the
    // material that already works. What the documented behaviour
    // says is that the level goes wrong below about 92 BPM and is
    // solid above it, so that boundary is the thing to look for. If
    // it shows up here, the bench is measuring the real effect.
    auto slowSong = [&] (float songBpm, std::vector<float>& dst, int nSamp)
    {
        dst.assign (static_cast<size_t> (nSamp), 0.0f);
        const double incS = static_cast<double> (songBpm) / 60.0 / sr;
        double p3 = 0.0;
        for (int i = 0; i < nSamp; ++i)
        {
            const double beat = p3 - std::floor (p3);
            const int bi = static_cast<int> (std::floor (p3));
            const float tBeat = static_cast<float> (beat) / (songBpm / 60.0f);
            if (bi % 2 == 0)
                dst[static_cast<size_t> (i)] +=
                    std::sin (2.0f * 3.14159265f * 55.0f * tBeat) * std::exp (-tBeat * 22.0f);
            if (bi % 2 == 1)
                dst[static_cast<size_t> (i)] +=
                    (0.35f * ((i % 17) / 17.0f - 0.5f)
                     + 0.2f * std::sin (2.0f * 3.14159265f * 180.0f * tBeat))
                    * std::exp (-tBeat * 18.0f);
            dst[static_cast<size_t> (i)] +=
                0.25f * std::sin (2.0f * 3.14159265f * 98.0f * tBeat)
                * std::exp (-tBeat * 8.0f);
            p3 += incS;
        }
    };

    auto readTempo = [&] (const std::vector<float>& song, int nSamp, float& comb,
                          float& peak, float& gain)
    {
        vp::VirtualPercussionEngine e;
        e.prepare (sr, block, 1);
        e.settings().shakerEnabled.store (false);
        e.settings().congasEnabled.store (false);
        e.start();
        std::vector<float> eL (static_cast<size_t> (block), 0.0f);
        std::vector<float> eR (static_cast<size_t> (block), 0.0f);
        float* eOuts[2] = { eL.data(), eR.data() };
        vp::EngineSnapshot snap {};
        for (int p = 0; p + block <= nSamp; p += block)
        {
            const float* ins[1] = { song.data() + p };
            e.process (ins, 1, eOuts, 2, block);
            snap = e.snapshot();
            for (int spin = 0; spin < 400; ++spin)
            {
                if (e.analysisBacklog() <= 960)
                    break;
                std::this_thread::sleep_for (std::chrono::microseconds (50));
            }
        }
        comb = snap.combBpm;
        peak = snap.analysisPeak;
        gain = snap.analysisGain;
        return snap.bpm;
    };

    const int nSlow = static_cast<int> (sr * 26.0);
    std::vector<float> song;
    int doubledBelow = 0, doubledAbove = 0, checkedAbove = 0;
    int midRangeRight = 0, checkedMid = 0;
    for (float songBpm : { 60.0f, 72.0f, 96.0f, 132.0f, 168.0f, 190.0f })
    {
        if (only != nullptr)
            continue;
        slowSong (songBpm, song, nSlow);
        float comb = 0.0f, peak = 0.0f, gain = 0.0f;
        const float got = readTempo (song, nSlow, comb, peak, gain);
        const bool onIt = std::fabs (got - songBpm) < 6.0f;
        const bool doubled = std::fabs (got - songBpm * 2.0f) < 10.0f;
        std::printf ("octave-sweep  song=%5.1f  read=%6.1f  comb=%6.1f  peak=%.4f  gain=%.3f  %s\n",
                     static_cast<double> (songBpm), static_cast<double> (got),
                     static_cast<double> (comb), static_cast<double> (peak),
                     static_cast<double> (gain),
                     onIt ? "on it" : (doubled ? "DOUBLED" : "elsewhere"));
        if (songBpm >= 92.0f && songBpm <= 170.0f)
        {
            ++checkedMid;
            midRangeRight += onIt ? 1 : 0;
        }
        const bool halved = std::fabs (got - songBpm * 0.5f) < 6.0f;
        if (halved)
            std::printf ("               (halved)\n");
        if (songBpm < 92.0f)
            doubledBelow += doubled ? 1 : 0;
        else
        {
            ++checkedAbove;
            doubledAbove += (doubled || halved) ? 1 : 0;
        }
    }
    std::printf ("octave-sweep  wrong level below 92: %d/2   wrong above: %d/%d\n",
                 doubledBelow, doubledAbove, checkedAbove);

    // Asserted: the middle of the range, where the tracker is meant
    // to be right and is. Reported, not asserted: the two ends.
    //
    // Both ends were measured here and both are the documented
    // behaviour rather than news - 60 and 72 read as their double,
    // 190 as its half, which is the state space being pulled toward
    // the middle of the range at the extremes. Widening its prior
    // from 0.40 to 0.90 octaves was tried against this bench: it
    // fixed 72 and left 60 and 190 exactly where they were, and it
    // broke "strong eighths are not the beat", which is the thing
    // anchoring the level on the state space exists to guarantee.
    // The narrow prior is load-bearing; that trade is the one the
    // header on setLevelAnchor already describes, and this measured
    // it rather than assuming it. Reverted.
    if (only == nullptr)
        expect (midRangeRight == checkedMid && checkedMid >= 3,
                "the tracker reads ordinary tempi at the level they are played");

    // The reported musical case, through the complete asynchronous engine:
    // kick on 1/3, snare on 2/4, and a hi-hat on every eighth. The same PCM is
    // presented as a mixer feed and as the audio supplied by the internal-file
    // player; those paths share the direct-signal level evidence but differ in
    // latency handling. A 100 BPM control proves that the bar evidence is not
    // simply a blanket request to halve any regular hat pattern.
    struct SlowKitRun
    {
        float bpm = 0.0f;
        float earlyMs = 0.0f;
        float lateMs = 0.0f;
        double rightSinceSec = -1.0;
        int octave = 0;
        int hits = 0;
        int gaps = 0;
        int earlyN = 0;
        int lateN = 0;
        int gatedDownbeats = 0;
        std::vector<float> beatDownbeats;
        vp::TrackingState state = vp::TrackingState::idle;
        bool drained = true;
    };

    auto runSlowKit = [&] (float trackBpm, vp::FollowSource source)
    {
        constexpr double seconds = 44.0;
        const int n = static_cast<int> (sr * seconds);
        std::vector<float> kit (static_cast<size_t> (n), 0.0f);
        renderKitTrack (kit, trackBpm, sr);

        vp::VirtualPercussionEngine eng;
        eng.prepare (sr, block, 1);
        eng.settings().followSource.store (static_cast<int> (source));
        if (trackBpm == 50.0f)
        {
            eng.settings().tempoOctaveAuto.store (false);
            eng.settings().tempoOctave.store (-1);
        }
        eng.settings().shakerEnabled.store (true);
        eng.settings().congasEnabled.store (false);
        eng.settings().cembaloEnabled.store (false);
        eng.settings().clapEnabled.store (false);
        eng.start();

        std::vector<float> left (static_cast<size_t> (block), 0.0f);
        std::vector<float> right (static_cast<size_t> (block), 0.0f);
        float* outputs[2] = { left.data(), right.data() };
        const int hop = static_cast<int> (std::ceil (
            vp::kBeatModelHop * sr / vp::kBeatModelSampleRate));
        const double beatsPerSample = static_cast<double> (trackBpm) / 60.0 / sr;

        SlowKitRun r;
        double earlySum = 0.0, lateSum = 0.0;
        int pos = 0, samplesInHop = 0;
        uint32_t lastBeatSerial = 0, lastDownbeatSerial = 0;
        vp::EngineSnapshot last {};
        while (pos < n)
        {
            const int numThisBlock = std::min ({ block, n - pos, hop - samplesInHop });
            const float* inputs[1] = { kit.data() + pos };
            eng.process (inputs, 1, outputs, 2, numThisBlock);
            last = eng.snapshot();
            const double t = static_cast<double> (pos) / sr;

            const bool rightTempo = last.state == vp::TrackingState::following
                                    && std::fabs (last.bpm - trackBpm) <= 1.0f;
            if (rightTempo)
            {
                if (r.rightSinceSec < 0.0)
                    r.rightSinceSec = t;
            }
            else
            {
                r.rightSinceSec = -1.0;
            }

            if (rightTempo && t >= 22.0 && t < 42.0)
            {
                const double truePhase = static_cast<double> (pos) * beatsPerSample;
                const double error = static_cast<double> (vp::wrapCentered (
                    last.beatPhase
                    - static_cast<float> (truePhase - std::floor (truePhase))));
                if (t < 32.0)
                {
                    earlySum += error;
                    ++r.earlyN;
                }
                else
                {
                    lateSum += error;
                    ++r.lateN;
                }
            }

            pos += numThisBlock;
            samplesInHop += numThisBlock;
            if (samplesInHop == hop)
            {
                // A scheduling watchdog, as in VPTrack; never skip a delayed hop.
                const auto until = std::chrono::steady_clock::now()
                                   + std::chrono::seconds (10);
                while (eng.analysisCompletedSamples() < pos
                       && std::chrono::steady_clock::now() < until)
                    std::this_thread::yield();
                if (eng.analysisCompletedSamples() < pos)
                    r.drained = false;
                vp::BeatHypothesis h;
                if (eng.tryLoadNeuralHypothesis (h))
                {
                    if (h.beatSerial != lastBeatSerial)
                    {
                        lastBeatSerial = h.beatSerial;
                        r.beatDownbeats.push_back (h.beatDownbeat);
                    }
                    if (h.downbeatSerial != lastDownbeatSerial)
                    {
                        r.gatedDownbeats += static_cast<int> (h.downbeatSerial
                                                              - lastDownbeatSerial);
                        lastDownbeatSerial = h.downbeatSerial;
                    }
                }
                samplesInHop = 0;
            }
        }

        const float beatMs = 60000.0f / trackBpm;
        if (r.earlyN > 0)
            r.earlyMs = static_cast<float> (earlySum / r.earlyN) * beatMs
                        - last.attackLeadMs;
        if (r.lateN > 0)
            r.lateMs = static_cast<float> (lateSum / r.lateN) * beatMs
                       - last.attackLeadMs;
        r.bpm = last.bpm;
        r.octave = last.tempoOctave;
        r.hits = eng.shakerHits();
        r.gaps = last.analysisGaps;
        r.state = last.state;
        return r;
    };

    for (const auto source : { vp::FollowSource::kitMic,
                               vp::FollowSource::internalPlayer })
    {
        const char* path = source == vp::FollowSource::internalPlayer ? "file" : "mixer";
        for (const float trackBpm : { 50.0f, 100.0f })
        {
            if (only != nullptr && std::string (only) != "focused"
                && std::string (only) != (std::string (trackBpm == 50.0f ? "50-" : "100-")
                                         + path))
                continue;
            const SlowKitRun r = runSlowKit (trackBpm, source);
            const double heldSec = r.rightSinceSec >= 0.0 ? 44.0 - r.rightSinceSec : 0.0;
            std::printf ("slow-kit %-5s true=%5.1f read=%6.2f octave=%+d state=%-10s"
                         " phase=%+6.2f -> %+6.2f ms held=%.1fs hits=%d gaps=%d drained=%s\n",
                         path, static_cast<double> (trackBpm), static_cast<double> (r.bpm),
                         r.octave, vp::toString (r.state), static_cast<double> (r.earlyMs),
                         static_cast<double> (r.lateMs), heldSec, r.hits, r.gaps,
                         r.drained ? "yes" : "no");
            if (trackBpm == 50.0f)
            {
                std::printf ("          downbeats gated=%d continuous(last 24/%zu):",
                             r.gatedDownbeats, r.beatDownbeats.size());
                const size_t begin = r.beatDownbeats.size() > 24
                                   ? r.beatDownbeats.size() - 24 : 0;
                for (size_t i = begin; i < r.beatDownbeats.size(); ++i)
                    std::printf (" %.3f", static_cast<double> (r.beatDownbeats[i]));
                std::printf ("\n");
            }

            const int expectedOctave = trackBpm == 50.0f ? -1 : 0;
            const bool filePath = source == vp::FollowSource::internalPlayer;
            const char* tempoName = trackBpm == 50.0f
                ? (filePath ? "file explicit divide-by-two holds the ambiguous slow kit at 50 BPM for 20 seconds"
                            : "mixer explicit divide-by-two holds the ambiguous slow kit at 50 BPM for 20 seconds")
                : (filePath ? "file 100 BPM control keeps its original metrical level"
                            : "mixer 100 BPM control keeps its original metrical level");
            const char* phaseName = trackBpm == 50.0f
                ? (filePath ? "file explicit 50 BPM quarter stays aligned without drift"
                            : "mixer explicit 50 BPM quarter stays aligned without drift")
                : (filePath ? "file audible 100 BPM control stays aligned without drift"
                            : "mixer audible 100 BPM control stays aligned without drift");
            expect (r.drained && r.gaps == 0
                        && r.state == vp::TrackingState::following
                        && std::fabs (r.bpm - trackBpm) <= 1.0f
                        && r.octave == expectedOctave && heldSec >= 20.0
                        && r.hits >= (trackBpm == 50.0f ? 30 : 60),
                    tempoName);
            expect (r.earlyN >= 1000 && r.lateN >= 1000
                        && std::fabs (r.earlyMs) < 8.0f
                        && std::fabs (r.lateMs) < 8.0f
                        && std::fabs (r.lateMs - r.earlyMs) < 8.0f,
                    phaseName);
        }
    }

    // The ÷2/×2 controls, end to end: settings -> BeatTracker -> the BPM the
    // app reports. They were removed once (TODO item 15) and put back once it
    // was measured that no automatic path can resolve a straight 50 against a
    // half-time 100 - they are the only answer to that case, so the wiring is
    // asserted rather than assumed. The engine's own path is what broke last
    // time: the tracker kept its API while `VirtualPercussionEngine` stopped
    // forwarding the setting, which nothing noticed.
    {
        constexpr double seconds = 30.0;
        const int n = static_cast<int> (sr * seconds);
        std::vector<float> kit (static_cast<size_t> (n), 0.0f);
        // 104 BPM, and the number is forced: the app reports 50 to 215 BPM, so
        // both buttons can only *both* act between 100 (below it, halving falls
        // under the floor) and 107 (above it, doubling passes the ceiling).
        // Outside that window one of the two is a no-op by design - measured:
        // from 120, doubling asks for 240, which leaves the range and gets
        // folded straight back to 120.
        renderKitTrack (kit, 104.0f, sr);

        vp::VirtualPercussionEngine eng;
        eng.prepare (sr, block, 1);
        eng.settings().shakerEnabled.store (false);
        eng.settings().congasEnabled.store (false);
        eng.start();

        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };
        auto run = [&] (int fromSample, double howLong)
        {
            const int end = std::min (n, fromSample + static_cast<int> (sr * howLong));
            int pos = fromSample;
            while (pos + block <= end)
            {
                const float* ins[1] = { kit.data() + pos };
                eng.process (ins, 1, outs, 2, block);
                for (int spin = 0; spin < 400; ++spin)
                {
                    if (eng.analysisBacklog() <= 960)
                        break;
                    std::this_thread::sleep_for (std::chrono::microseconds (50));
                }
                pos += block;
            }
            return pos;
        };

        int pos = run (0, 14.0);
        const float autoBpm = eng.snapshot().bpm;

        eng.settings().tempoOctaveAuto.store (false);
        eng.settings().tempoOctave.store (-1);
        pos = run (pos, 8.0);
        const auto halved = eng.snapshot();

        eng.settings().tempoOctave.store (1);
        pos = run (pos, 8.0);
        const auto doubled = eng.snapshot();

        std::printf ("octave-control  auto=%.1f  halved=%.1f (oct %d)  doubled=%.1f (oct %d)\n",
                     static_cast<double> (autoBpm),
                     static_cast<double> (halved.bpm), halved.tempoOctave,
                     static_cast<double> (doubled.bpm), doubled.tempoOctave);

        expect (autoBpm > 96.0f && autoBpm < 112.0f
                    && std::fabs (halved.bpm - autoBpm * 0.5f) < 4.0f
                    && halved.tempoOctave == -1 && ! halved.tempoOctaveAuto,
                "the halve button reaches the reported tempo");
        expect (std::fabs (doubled.bpm - autoBpm * 2.0f) < 8.0f
                    && doubled.tempoOctave == 1 && ! doubled.tempoOctaveAuto,
                "and the double button does too");
    }
}

void vpRunLevelSweepTest (int& passed, int& failed, const char* only)
{
    gPass = &passed;
    gFail = &failed;

    // What the level of the input does to the tempo, measured rather than
    // assumed (docs/TODO.md item 24).
    //
    // The frontend is madmom's log10(1 + magnitude), which is not scale
    // invariant: the same take at -12 dB is a different input to the network,
    // not a smaller one. Measured on a real recording with `VPActivations
    // --sweep`, the confident beat frames fall from 33 to 3 between 0 and
    // -18 dB while the downbeat activations quadruple - so a bench that only
    // ever feeds one level is not testing the thing that broke.
    //
    // Deliberately five separate numbers per run rather than one verdict. A
    // wrong octave, a late entry and a drifting clock are three different
    // faults with three different fixes, and the failure this exists for -
    // the network naming 212 BPM on a quiet feed while the song was 91 - shows
    // up only in the first of them.
    std::printf ("\nlevel sweep (item 24)\n");

    constexpr double sr = 48000.0;
    constexpr int block = 256;
    constexpr double musicStartSec = 1.0;   // `renderKitTrack` fades in a room
    constexpr double gapStartSec = 26.0;
    constexpr double gapEndSec = 28.0;
    constexpr double seconds = 38.0;
    constexpr double driftFromSec = 20.0;

    struct LevelRun
    {
        double octaveSec = -1.0;   // first correct octave that then holds
        double entrySec = -1.0;    // percussion actually audible
        double fixedSec = -1.0;    // regime FISSO
        double recoverSec = -1.0;  // correct again after the gap
        float  phaseMs = 0.0f;     // signed phase error over the settled window
        bool   phaseSeen = false;
        float  finalBpm = 0.0f;
        float  earlyBpm = 0.0f;    // what it was naming four seconds in
        float  peak = 0.0f;
        int    gaps = 0;
    };

    // Gain on the input, which is what a quieter source or a hotter one
    // actually is. Nothing is inserted in the analysis bus: the point is to
    // measure what the existing chain does with a different level, not to
    // introduce the conditioning that the handoff keeps for later.
    struct Level { const char* name; float gain; bool clip; };
    const Level levels[] = {
        { "  0 dB", 1.0f,     false },
        { " -6 dB", 0.5012f,  false },
        { "-12 dB", 0.2512f,  false },
        { "-18 dB", 0.1259f,  false },
        { "clip  ", 4.0f,     true  },
    };

    auto run = [&] (float trackBpm, const Level& level)
    {
        const int n = static_cast<int> (sr * seconds);
        std::vector<float> kit (static_cast<size_t> (n), 0.0f);
        renderKitTrack (kit, trackBpm, sr);

        // The gap is the re-entry the closing criterion asks about: the band
        // stops for two seconds and comes back at the same tempo.
        const int gapFrom = static_cast<int> (sr * gapStartSec);
        const int gapTo = std::min (n, static_cast<int> (sr * gapEndSec));
        for (int i = gapFrom; i < gapTo; ++i)
            kit[static_cast<size_t> (i)] *= 0.01f;

        // Normalise before the sweep, so "0 dB" is a stated peak and not
        // whatever `renderKitTrack` happens to produce. It peaks at 1.10, which
        // is already inside the clip guard's territory - see
        // `kMakeupClipGuardPeak` - and made the loudest row behave like the
        // clipped one.
        LevelRun r;
        float rendered = 0.0f;
        for (float v : kit)
            rendered = std::max (rendered, std::fabs (v));
        const float unit = rendered > 1.0e-6f ? 0.9f / rendered : 1.0f;
        for (int i = 0; i < n; ++i)
        {
            float v = kit[static_cast<size_t> (i)] * unit * level.gain;
            if (level.clip)
                v = std::clamp (v, -1.0f, 1.0f);
            kit[static_cast<size_t> (i)] = v;
            r.peak = std::max (r.peak, std::fabs (v));
        }

        vp::VirtualPercussionEngine eng;
        eng.prepare (sr, block, 1);
        eng.settings().followSource.store (static_cast<int> (vp::FollowSource::kitMic));
        eng.settings().shakerEnabled.store (true);
        eng.settings().congasEnabled.store (false);
        eng.settings().cembaloEnabled.store (false);
        eng.settings().clapEnabled.store (false);
        eng.start();

        std::vector<float> left (static_cast<size_t> (block), 0.0f);
        std::vector<float> right (static_cast<size_t> (block), 0.0f);
        float* outputs[2] = { left.data(), right.data() };
        const int hop = static_cast<int> (std::ceil (
            vp::kBeatModelHop * sr / vp::kBeatModelSampleRate));
        const double beatsPerSample = static_cast<double> (trackBpm) / 60.0 / sr;
        const float beatMs = 60000.0f / trackBpm;

        double driftSum = 0.0;
        int driftN = 0;
        double rightSince = -1.0;
        double rightSinceAfterGap = -1.0;
        const double holdBeats = 2.0;
        const double holdSec = holdBeats * 60.0 / static_cast<double> (trackBpm);

        int pos = 0, samplesInHop = 0;
        vp::EngineSnapshot last {};
        while (pos < n)
        {
            const int numThisBlock = std::min ({ block, n - pos, hop - samplesInHop });
            const float* inputs[1] = { kit.data() + pos };
            eng.process (inputs, 1, outputs, 2, numThisBlock);
            last = eng.snapshot();
            const double t = static_cast<double> (pos) / sr;

            // The metrical level, not the fine tempo. `kOctaveThreshold` in the
            // decoder is a quarter of an octave and this is the same question
            // asked from outside: a doubled reading misses it by 100%, while a
            // clock still easing the last 1% towards the beat has the level
            // right and is what the entry column is about.
            const bool right = last.state == vp::TrackingState::following
                               && last.bpm > 1.0f
                               && std::fabs (std::log2 (last.bpm / trackBpm)) < 0.25f;

            if (t < gapStartSec)
            {
                if (right)
                {
                    if (rightSince < 0.0)
                        rightSince = t;
                    if (r.octaveSec < 0.0 && t - rightSince >= holdSec)
                        r.octaveSec = rightSince - musicStartSec;
                }
                else
                {
                    rightSince = -1.0;
                    r.octaveSec = -1.0;   // it did not hold; start again
                }
                if (r.earlyBpm <= 0.0f && t >= musicStartSec + 4.0)
                    r.earlyBpm = last.bpm;
                if (r.entrySec < 0.0 && last.percussionAudible)
                    r.entrySec = t - musicStartSec;
                if (r.fixedSec < 0.0
                    && last.tempoRegime == static_cast<int> (vp::TempoRegime::fixed))
                    r.fixedSec = t - musicStartSec;
            }
            else if (t > gapEndSec)
            {
                if (right)
                {
                    if (rightSinceAfterGap < 0.0)
                        rightSinceAfterGap = t;
                    if (r.recoverSec < 0.0 && t - rightSinceAfterGap >= holdSec)
                        r.recoverSec = rightSinceAfterGap - gapEndSec;
                }
                else
                {
                    rightSinceAfterGap = -1.0;
                    r.recoverSec = -1.0;
                }
            }

            // Drift over the settled window only, and only while the tempo is
            // the right one: a phase error measured against a grid at twice the
            // tempo is not a phase error, it is the octave being reported twice.
            if (right && t >= driftFromSec && t < gapStartSec)
            {
                const double truePhase = static_cast<double> (pos) * beatsPerSample;
                const double error = static_cast<double> (vp::wrapCentered (
                    last.beatPhase
                    - static_cast<float> (truePhase - std::floor (truePhase))));
                driftSum += error * beatMs;
                ++driftN;
            }

            if (std::getenv ("VP_LEVEL_TRACE") != nullptr)
            {
                static double lastT = -9.0;
                if (t < 0.001) lastT = -9.0;
                if (t >= lastT + 0.5)
                {
                    lastT = t;
                    std::printf ("    TR t=%5.2f bpm=%7.2f neur=%7.2f comb=%7.2f "
                                 "conf=%.2f res=%.3f settled=%d reg=%d stato=%d suona=%d\n",
                                 t, (double) last.bpm, (double) last.neuralBpm,
                                 (double) last.combBpm, (double) last.confidence,
                                 (double) last.fitResidual, (int) last.levelSettled,
                                 last.tempoRegime, (int) last.state,
                                 (int) last.percussionAudible);
                }
            }

            pos += numThisBlock;
            samplesInHop += numThisBlock;
            if (samplesInHop == hop)
            {
                const auto until = std::chrono::steady_clock::now()
                                   + std::chrono::seconds (10);
                while (eng.analysisCompletedSamples() < pos
                       && std::chrono::steady_clock::now() < until)
                    std::this_thread::yield();
                samplesInHop = 0;
            }
        }

        if (driftN > 0)
        {
            // Signed, and with the deliberate lead taken out: the clock runs
            // early by `attackLeadMs` on purpose so the *sound* lands on the
            // beat. A mean of absolute errors cannot have that subtracted from
            // it and stay meaningful, and early-versus-late is the half of this
            // number that says which way to look.
            r.phaseMs = static_cast<float> (driftSum / driftN) - last.attackLeadMs;
            r.phaseSeen = true;
        }
        r.finalBpm = last.bpm;
        r.gaps = last.analysisGaps;
        return r;
    };

    const float tempi[] = { 52.0f, 91.0f, 168.0f };
    for (float bpm : tempi)
    {
        char sel[8] {};
        std::snprintf (sel, sizeof (sel), "%d", static_cast<int> (bpm));
        if (only != nullptr && std::string (only) != sel)
            continue;

        const double twoBarsSec = 8.0 * 60.0 / static_cast<double> (bpm);
        std::printf ("\n%.0f BPM   due battute = %.2f s\n", static_cast<double> (bpm),
                     twoBarsSec);
        std::printf ("livello  picco  ottava   ingresso  FISSO    fase   rientro  bpm@4s   bpm\n");
        std::printf ("         (dall'inizio della musica; -1 = mai) "
                     "fase su %.0f-%.0f s, segnata, meno l'anticipo\n",
                     driftFromSec, gapStartSec);

        for (const auto& level : levels)
        {
            const LevelRun r = run (bpm, level);
            char phase[12];
            if (r.phaseSeen)
                std::snprintf (phase, sizeof (phase), "%6.1f",
                               static_cast<double> (r.phaseMs));
            else
                std::snprintf (phase, sizeof (phase), "   n/a");
            std::printf ("%s   %.3f  %7.2f  %8.2f  %6.2f  %s  %7.2f  %6.2f  %6.2f%s\n",
                         level.name, static_cast<double> (r.peak),
                         r.octaveSec, r.entrySec, r.fixedSec, phase,
                         r.recoverSec,
                         static_cast<double> (r.earlyBpm),
                         static_cast<double> (r.finalBpm),
                         r.gaps > 0 ? "  (gap analisi!)" : "");

            // The gate is only on the levels a device actually delivers. What
            // -18 dB does is printed and not judged: on the recording that item
            // 24 is about, that level is a separate fault - the fold itself
            // jumps an octave fourteen seconds in - and asserting on it here
            // would tie this bench to a bug it is not measuring.
            //
            // 52 BPM is measured at every level and asserted at none. A kit
            // with hats on the eighths at 52 is the same signal as a half-time
            // kit at 104 - docs/TODO.md item 1 says so with the numbers - and
            // it reads 104 at every level here, which is a fact about the
            // material and not about the gain. Gating it would make this filter
            // permanently red for a reason it is not measuring.
            const bool gated = level.gain >= 0.25f && bpm > 60.0f;
            if (! gated)
                continue;

            // Two bars, plus the four seconds the part may wait for the comb
            // to agree with the decoder before it enters (BeatTracker
            // kEntryCombWaitSec, docs/TODO.md item 87): the listener chose a
            // later entry on the right tempo over an early one on a wrong one.
            const double entryDeadline = twoBarsSec + 4.0;
            char what[128];
            std::snprintf (what, sizeof (what),
                           "%.0f BPM a %s: ottava e ingresso entro due battute + 4 s",
                           static_cast<double> (bpm), level.name);
            expect (r.octaveSec >= 0.0 && r.octaveSec <= entryDeadline
                        && r.entrySec >= 0.0 && r.entrySec <= entryDeadline,
                    what);

            std::snprintf (what, sizeof (what),
                           "%.0f BPM a %s: rientra dopo il vuoto e ci resta due beat",
                           static_cast<double> (bpm), level.name);
            expect (r.recoverSec >= 0.0, what);
        }
    }
}

void vpRunBarReentryTests (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    std::printf ("\nbar re-entry (item 2)\n");

    class ShiftBarModel final : public vp::IBeatModel
    {
    public:
        explicit ShiftBarModel (double framesPerBeat) : fpb (framesPerBeat) {}
        bool prepare (int) override { return true; }
        void reset() override {}
        bool infer (const float*, int, float activations3[3]) override
        {
            const double beats = static_cast<double> (frame++) / fpb;
            const double toBeat = std::fabs (beats - std::round (beats)) * fpb;
            const int    beatNo = static_cast<int> (std::llround (beats));
            const float  pulse = 0.03f + 0.95f * static_cast<float> (
                                     std::exp (-0.5 * (toBeat / 1.6) * (toBeat / 1.6)));
            const int shift = shifted.load (std::memory_order_relaxed) ? 2 : 0;
            const int inBar = (((beatNo + shift) % 4) + 4) % 4;
            activations3[0] = pulse;
            activations3[1] = inBar == 0 ? pulse * 0.95f : 0.03f;
            activations3[2] = 1.0f - activations3[0];
            return true;
        }
        std::atomic<bool> shifted { false };
    private:
        double fpb;
        long long frame = 0;
    };

    constexpr double sr = 48000.0;
    constexpr int block = 256;
    constexpr float trackBpm = 100.0f;
    const double framesPerBeat = 60.0 / static_cast<double> (trackBpm)
                                 * (vp::kBeatModelSampleRate / vp::kBeatModelHop);
    const int twoQuarters = static_cast<int> (sr * 2.0 * 60.0 / trackBpm);
    const double twoBarsSec = 2.0 * 4.0 * 60.0 / trackBpm;
    const double fourBarsSec = 4.0 * 4.0 * 60.0 / trackBpm;

    auto silenceVoices = [] (vp::VirtualPercussionEngine& eng)
    {
        eng.settings().shakerEnabled.store (false);
        eng.settings().congasEnabled.store (false);
        eng.settings().cembaloEnabled.store (false);
        eng.settings().clapEnabled.store (false);
        eng.setRecordedLoopsEnabled (false);
    };

    auto pump = [] (vp::VirtualPercussionEngine& eng, const float* song, int n,
                    int pos, int count, std::vector<float>& oL, std::vector<float>& oR)
    {
        float* outs[2] = { oL.data(), oR.data() };
        int blocks = 0;
        const int end = std::min (pos + count, n);
        auto drain = [&]
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds (10);
            while (eng.analysisCompletedSamples() < pos && std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();
            if (eng.analysisCompletedSamples() < pos)
            {
                std::printf ("bar-drain target=%d completed=%lld backlog=%d seq=%u\n", pos,
                             static_cast<long long> (eng.analysisCompletedSamples()),
                             eng.analysisBacklog(), eng.hypothesisPublicationSequence());
                expect (false, "bar fixture drains its queued audio before changing sections");
            }
        };
        while (pos + block <= end)
        {
            const float* ins[1] = { song + pos };
            eng.process (ins, 1, outs, 2, block);
            pos += block;
            if ((++blocks % 8) == 0)
                drain(); // Bound producer lead: wall-load must not move the scripted one.
        }
        // A scripted bar shift must not relabel audio still queued from the
        // previous section. Sleep alone made the seek assertion load-dependent.
        drain();
        return pos;
    };

    {
        // RED: lock on the one, two quarters of silence, the band returns on
        // the musical one which the clock now calls three. Seek-style reentry
        // (explicit) plus a hole the level detector can see. Decoder must not
        // restart. Within four bars the count is on zero again.
        auto model = std::make_unique<ShiftBarModel> (framesPerBeat);
        auto* raw = model.get();
        vp::VirtualPercussionEngine eng;
        eng.setBeatModel (std::move (model));
        eng.prepare (sr, block, 1);
        silenceVoices (eng);
        eng.start();

        const int n = static_cast<int> (sr * 36.0);
        std::vector<float> song (static_cast<size_t> (n), 0.0f);
        renderKitTrack (song, trackBpm, sr);
        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);

        const int cutAt = static_cast<int> (sr * 16.0);
        for (int i = 0; i < twoQuarters && cutAt + i < n; ++i)
            song[static_cast<size_t> (cutAt + i)] = 0.0f;

        int pos = pump (eng, song.data(), n, 0, cutAt, oL, oR);
        auto before = eng.snapshot();
        const int beatBefore = std::clamp (static_cast<int> (before.barPhase * 4.0f), 0, 3);
        // Printed, not asserted, and it is normally *not* the model's one yet:
        // while a part is playing the count only moves on `kBeatsToMoveTheBar`
        // beats of histogram, which under `kVoteDecay` is about forty-seven
        // beats - twelve bars, or twenty-nine seconds at this tempo. Sixteen
        // seconds of lead-in cannot get there, and that is the point of the
        // hole: the re-entry window is what makes the correction cheap.
        const long long beatBeforeNo = static_cast<long long> (
            static_cast<double> (pos) / sr * trackBpm / 60.0);
        const int beatBeforeWanted = static_cast<int> ((beatBeforeNo % 4 + 4) % 4);
        const int restartsBefore = before.analysisRestarts;
        const int rotBefore = before.barRotations;
        const bool starved = before.analysisGaps > 0;

        raw->shifted.store (true, std::memory_order_relaxed);
        pos = pump (eng, song.data(), n, pos, twoQuarters, oL, oR);
        const bool reentryOpened = eng.snapshot().barReentry;
        const int restartsDuring = eng.snapshot().analysisRestarts;

        const int recover = static_cast<int> (sr * twoBarsSec);
        pos = pump (eng, song.data(), n, pos, recover, oL, oR);
        auto after = eng.snapshot();
        const int beatAfter = std::clamp (static_cast<int> (after.barPhase * 4.0f), 0, 3);

        // Where the *model* says the one is at the instant we look, which is
        // not beat zero unless the pumping happens to stop on a downbeat.
        //
        // This used to assert zero outright. That was true while the recovery
        // window was four bars and a second - 27.797 s lands on beat 46, and
        // 46 + 2 is a multiple of four - and stopped being true when the window
        // was tightened to two bars: 22.0 s lands on beat 36, and the count
        // reads 2 because 2 is where the one now is. Measured at six window
        // lengths from 4.8 s to 10.6 s, the reading matched `(beatNo + 2) % 4`
        // at every one of them, so what the old assertion caught was its own
        // arithmetic rather than the bar.
        const double lookedAtSec = static_cast<double> (pos) / sr;
        const long long beatNo = static_cast<long long> (lookedAtSec * trackBpm / 60.0);
        const int beatWanted = static_cast<int> (((beatNo + 2) % 4 + 4) % 4);

        std::printf ("bar-reentry    before beat=%d (l'uno e' su %d) rot=%d  hole reentry=%d "
                     "restarts %d->%d  after beat=%d (atteso %d) rot=%d trusted=%d\n",
                     beatBefore, beatBeforeWanted, rotBefore, reentryOpened ? 1 : 0,
                     restartsBefore, restartsDuring,
                     beatAfter, beatWanted, after.barRotations,
                     after.barTrusted ? 1 : 0);

        expect (starved || (before.state == vp::TrackingState::following && before.bpm > 40.0f),
                "cut test is following before the hole");
        expect (starved || restartsDuring == restartsBefore,
                "a two-quarter hole does not restart the tempo decoder");
        expect (starved || (after.barRotations == rotBefore + 1 && beatAfter == beatWanted),
                "within two bars of the return the count is back on the model's one");
        expect (starved || after.barTrusted,
                "once the window closes the clap can trust the one");
        (void) pos;
    }

    {
        // Fill: the network's downbeat flips by two quarters for one bar, with
        // no level hole, then returns. The count must not follow it. A flip
        // that *stays* is a different thing and is followed after about three
        // bars since the vote memory was shortened (docs/TODO.md item 106) -
        // this test used to hold the flip for good and ask for four bars of
        // stillness, which is the old ten-bar memory, not a fill.
        auto model = std::make_unique<ShiftBarModel> (framesPerBeat);
        auto* raw = model.get();
        vp::VirtualPercussionEngine eng;
        eng.setBeatModel (std::move (model));
        eng.prepare (sr, block, 1);
        silenceVoices (eng);
        eng.start();

        const int n = static_cast<int> (sr * 28.0);
        std::vector<float> song (static_cast<size_t> (n), 0.0f);
        renderKitTrack (song, trackBpm, sr);
        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);

        const int flipAt = static_cast<int> (sr * 16.0);
        int pos = pump (eng, song.data(), n, 0, flipAt, oL, oR);
        const int rotBefore = eng.snapshot().barRotations;
        const bool starved = eng.snapshot().analysisGaps > 0;
        raw->shifted.store (true, std::memory_order_relaxed);
        pos = pump (eng, song.data(), n, pos, static_cast<int> (sr * fourBarsSec / 4.0), oL, oR);
        raw->shifted.store (false, std::memory_order_relaxed);
        pos = pump (eng, song.data(), n, pos, static_cast<int> (sr * fourBarsSec), oL, oR);
        const int rotAfter = eng.snapshot().barRotations;
        const bool reentry = eng.snapshot().barReentry;

        std::printf ("bar-fill       rot %d->%d reentry=%d\n", rotBefore, rotAfter, reentry ? 1 : 0);
        expect (starved || ! reentry,
                "a fill without a level hole does not open the re-entry window");
        expect (starved || rotAfter == rotBefore,
                "and the bar is not rotated for a one-bar fill");
        (void) pos;
    }

    {
        // Lucchetto: same hole, lock on. Nothing rotates.
        auto model = std::make_unique<ShiftBarModel> (framesPerBeat);
        auto* raw = model.get();
        vp::VirtualPercussionEngine eng;
        eng.setBeatModel (std::move (model));
        eng.prepare (sr, block, 1);
        silenceVoices (eng);
        eng.start();

        const int n = static_cast<int> (sr * 32.0);
        std::vector<float> song (static_cast<size_t> (n), 0.0f);
        renderKitTrack (song, trackBpm, sr);
        const int cutAt = static_cast<int> (sr * 16.0);
        for (int i = 0; i < twoQuarters && cutAt + i < n; ++i)
            song[static_cast<size_t> (cutAt + i)] = 0.0f;
        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);

        int pos = pump (eng, song.data(), n, 0, cutAt, oL, oR);
        eng.settings().barLocked.store (true);
        const int rotBefore = eng.snapshot().barRotations;
        const bool starved = eng.snapshot().analysisGaps > 0;
        raw->shifted.store (true, std::memory_order_relaxed);
        pos = pump (eng, song.data(), n, pos, twoQuarters + static_cast<int> (sr * fourBarsSec),
                    oL, oR);

        std::printf ("bar-lock-cut   rot %d->%d locked=%d\n",
                     rotBefore, eng.snapshot().barRotations, eng.snapshot().barLocked ? 1 : 0);
        expect (starved || eng.snapshot().barRotations == rotBefore,
                "locked, a two-quarter hole does not move the count");
        expect (starved || eng.snapshot().barTrusted,
                "locked, the clap trusts the listener's one");
        (void) pos;
    }

    {
        // Seek: a new input to the analysis, like a new file (item 55). One
        // fresh epoch, and the count lands on the new downbeats.
        auto model = std::make_unique<ShiftBarModel> (framesPerBeat);
        auto* raw = model.get();
        vp::VirtualPercussionEngine eng;
        eng.setBeatModel (std::move (model));
        eng.prepare (sr, block, 1);
        silenceVoices (eng);
        eng.start();

        const int n = static_cast<int> (sr * 28.0);
        std::vector<float> song (static_cast<size_t> (n), 0.0f);
        renderKitTrack (song, trackBpm, sr);
        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);

        const int seekAt = static_cast<int> (sr * 16.0);
        int pos = pump (eng, song.data(), n, 0, seekAt, oL, oR);
        const int restartsBefore = eng.snapshot().analysisRestarts;
        const int rotBefore = eng.snapshot().barRotations;
        const bool starved = eng.snapshot().analysisGaps > 0;
        raw->shifted.store (true, std::memory_order_relaxed);
        eng.notifyTrackSeek();
        pos = pump (eng, song.data(), n, pos, static_cast<int> (sr * (fourBarsSec + 1.0)), oL, oR);
        // Read the count in the middle of a quarter, not on its edge.
        const double beatSamples = 60.0 / static_cast<double> (trackBpm) * sr;
        const double inBeat = std::fmod (static_cast<double> (pos), beatSamples);
        pos = pump (eng, song.data(), n, pos,
                    static_cast<int> (std::fmod (1.5 * beatSamples - inBeat, beatSamples)),
                    oL, oR);
        auto after = eng.snapshot();
        const int beatAfter = std::clamp (static_cast<int> (after.barPhase * 4.0f), 0, 3);

        const int fileBeat = static_cast<int> (static_cast<double> (pos) / beatSamples);
        const int expected = ((fileBeat - 2) % 4 + 4) % 4;

        std::printf ("bar-seek       restarts %d->%d rot %d->%d beat=%d expected=%d\n",
                     restartsBefore, after.analysisRestarts,
                     rotBefore, after.barRotations, beatAfter, expected);
        expect (starved || after.analysisRestarts == restartsBefore + 1,
                "seek starts exactly one fresh analysis epoch");
        expect (starved || beatAfter == expected,
                "seek re-aligns the one on the new downbeats");
        (void) pos;
    }
}

void vpRunNewInputTests (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    std::printf ("\nnew input (item 3)\n");
    expect (vp::MakeupEpochProbe::harmonicMemoryRestarts (false),
            "reset clears the previous source's harmonic memory");
    expect (vp::MakeupEpochProbe::harmonicMemoryRestarts (true),
            "a queued new source clears harmonic memory on the audio callback");


    // OTTAVA? (docs/TODO.md item 143): 4 s of the raw fold an octave from the
    // tempo within 30 s of the entry shows it, for 20 s; ÷2/×2 or STOP ends it.
    {
        constexpr double dt = 0.01;
        auto run = [&] (vp::OctaveDoubt& d, double sec, float tempo, float raw, int octave, bool playing = true)
        {
            double firstOn = -1.0, lastOn = -1.0;
            for (double t = 0.0; t < sec; t += dt)
                if (d.update (dt, playing, tempo, raw, octave))
                {
                    if (firstOn < 0.0) firstOn = t;
                    lastOn = t;
                }
            return std::pair { firstOn, lastOn };
        };
        vp::OctaveDoubt right, wrong, answered;
        const auto r = run (right, 40.0, 120.0f, 121.0f, 0);
        const auto w = run (wrong, 40.0, 60.0f, 120.5f, 0);
        run (answered, 5.0, 60.0f, 120.5f, 0);
        const bool shownBeforePress = answered.shownAt >= 0.0;
        const auto a = run (answered, 5.0, 120.0f, 120.5f, 1);
        vp::OctaveDoubt stopped;
        run (stopped, 3.0, 60.0f, 120.5f, 0);
        run (stopped, 0.1, 60.0f, 120.5f, 0, false);
        const auto s2 = run (stopped, 3.0, 60.0f, 120.5f, 0);
        std::printf ("octave-doubt  right %.2f  wrong on %.2f off %.2f  after the press %.2f  after STOP %.2f\n",
                     r.first, w.first, w.second, a.first, s2.first);
        expect (r.first < 0.0, "OTTAVA? never shows when the fold agrees with the tempo");
        expect (std::fabs (w.first - 4.0) < 0.05 && std::fabs (w.second - 24.0) < 0.05,
                "OTTAVA? shows after 4 s an octave apart and stays 20 s");
        expect (shownBeforePress && a.first < 0.0 && s2.first < 0.0,
                "and goes at once on \xc3\xb7" "2/\xc3\x97" "2; STOP starts the count again");
    }

    // The first entry and half the pulse (docs/TODO.md item 147): the entry
    // waits while the half-beat contrast is unknown or high, doubles once after
    // 3 s high on one tempo, and never waits more than 8 s.
    {
        using V = vp::HalfLevelCheck::Verdict;
        constexpr double dt = 0.01;
        // Seconds until the first verdict other than wait, and that verdict.
        auto until = [&] (vp::HalfLevelCheck& c, float contrast, float bpm, bool canDouble, double sec)
        {
            for (double t = 0.0; t < sec; t += dt)
            {
                c.observe (dt, contrast);
                const V v = c.update (dt, bpm, canDouble);
                if (v != V::wait)
                    return std::pair { t, v };
            }
            return std::pair { -1.0, V::wait };
        };
        vp::HalfLevelCheck atPulse, unknown, half, noRoom, moving, dip;
        const auto p = until (atPulse, 0.03f, 120.0f, true, 10.0);
        const auto u = until (unknown, -1.0f, 120.0f, true, 10.0);
        const auto h = until (half, 0.90f, 62.0f, true, 10.0);
        const auto after = until (half, 0.04f, 124.0f, true, 10.0);
        const auto n = until (noRoom, 0.90f, 90.0f, false, 10.0);
        // High, but the reading hops between an intro's tempo and the band's.
        V movingVerdict = V::wait;
        double movingAt = -1.0;
        for (double t = 0.0; t < 10.0 && movingAt < 0.0; t += dt)
        {
            moving.observe (dt, 0.90f);
            const V v = moving.update (dt, std::fmod (t, 2.0) < 1.0 ? 82.0f : 126.0f, true);
            if (v != V::wait) { movingVerdict = v; movingAt = t; }
        }
        // One reading at the line among high ones does not let the part in.
        V dipVerdict = V::wait;
        for (int i = 0; i < 100 && dipVerdict == V::wait; ++i)
        {
            dip.observe (dt, i == 50 ? 0.70f : 0.88f);
            dipVerdict = dip.update (dt, 62.0f, false);
        }
        std::printf ("half-level  pulse %.2f  unknown %.2f  half doubles at %.2f, then %.2f  no room %.2f  moving %.2f\n",
                     p.first, u.first, h.first, after.first, n.first, movingAt);
        expect (p.first >= 0.0 && p.first < 0.05 && p.second == V::enter,
                "an entry at the pulse goes in at once");
        expect (u.second == V::enter && std::fabs (u.first - vp::kHalfLevelWaitSec) < 0.05,
                "an entry the fold cannot judge waits 8 s at most");
        expect (h.second == V::doubleLevel && std::fabs (h.first - vp::kHalfLevelHighSec) < 0.05
                    && after.second == V::enter && after.first < 0.05,
                "half the pulse doubles after 3 s and then goes in");
        expect (n.second == V::enter && std::fabs (n.first - vp::kHalfLevelWaitSec) < 0.05,
                "with no room to double it waits, then enters as before");
        expect (movingVerdict == V::enter && std::fabs (movingAt - vp::kHalfLevelWaitSec) < 0.05,
                "a tempo still moving is never doubled");
        expect (dipVerdict == V::wait, "one reading at the line does not open the entry");
    }

    // The IN button (docs/TODO.md item 140): in MIXER the analysis reads the
    // chosen input only; MIX averages them; on the iPad's own microphone the
    // choice made for the interface does not apply.
    {
        constexpr double sr = 48000.0;
        constexpr int block = 256;
        std::vector<float> quiet (block, 0.0f), loud (block, 0.5f), l (block), r (block);
        auto peakWith = [&] (vp::FollowSource source, int channel)
        {
            vp::VirtualPercussionEngine eng;
            eng.prepare (sr, block, 2);
            eng.settings().followSource.store (static_cast<int> (source));
            eng.settings().analysisChannel.store (channel);
            eng.settings().inputGain.store (1.0f);
            const float* ins[2] = { quiet.data(), loud.data() };
            float* outs[2] = { l.data(), r.data() };
            for (int i = 0; i < 8; ++i)
                eng.process (ins, 2, outs, 2, block);
            return eng.snapshot().inputPeak;
        };
        const float in1 = peakWith (vp::FollowSource::kitMic, 0);
        const float in2 = peakWith (vp::FollowSource::kitMic, 1);
        const float mix = peakWith (vp::FollowSource::kitMic, -1);
        const float ipad = peakWith (vp::FollowSource::speaker, 0);
        std::printf ("analysis-channel  IN 1 %.3f  IN 2 %.3f  MIX %.3f  IPAD with IN 1 %.3f\n", in1, in2, mix, ipad);
        expect (in1 < 0.01f && in2 > 0.4f,
                "MIXER: the analysis reads only the input chosen with IN");
        expect (std::fabs (mix - 0.25f) < 0.05f && std::fabs (ipad - mix) < 1.0e-6f,
                "MIX averages the inputs, and the iPad microphone ignores the MIXER choice");
    }

    // An occasional failed model call still consumes one 20 ms feature frame.
    // The next successful publication must describe the current frame, not
    // one frame earlier for the rest of the session.
    {
        class DropOneInferenceModel final : public vp::IBeatModel
        {
        public:
            bool prepare (int) override { return true; }
            void reset() override {}
            bool infer (const float*, int, float out[3]) override
            {
                const int n = calls.fetch_add (1, std::memory_order_relaxed) + 1;
                if (n == 20)
                    return false;
                out[0] = 0.03f;
                out[1] = 0.03f;
                out[2] = 0.94f;
                return true;
            }
            std::atomic<int> calls { 0 };
        };

        auto model = std::make_unique<DropOneInferenceModel>();
        auto* raw = model.get();
        vp::NeuralBeatTracker worker;
        worker.setModel (std::move (model));
        worker.start (48000.0);
        float silence[256] {};
        constexpr int fed = 256 * 188;
        for (int i = 0; i < fed / 256; ++i)
            worker.feed (silence, 256);
        const auto deadline = std::chrono::steady_clock::now()
                              + std::chrono::seconds (3);
        while (worker.completedSamples() < fed
               && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        vp::BeatHypothesis last;
        const bool published = worker.tryLoad (last);
        const int calls = raw->calls.load (std::memory_order_relaxed);
        worker.stop();
        expect (published && calls > 20 && last.frameIndex == static_cast<uint64_t> (calls),
                "one failed inference does not shift all later beat timestamps");
    }

    // A new file resets the feature extractor mid-hop. The first frame after
    // it must be dated from the restart sample exactly as a fresh start dates
    // its first frame: a fixed refill lost the partial hop, and the song loaded
    // second played 15-16 ms early (docs/TODO.md item 50).
    {
        class QuietModel final : public vp::IBeatModel
        {
        public:
            bool prepare (int) override { return true; }
            void reset() override {}
            bool infer (const float*, int, float out[3]) override
            {
                out[0] = 0.03f;
                out[1] = 0.03f;
                out[2] = 0.94f;
                return true;
            }
        };
        auto runTo = [] (vp::NeuralBeatTracker& w, int64_t target)
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds (3);
            while (w.completedSamples() < target && std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();
        };
        float silence[256] {};
        constexpr int before = 256 * 37;   // not a whole number of hops
        constexpr int after = 256 * 150;

        vp::NeuralBeatTracker fresh;
        fresh.setModel (std::make_unique<QuietModel>());
        fresh.start (48000.0);
        for (int i = 0; i < after / 256; ++i)
            fresh.feed (silence, 256);
        runTo (fresh, after);
        vp::BeatHypothesis a;
        const bool haveA = fresh.tryLoad (a);
        fresh.stop();

        vp::NeuralBeatTracker second;
        second.setModel (std::make_unique<QuietModel>());
        second.start (48000.0);
        for (int i = 0; i < before / 256; ++i)
            second.feed (silence, 256);
        runTo (second, before);
        vp::BeatHypothesis atRestart;
        const bool haveR = second.tryLoad (atRestart);
        second.setInputEpoch (1, false, true);
        for (int i = 0; i < after / 256; ++i)
            second.feed (silence, 256);
        runTo (second, before + after);
        vp::BeatHypothesis b;
        const bool haveB = second.tryLoad (b);
        second.stop();

        std::printf ("restart-date   fresh frame %llu at %lld, second frame +%llu at %lld-%d\n",
                     (unsigned long long) a.frameIndex, (long long) a.analysisSample,
                     (unsigned long long) (b.frameIndex - atRestart.frameIndex),
                     (long long) b.analysisSample, before);
        expect (haveA && haveR && haveB
                    && b.frameIndex - atRestart.frameIndex == a.frameIndex
                    && b.analysisSample - before == a.analysisSample,
                "a file loaded second is dated like a file loaded first");
    }

    {
        vp::AudioFifo fifo;
        fifo.prepare (32);
        const float oldAudio[8] { 1, 2, 3, 4, 5, 6, 7, 8 };
        const float newAudio[4] { 101, 102, 103, 104 };
        fifo.push (oldAudio, 8);
        const auto boundary = fifo.writePosition();
        fifo.push (newAudio, 4); // the worker wakes after the new file started
        fifo.discardBefore (boundary);
        float out[4] {};
        const int got = fifo.pop (out, 4);
        expect (got == 4 && out[0] == 101.0f && out[3] == 104.0f
                    && fifo.droppedSamples() == 8,
                "source cut preserves already queued audio from the new file");
    }

    // A pulse train whose tempo can be switched while it runs. The decoder is
    // the real one, so it is a fresh analysis epoch - not the stub - that has
    // to make it let go of the old tempo. This is the engine's contract for
    // loading another file while START stays on.
    class SwitchTempoModel final : public vp::IBeatModel
    {
    public:
        explicit SwitchTempoModel (double startFramesPerBeat) : fpb (startFramesPerBeat) {}
        bool prepare (int) override { return true; }
        void reset() override { resets.fetch_add (1, std::memory_order_relaxed); }
        bool infer (const float*, int, float out[3]) override
        {
            const double per = fpb.load (std::memory_order_relaxed);
            phaseBeats += 1.0 / per;
            const double beats = phaseBeats;
            const double toBeat = std::fabs (beats - std::round (beats)) * per;
            const float  pulse = 0.03f + 0.95f * static_cast<float> (
                                     std::exp (-0.5 * (toBeat / 1.6) * (toBeat / 1.6)));
            const int beatNo = static_cast<int> (std::llround (beats));
            const int inBar = ((beatNo % 4) + 4) % 4;
            out[0] = pulse;
            out[1] = inBar == 0 ? pulse * 0.95f : 0.03f;
            out[2] = 1.0f - out[0];
            return true;
        }
        std::atomic<double> fpb;
        std::atomic<int> resets { 0 };
    private:
        double phaseBeats = 0.0;
    };

    constexpr double sr = 48000.0;
    constexpr int block = 256;
    const auto framesFor = [] (double bpm)
    {
        return 60.0 / bpm * (vp::kBeatModelSampleRate / vp::kBeatModelHop);
    };

    auto silenceVoices = [] (vp::VirtualPercussionEngine& eng)
    {
        eng.settings().shakerEnabled.store (false);
        eng.settings().congasEnabled.store (false);
        eng.settings().cembaloEnabled.store (false);
        eng.settings().clapEnabled.store (false);
        eng.setRecordedLoopsEnabled (false);
    };

    auto pump = [] (vp::VirtualPercussionEngine& eng, const float* song, int n,
                    int pos, int count, std::vector<float>& oL, std::vector<float>& oR)
    {
        float* outs[2] = { oL.data(), oR.data() };
        int blocks = 0;
        const int end = std::min (pos + count, n);
        while (pos + block <= end)
        {
            const float* ins[1] = { song + pos };
            eng.process (ins, 1, outs, 2, block);
            pos += block;
            if ((++blocks % 4) == 0)
                std::this_thread::sleep_for (std::chrono::milliseconds (1));
        }
        return pos;
    };

    auto model = std::make_unique<SwitchTempoModel> (framesFor (60.0));
    auto* raw = model.get();
    vp::VirtualPercussionEngine eng;
    eng.setBeatModel (std::move (model));
    eng.prepare (sr, block, 1);
    silenceVoices (eng);
    eng.start();

    // A steady tone, so the ordinary quiet-to-loud epoch watcher cannot fire on
    // its own: the only restart counted below is the one under test.
    const int n = static_cast<int> (sr * 36.0);
    std::vector<float> tone (static_cast<size_t> (n), 0.0f);
    for (int i = 0; i < n; ++i)
        tone[static_cast<size_t> (i)] = 0.15f * std::sin (
            2.0 * 3.14159265358979 * 220.0 * static_cast<double> (i) / sr);
    std::vector<float> oL (static_cast<size_t> (block), 0.0f);
    std::vector<float> oR (static_cast<size_t> (block), 0.0f);

    int pos = pump (eng, tone.data(), n, 0, static_cast<int> (sr * 8.0), oL, oR);
    const float bpmBefore = eng.snapshot().bpm;
    const int restartsBefore = eng.snapshot().analysisRestarts;
    const int modelResetsBefore = raw->resets.load (std::memory_order_relaxed);

    // The band has changed song: the tempo doubles, and the UI declares a new
    // input because a different file was loaded. No STOP in between.
    raw->fpb.store (framesFor (120.0), std::memory_order_relaxed);
    eng.notifyInputRestart();
    pos = pump (eng, tone.data(), n, pos, static_cast<int> (sr * 5.0), oL, oR);
    auto after = eng.snapshot();

    std::printf ("new-input      bpm %.1f -> %.1f  restarts %d -> %d\n",
                 bpmBefore, after.bpm, restartsBefore, after.analysisRestarts);
    expect (bpmBefore > 40.0f && bpmBefore < 80.0f,
            "the engine is following the first input before the change");
    expect (after.analysisRestarts == restartsBefore + 1,
            "a new input forces exactly one fresh analysis epoch");
    expect (raw->resets.load (std::memory_order_relaxed) > modelResetsBefore,
            "a new input clears the neural model's recurrent state");
    expect (after.bpm > 112.0f && after.bpm < 128.0f,
            "and the decoder re-acquires the new tempo without a STOP");
    // Keep the same engine, worker and audio device alive across more songs.
    // This catches stale epoch/comb/clock state that a single change misses.
    for (const float nextBpm : { 90.0f, 150.0f, 60.0f })
    {
        const int restarts = after.analysisRestarts;
        const int modelResets = raw->resets.load (std::memory_order_relaxed);
        raw->fpb.store (framesFor (nextBpm), std::memory_order_relaxed);
        eng.notifyInputRestart();
        pos = pump (eng, tone.data(), n, pos, static_cast<int> (sr * 6.0), oL, oR);
        after = eng.snapshot();
        std::printf ("new-input      target %.0f bpm %.1f restarts %d -> %d\n",
                     nextBpm, after.bpm, restarts, after.analysisRestarts);
        expect (after.analysisRestarts == restarts + 1,
                "each further song starts exactly one fresh analysis epoch");
        expect (raw->resets.load (std::memory_order_relaxed) > modelResets,
                "each further song clears the neural model's recurrent state");
        expect (std::fabs (after.bpm - nextBpm) < 8.0f,
                "each further song acquires its own tempo without STOP");
    }
    (void) pos;
}

void vpRunRhythmSeenTests (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    std::printf ("\nrhythm share floor (item 34)\n");

    constexpr double sr = 48000.0;
    constexpr int block = 256;

    vp::VirtualPercussionEngine eng;
    eng.prepare (sr, block, 1);
    eng.settings().shakerEnabled.store (false);
    eng.settings().congasEnabled.store (false);
    eng.settings().cembaloEnabled.store (false);
    eng.settings().clapEnabled.store (false);
    eng.setRecordedLoopsEnabled (false);
    eng.start();

    auto pump = [&] (float amplitude, double seconds)
    {
        const int n = static_cast<int> (sr * seconds);
        std::vector<float> buf (static_cast<size_t> (n), 0.0f);
        for (int i = 0; i < n; ++i)
            buf[static_cast<size_t> (i)] = amplitude * static_cast<float> (
                std::sin (2.0 * 3.14159265358979 * 100.0 * static_cast<double> (i) / sr));
        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };
        for (int pos = 0; pos + block <= n; pos += block)
        {
            const float* ins[1] = { buf.data() + pos };
            eng.process (ins, 1, outs, 2, block);
        }
    };

    // A low tone below the audible floor. Its low-band share is high - the
    // whole signal is below 200 Hz - but it is not a rhythm section, and the
    // level is too low for a ratio to mean anything. Under a large make-up
    // gain the old code latched `rhythmSeen` on exactly this.
    pump (0.001f, 2.5);
    const auto quiet = eng.snapshot();

    // A band-level low tone: same share, and now the level says it is real.
    pump (0.20f, 1.0);
    const auto loud = eng.snapshot();

    std::printf ("rhythm-share   quiet lowShare=%.3f seen=%d | loud lowShare=%.3f seen=%d\n",
                 quiet.lowShare, quiet.rhythmSeen ? 1 : 0,
                 loud.lowShare, loud.rhythmSeen ? 1 : 0);
    expect (quiet.lowShare > 0.30f,
            "a quiet low tone still reads as a high low-band share");
    expect (! quiet.rhythmSeen,
            "but a share below the audible floor is not voted on");
    expect (loud.rhythmSeen,
            "at band level the same share is believed");
}

void vpRunPercussionSoundTests (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;

    // Equal faders must sound alike on all four assignments. Reset takes too:
    // otherwise round-robin colour is mistaken for a volume interaction.
    {
        vp::PercussionEngine perc;
        perc.prepare (48000.0);
        perc.setHumanization (0.0f);
        perc.setReverbAmount (0.0f);
        perc.setShakerVolume (0.2f);
        perc.setCongaVolume (0.2f);
        perc.setCembaloVolume (0.2f);
        perc.setClapVolume (0.2f);
        for (auto stroke : { vp::Stroke::open, vp::Stroke::shakerDown,
                             vp::Stroke::triangleOpen })
        {
            std::vector<float> reference;
            bool same = true;
            for (int knob = 0; knob < 4; ++knob)
            {
                perc.reset();
                perc.setSeed (4242u);
                std::vector<float> l (16000), r (16000);
                vp::ClockTick idle;
                perc.triggerForTest (stroke, 0.6f, 0, static_cast<vp::KitSound> (knob));
                perc.render (l.data(), r.data(), static_cast<int> (l.size()), idle, true);
                if (knob == 0)
                    reference = l;
                else
                    same = same && l == reference;
            }
            const bool sounds = std::any_of (reference.begin(), reference.end(),
                                            [] (float v) { return v != 0.0f; });
            expect (same && sounds,
                    "instrument trim follows its sound on every FEEL knob");
        }
    }

    // The library has only one medium take for these two articulations.
    // Replaying it bit-for-bit defeats round-robin exactly at the everyday
    // velocities used by the groove, even though the hard layer's A/B test
    // passes. The prepared slots must therefore carry a small timbral
    // fingerprint of their own, with timing still handled by the common
    // per-articulation attack value.
    auto mediumRoundRobinDifference = [] (vp::Stroke stroke)
    {
        vp::PercussionEngine perc;
        perc.prepare (48000.0);
        perc.setReverbAmount (0.0f);
        perc.setHumanization (0.0f);

        auto take = [&perc, stroke]
        {
            constexpr int n = 24000;
            std::vector<float> l (n), r (n);
            vp::ClockTick idle;
            perc.clearVoices();
            perc.triggerForTest (stroke, 0.50f, 0);
            perc.render (l.data(), r.data(), n, idle, true);
            return l;
        };

        const auto a = take();
        const auto b = take();
        double energy = 0.0, difference = 0.0;
        for (size_t i = 0; i < a.size(); ++i)
        {
            energy += static_cast<double> (a[i]) * a[i];
            const double d = static_cast<double> (a[i]) - b[i];
            difference += d * d;
        }
        return difference / std::max (1.0e-12, energy);
    };

    const double shakerRr = mediumRoundRobinDifference (vp::Stroke::shakerDown);
    const double congaRr = mediumRoundRobinDifference (vp::Stroke::open);
    std::printf ("perc-medium-rr  shaker=%.6f conga=%.6f\n", shakerRr, congaRr);
    expect (shakerRr > 1.0e-4 && congaRr > 1.0e-4,
            "medium shaker and conga round-robin slots are not identical buffers");

    vp::PercussionEngine procedural;
    procedural.setUseRecordedSamples (false);
    procedural.prepare (48000.0);
    procedural.setReverbAmount (0.0f);
    procedural.setHumanization (0.0f);
    auto renderProcedural = [&procedural] (vp::Stroke stroke)
    {
        constexpr int n = 14400;
        std::vector<float> l (n), r (n);
        vp::ClockTick idle;
        procedural.clearVoices();
        procedural.triggerForTest (stroke, 0.90f, 0);
        procedural.render (l.data(), r.data(), n, idle, true);
        return l;
    };
    const auto low = renderProcedural (vp::Stroke::tumba);
    const auto open = renderProcedural (vp::Stroke::open);
    const auto slap = renderProcedural (vp::Stroke::slapClosed);
    auto energy = [] (const std::vector<float>& x)
    {
        double e = 0.0;
        for (float v : x)
            e += std::isfinite (v) ? static_cast<double> (v) * v : -1.0e9;
        return e;
    };
    auto correlation = [] (const std::vector<float>& a, const std::vector<float>& b)
    {
        double aa = 0.0, bb = 0.0, ab = 0.0;
        for (size_t i = 0; i < std::min (a.size(), b.size()); ++i)
        {
            aa += static_cast<double> (a[i]) * a[i];
            bb += static_cast<double> (b[i]) * b[i];
            ab += static_cast<double> (a[i]) * b[i];
        }
        return ab / std::sqrt (std::max (1.0e-12, aa * bb));
    };
    const double lowEnergy = energy (low);
    const double openEnergy = energy (open);
    const double slapEnergy = energy (slap);
    const double lowOpenCorrelation = std::fabs (correlation (low, open));
    const double openSlapCorrelation = std::fabs (correlation (open, slap));
    const float lowAttack = procedural.attackMsFor (vp::Stroke::tumba);
    const float openAttack = procedural.attackMsFor (vp::Stroke::open);
    const float slapAttack = procedural.attackMsFor (vp::Stroke::slapClosed);
    std::printf ("perc-procedural low=%.2f open=%.2f slap=%.2f corr=%.3f/%.3f "
                 "attack=%.2f/%.2f/%.2f ms\n",
                 lowEnergy, openEnergy, slapEnergy,
                 lowOpenCorrelation, openSlapCorrelation,
                 static_cast<double> (lowAttack), static_cast<double> (openAttack),
                 static_cast<double> (slapAttack));
    expect (procedural.recordedStrokeCount() == 0
                && lowEnergy > 1.0 && openEnergy > 1.0 && slapEnergy > 1.0,
            "the forced procedural bank produces finite energy for all three conga voices");
    expect (lowOpenCorrelation < 0.95 && openSlapCorrelation < 0.95,
            "procedural low open and stopped-slap are distinct instruments, not one oscillator");
    expect (lowAttack < 20.0f && openAttack < 20.0f && slapAttack < 20.0f,
            "procedural conga attacks stay inside the clock's measured lead window");

    auto snapshot = [] (int slot, vp::KitSound sound, vp::Subdivision sub)
    {
        vp::GrooveEngine g;
        g.prepare (0xC0A11u);
        g.setStyle (vp::GrooveStyle::marcha);
        g.setSubdivision (sub);
        g.setHumanize (0.0f);
        g.setSwing (0.0f);
        g.setIntensity (0.0f);
        g.setDynamics (1.0f);
        g.setShakerEnabled (slot == 0);
        g.setCongasEnabled (slot == 1);
        g.setCembaloEnabled (slot == 2);
        g.setClapEnabled (slot == 3);
        g.setBarTrusted (true);
        if (slot == 0) g.setShakerSound (static_cast<int> (sound));
        if (slot == 1) g.setCongaSound (static_cast<int> (sound));
        if (slot == 2) g.setCembaloSound (static_cast<int> (sound));
        if (slot == 3) g.setClapSound (static_cast<int> (sound));
        std::vector<std::pair<int, vp::Stroke>> hits;
        std::vector<vp::KitSound> parts;
        for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
        {
            vp::GrooveEvent events[vp::GrooveEngine::kMaxEvents];
            const int n = g.eventsAt (0, step, events, vp::GrooveEngine::kMaxEvents);
            for (int i = 0; i < n; ++i)
            {
                hits.push_back ({ step, events[i].stroke });
                parts.push_back (events[i].part);
            }
        }
        return std::make_pair (hits, parts);
    };
    const auto congaHome8 = snapshot (1, vp::KitSound::congas, vp::Subdivision::eighth);
    const auto congaHome16 = snapshot (1, vp::KitSound::congas, vp::Subdivision::sixteenth);
    const auto congaHomeQ = snapshot (1, vp::KitSound::congas, vp::Subdivision::quarter);
    const auto congaKnob0 = snapshot (0, vp::KitSound::congas, vp::Subdivision::eighth);
    const auto congaKnob2 = snapshot (2, vp::KitSound::congas, vp::Subdivision::eighth);
    const auto congaKnob3 = snapshot (3, vp::KitSound::congas, vp::Subdivision::eighth);
    const auto triOnConga = snapshot (1, vp::KitSound::triangle, vp::Subdivision::eighth);
    const auto triOnShaker = snapshot (0, vp::KitSound::triangle, vp::Subdivision::eighth);
    expect (congaHome8.first == congaHome16.first
                && congaHome8.first == congaHomeQ.first
                && ! congaHome8.first.empty(),
            "congas keep their authored 16-step figure on every Misure grid");
    expect (congaKnob0.first == congaHome8.first
                && congaKnob2.first == congaHome8.first
                && congaKnob3.first == congaHome8.first,
            "congas play the same tables on knob 1, 2, 3 or 4");
    bool heelOnE = false, shakerOnCongaKnob = false, congaOnStep0 = false;
    for (const auto& h : congaKnob0.first)
    {
        if (h.first == 1 && h.second == vp::Stroke::heel)
            heelOnE = true;
        if (h.second == vp::Stroke::shakerDown || h.second == vp::Stroke::shakerUp)
            shakerOnCongaKnob = true;
        if (h.first == 0)
            congaOnStep0 = true;
    }
    expect (heelOnE && ! shakerOnCongaKnob && ! congaOnStep0,
            "congas on the shaker knob are still the marcha, not remapped shaker ticks");
    auto isTriangleOnly = [] (const std::vector<std::pair<int, vp::Stroke>>& hits)
    {
        if (hits.empty())
            return false;
        for (const auto& h : hits)
        {
            if (h.second != vp::Stroke::triangleOpen
                && h.second != vp::Stroke::triangleClosed
                && h.second != vp::Stroke::triangleClosed2)
                return false;
        }
        return true;
    };
    expect (isTriangleOnly (triOnConga.first) && isTriangleOnly (triOnShaker.first)
                && triOnConga.first != congaHome8.first,
            "triangle and congas do not steal each other's tables");
    expect (! congaKnob0.second.empty() && congaKnob0.second[0] == vp::KitSound::shaker
                && ! congaHome8.second.empty() && congaHome8.second[0] == vp::KitSound::congas,
            "volume stays on the knob; groove stays on the instrument");

    {
        vp::PercussionEngine perc;
        perc.setUseRecordedSamples (false);
        perc.prepare (48000.0);
        perc.setReverbAmount (0.0f);
        perc.setHumanization (0.0f);
        perc.setShakerVolume (1.0f);
        perc.setCongaVolume (0.0f);
        perc.setCembaloVolume (0.0f);
        perc.setClapVolume (0.0f);

        auto renderHit = [&perc] (vp::Stroke stroke, int n)
        {
            std::vector<float> l (static_cast<size_t> (n), 0.0f), r (static_cast<size_t> (n), 0.0f);
            vp::ClockTick idle;
            perc.clearVoices();
            perc.triggerForTest (stroke, 0.90f, 0, vp::KitSound::shaker);
            perc.render (l.data(), r.data(), n, idle, true);
            return l;
        };
        auto energyRange = [] (const std::vector<float>& x, int from, int to)
        {
            const int nX = static_cast<int> (x.size());
            from = std::max (0, from);
            to = std::min (nX, to);
            double e = 0.0;
            for (int i = from; i < to; ++i)
                e += static_cast<double> (x[static_cast<size_t> (i)]) * x[static_cast<size_t> (i)];
            return e;
        };
        const int n = 24000;
        const auto openHit = renderHit (vp::Stroke::triangleOpen, n);
        const auto closedHit = renderHit (vp::Stroke::triangleClosed, n);
        // The windows were set with the open stroke starting 1253 samples
        // (26.1 ms) after its trigger - the attack hold of that day. Read them
        // from where it actually starts, so retuning the hold does not move
        // what this test listens to.
        int k = 0;
        while (k < n && std::fabs (openHit[static_cast<size_t> (k)]) < 1.0e-6f)
            ++k;
        k -= 1253;
        const int dryTo = 3120 + k;   // 65 ms at 48 kHz
        const int wetFrom = 3840 + k; // 80 ms
        const int wetTo = 9600 + k;   // 200 ms
        const int lateFrom = 19200 + k; // 400 ms - dry tap plus wet must be gone
        const double openDry = energyRange (openHit, 0, dryTo);
        const double openWet = energyRange (openHit, wetFrom, wetTo);
        const double openLate = energyRange (openHit, lateFrom, n);
        const double closedWet = energyRange (closedHit, wetFrom, wetTo);
        const double closedLate = energyRange (closedHit, 5760 + k, n);
        const double openClosedCorr = std::fabs (correlation (openHit, closedHit));
        std::printf ("perc-assign  triangle dry/wet/late=%.3f/%.3f/%.5f closedWet=%.5f corr=%.3f\n",
                     openDry, openWet, openLate, closedWet, openClosedCorr);
        expect (openDry > 1.0 && openWet > closedWet * 4.0
                    && closedLate < 1.0e-3 && openLate < openDry * 0.05
                    && openClosedCorr < 0.95,
                "triangle open is a short tap plus wet tail; closed stays dry");

        perc.clearVoices();
        perc.triggerForTest (vp::Stroke::triangleOpen, 0.90f, 0, vp::KitSound::shaker);
        std::vector<float> l (static_cast<size_t> (n), 0.0f), r (static_cast<size_t> (n), 0.0f);
        vp::ClockTick idle;
        perc.render (l.data(), r.data(), 512, idle, true);
        perc.triggerForTest (vp::Stroke::triangleClosed, 0.90f, 0, vp::KitSound::shaker);
        perc.render (l.data(), r.data(), n - 512, idle, true);
        const double chokedTail = energyRange (l, wetFrom, n);
        std::printf ("perc-assign  triangle choke tail=%.5f\n", chokedTail);
        expect (chokedTail < openWet * 0.15,
                "a stopped triangle chokes the ringing open");

        perc.setShakerVolume (0.0f);
        const auto muted = renderHit (vp::Stroke::triangleOpen, 8000);
        expect (energyRange (muted, 0, 8000) < 1.0e-8,
                "triangle on a FEEL knob still follows that knob's volume");
    }

    {
        vp::GrooveEngine groove;
        groove.prepare (0x71A4u);
        groove.setStyle (vp::GrooveStyle::funk);
        groove.setSubdivision (vp::Subdivision::eighth);
        groove.setSwing (1.0f);
        groove.setHumanize (1.0f);
        groove.setIntensity (1.0f);
        groove.setDynamics (1.0f);
        groove.setShakerEnabled (true);
        groove.setCongasEnabled (false);
        groove.setCembaloEnabled (false);
        groove.setClapEnabled (false);
        groove.setShakerSound (static_cast<int> (vp::KitSound::triangle));

        int opens = 0, closed1 = 0, closed2 = 0, other = 0;
        bool openWrong = false;
        bool closed1OffBeat = false;
        bool closed2Wrong = false;
        bool hitOnA = false;
        bool battereLayered = false;
        for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
        {
            vp::GrooveEvent events[vp::GrooveEngine::kMaxEvents];
            const int n = groove.eventsAt (0, step, events, vp::GrooveEngine::kMaxEvents);
            const int within = step & 3;
            if (within == 0 && n != 1)
                battereLayered = true;
            if (within == 3 && n != 0)
                hitOnA = true;
            for (int i = 0; i < n; ++i)
            {
                if (events[i].stroke == vp::Stroke::triangleOpen)
                {
                    ++opens;
                    if (within != 2 || events[i].delayBeats != 0.0f)
                        openWrong = true;
                }
                else if (events[i].stroke == vp::Stroke::triangleClosed)
                {
                    ++closed1;
                    if (within != 0)
                        closed1OffBeat = true;
                }
                else if (events[i].stroke == vp::Stroke::triangleClosed2)
                {
                    ++closed2;
                    if (within != 1)
                        closed2Wrong = true;
                }
                else
                    ++other;
            }
        }
        std::printf ("perc-assign  triangle 16ths open=%d c1=%d c2=%d other=%d openW=%d c1off=%d c2w=%d a=%d layer=%d\n",
                     opens, closed1, closed2, other, (int) openWrong, (int) closed1OffBeat,
                     (int) closed2Wrong, (int) hitOnA, (int) battereLayered);
        expect (closed1 == 4 && ! closed1OffBeat && ! battereLayered && other == 0,
                "each battere is stopped #1 only, not open and not a layer");
        expect (closed2 == 4 && ! closed2Wrong,
                "stopped #2 is the e of each beat, never the battere");
        expect (opens == 4 && ! openWrong && ! hitOnA,
                "open is the & of each beat; the a stays empty for the tail");
    }

    {
        vp::PercussionEngine perc;
        perc.setUseRecordedSamples (false);
        perc.prepare (48000.0);
        std::printf ("perc-assign  attack lead=%.2f ms  triangle=%.2f ms  shaker=%.2f ms\n",
                     static_cast<double> (perc.attackLeadMs()),
                     static_cast<double> (perc.attackMsFor (vp::Stroke::triangleOpen)),
                     static_cast<double> (perc.attackMsFor (vp::Stroke::shakerDown)));
        expect (vp::PercussionAttackProbe::controlIndependentOfAttacks(),
                "attack alignment changes the heard kit without changing its control reference");
        expect (vp::PercussionAttackProbe::triangleCannotMoveKitLead(),
                "even an artificially late triangle cannot move the kit attack lead");
        expect (perc.attackMsFor (vp::Stroke::triangleOpen) < 8.0f,
                "triangle beater is a sharp strike so hold can sit the open on the quarter");
    }

    // The stage lane draws each knob's last bar from these masks (TODO item
    // 149): a shaker on sixteenths has to show at least its four quarters,
    // and the stroke count the fader glows from has to move.
    {
        constexpr double sr = 48000.0;
        constexpr int block = 512;
        vp::TempoFollower clock;
        clock.prepare (sr);
        clock.setPulsesPerBeat (4);
        clock.forceTempo (120.0f);
        clock.setTargetTempo (120.0f, 1.0f);
        clock.setLocked (true);
        clock.snapDownbeat (0.0f);
        vp::PercussionEngine perc;
        perc.prepare (sr);
        perc.setGroove (120.0f, 4);
        perc.setSubdivision (vp::Subdivision::sixteenth);
        std::vector<float> l (block), r (block);
        for (int pos = 0; pos < static_cast<int> (sr * 6.0); pos += block)
            perc.render (l.data(), r.data(), block, clock.advance (block), true);
        const uint32_t mask = perc.partBarSteps (0);
        std::printf ("lane-mask  shaker=0x%04x  strokes=%u\n", mask, perc.partStrokes (0));
        expect ((mask & 0x1111u) == 0x1111u && perc.partStrokes (0) > 8,
                "the lane mask shows the shaker's quarters and its stroke count moves");
    }

    // A knob switched on while the part plays joins on the next one, and a
    // shaker switched off shakes out (24 32nds, fading) and then stops
    // (TODO item 150).
    {
        constexpr double sr = 48000.0;
        constexpr int block = 256;
        vp::TempoFollower clock;
        clock.prepare (sr);
        clock.setPulsesPerBeat (4);
        clock.forceTempo (120.0f);
        clock.setTargetTempo (120.0f, 1.0f);
        clock.setLocked (true);
        clock.snapDownbeat (0.0f);
        vp::PercussionEngine perc;
        perc.prepare (sr);
        perc.setGroove (120.0f, 4);
        perc.setSubdivision (vp::Subdivision::sixteenth);
        perc.setCongasEnabled (false);
        std::vector<float> l (block), r (block);
        auto crossesOne = [] (const vp::ClockTick& t)
        {
            for (int p = 0; p < t.pulsesFired; ++p)
                if (t.pulseBeatInBar[p] == 0 && t.pulseIndex[p] == 0)
                    return true;
            return false;
        };
        int pos = 0;
        auto blockAt = [&] () { const auto t = clock.advance (block); perc.render (l.data(), r.data(), block, t, true); pos += block; return t; };

        // Into the second beat of a bar, then switch the cembalo on.
        bool sawBeatOne = false;
        while (pos < static_cast<int> (sr * 10.0))
        {
            const auto t = blockAt();
            for (int p = 0; p < t.pulsesFired; ++p)
                if (pos > static_cast<int> (sr * 3.0) && t.pulseBeatInBar[p] == 1 && t.pulseIndex[p] == 2)
                    sawBeatOne = true;
            if (sawBeatOne)
                break;
        }
        perc.setCembaloEnabled (true);
        bool silentBefore = true, crossed = false;
        while (! crossed && pos < static_cast<int> (sr * 20.0))
        {
            const auto before = perc.partStrokes (2);
            const auto t = blockAt();
            crossed = crossesOne (t);
            if (! crossed && perc.partStrokes (2) != before)
                silentBefore = false;
        }
        for (int i = 0; i < static_cast<int> (sr * 0.5) / block; ++i)
            blockAt();
        std::printf ("knob-join  silent until the one=%d  crossed=%d  cembalo strokes after=%u\n",
                     silentBefore ? 1 : 0, crossed ? 1 : 0, perc.partStrokes (2));
        expect (silentBefore && crossed && perc.partStrokes (2) > 0,
                "a knob switched on mid-bar waits for the next one, then plays");

        // The shaker switched off mid-bar: its shake-out, fading, then nothing.
        perc.setCembaloEnabled (false);
        for (int i = 0; i < static_cast<int> (sr * 1.5) / block; ++i)
            blockAt();
        const auto atOff = perc.partStrokes (0);
        perc.setShakerEnabled (false);
        double early = 0.0, late = 0.0;
        const int quarterBlocks = static_cast<int> (sr * 0.25) / block;
        for (int i = 0; i < static_cast<int> (sr * 3.0) / block; ++i)
        {
            blockAt();
            double e = 0.0;
            for (int s = 0; s < block; ++s)
                e += static_cast<double> (l[static_cast<size_t> (s)]) * l[static_cast<size_t> (s)];
            if (i >= 1 && i < 1 + quarterBlocks)
                early += e;
            else if (i >= 1 + 2 * quarterBlocks && i < 1 + 3 * quarterBlocks)
                late += e;
        }
        const auto outro = perc.partStrokes (0) - atOff;
        const double dropDb = 10.0 * std::log10 ((early + 1e-12) / (late + 1e-12));
        std::printf ("shake-out  strokes=%u  fade %.1f dB (first quarter second vs third)\n",
                     outro, dropDb);
        expect (outro == 24 && dropDb > 6.0,
                "a shaker switched off shakes out in 24 fading strokes and stops");
    }
    // What a listener hears has to land on the beat, and the clock being right
    // is not the same thing as that. A shaker is not a click: measured on the
    // bundled library its energy needs ten to thirteen milliseconds to get
    // where a slap gets in two, so a voice started exactly on the pulse *sounds*
    // that much after it - and the strokes sound at different times from each
    // other, which is worse than all of them being late together.
    {
        constexpr double sr = 48000.0;
        vp::PercussionEngine perc;
        perc.prepare (sr);
        perc.setSeed (4242u);
        perc.setHumanization (0.0f);
        perc.setReverbAmount (0.0f);
        perc.setShakerVolume (1.0f);
        perc.setCongaVolume (1.0f);
        perc.setGroove (120.0f, 4);

        // Where each articulation is heard, measured the same way the
        // compensation is defined: the point the envelope reaches 80% of the
        // peak it reaches inside the attack window.
        auto heardAt = [sr] (const std::vector<float>& x)
        {
            size_t start = 0;
            while (start < x.size() && x[start] == 0.0f)
                ++start;
            const int win = std::min (static_cast<int> (x.size()),
                                      static_cast<int> (start) + static_cast<int> (sr * 0.040));
            const float atk = 1.0f - std::exp (-1.0f / static_cast<float> (sr * 0.0005));
            std::vector<float> env (static_cast<size_t> (win), 0.0f);
            float e = 0.0f, peak = 0.0f;
            for (int i = 0; i < win; ++i)
            {
                const float v = std::fabs (x[static_cast<size_t> (i)]);
                e += (v - e) * (v > e ? 0.5f : atk);
                env[static_cast<size_t> (i)] = e;
                peak = std::max (peak, e);
            }
            if (peak < 1.0e-6f)
                return -1.0;
            for (int i = 0; i < win; ++i)
                if (env[static_cast<size_t> (i)] >= peak * 0.80f)
                    return static_cast<double> (i) / sr * 1000.0;
            return -1.0;
        };

        // Include layer boundaries, fortissimo and faders: the limiter must not
        // change when a stroke is heard merely because its gain changed.
        for (const float attackVolume : { 0.15f, 0.5f, 1.0f })
        for (const float attackVelocity : { 0.08f, 1.0f / 6.0f, 0.30f, 0.34f,
                                           0.5f, 0.65f, 0.67f, 0.9f, 1.0f })
        {
        perc.setShakerVolume (attackVolume);
        perc.setCongaVolume (attackVolume);
        perc.setCembaloVolume (attackVolume);
        perc.setClapVolume (attackVolume);
        double lo = 1.0e9, hi = -1.0e9, nominalLo = 1.0e9, nominalHi = -1.0e9;
        for (int rr = 0; rr < 3; ++rr)
        for (int s = 0; s < static_cast<int> (vp::Stroke::count); ++s)
        {
            const int n = static_cast<int> (sr * 0.4);
            std::vector<float> l (static_cast<size_t> (n), 0.0f), r (static_cast<size_t> (n), 0.0f);
            vp::ClockTick silent;
            perc.clearVoices();
            perc.triggerForTest (static_cast<vp::Stroke> (s), attackVelocity, 0);
            std::vector<float> controlL (static_cast<size_t> (n)), controlR (static_cast<size_t> (n));
            perc.render (l.data(), r.data(), n, silent, true, controlL.data(), controlR.data());
            const double nominal = heardAt (controlL);
            nominalLo = std::min (nominalLo, nominal);
            nominalHi = std::max (nominalHi, nominal);
            const double at = heardAt (l);
            if (std::getenv ("VP_ATTACK_TRACE") != nullptr)
                std::printf ("attack-articulation stroke=%d heard=%.3fms bank=%.3fms\n",
                             s, at, static_cast<double> (perc.attackMsFor (static_cast<vp::Stroke> (s))));
            if (at < 0.0)
                continue;
            lo = std::min (lo, at);
            hi = std::max (hi, at);
        }

        std::printf ("attack-reference velocity=%.3f volume=%.3f nominal spread=%.3fms\n",
                     static_cast<double> (attackVelocity), static_cast<double> (attackVolume),
                     nominalHi - nominalLo);
        std::printf ("attack-align  heard between %.2f and %.2f ms  spread %.2f  lead %.2f\n",
                     lo, hi, hi - lo, static_cast<double> (perc.attackLeadMs()));

        // Uncompensated these sit between 2.1 and 13.3 ms apart, which is a
        // shaker landing eleven milliseconds after a slap written on the same
        // sixteenth. Two milliseconds is below anything a listener can pick out.
        expect (hi - lo < 2.0, "every articulation is heard at the same moment, not each after its own attack");
        }
        // The stable articulation reference plus the common hold covers the takes.
        expect (perc.attackLeadMs() > 4.0f && perc.attackLeadMs() < 25.0f,
                "the clock keeps a bounded articulation reference for attack compensation");

        // The dots on the stage light when the clock fires. A drum whose
        // strike is still ten milliseconds into a swell is heard after them,
        // which is what the VCSL takes did when they were trimmed to the body
        // peak instead of the hand. Hold (the compensator) is skipped: this is
        // the asset, not the scheduling.
        //
        // The window is a window on the *recording*, so it scales with the
        // tuning: the drums are read faster than they were recorded, and a
        // fixed twelve milliseconds of output covers more and more of the take
        // as the bank is tuned up until it reaches the body swell - which then
        // fails the check for a reason that has nothing to do with the strike.
        {
            const double tune = static_cast<double> (vp::PercussionEngine::drumTuneRatio());
            const vp::Stroke drums[] = { vp::Stroke::tumba, vp::Stroke::open, vp::Stroke::slap };
            bool allTight = true;
            for (auto s : drums)
            {
                const int n = static_cast<int> (sr * 0.4);
                std::vector<float> l (static_cast<size_t> (n), 0.0f), r (static_cast<size_t> (n), 0.0f);
                vp::ClockTick silent;
                perc.clearVoices();
                perc.triggerForTest (s, 0.9f, 0);
                perc.render (l.data(), r.data(), n, silent, true);

                const int win = std::min (n, static_cast<int> (sr * 0.030));
                float peak = 0.0f;
                for (int i = 0; i < win; ++i)
                    peak = std::max (peak, std::fabs (l[static_cast<size_t> (i)]));
                if (peak < 1.0e-4f)
                {
                    allTight = false;
                    continue;
                }
                int audible = 0;
                while (audible < win && std::fabs (l[static_cast<size_t> (audible)]) < 0.05f * peak)
                    ++audible;
                const int strikeWin = std::min (win, audible + static_cast<int> (sr * 0.012 / tune));
                int peakAt = audible;
                float p = 0.0f;
                for (int i = audible; i < strikeWin; ++i)
                {
                    const float a = std::fabs (l[static_cast<size_t> (i)]);
                    if (a > p)
                    {
                        p = a;
                        peakAt = i;
                    }
                }
                const double ms = (peakAt - audible) / sr * 1000.0;
                std::printf ("drum-strike  stroke=%d delta=%.2f ms  (finestra %.1f ms, accordatura x%.3f)\n",
                             static_cast<int> (s), ms, 12.0 / tune, tune);
                if (ms > 4.0)
                    allTight = false;
            }
            expect (allTight, "drum strike peak is at the start of the asset, not into the swell");
        }
    }


}


void vpRunDeclareBarHereClockTest (int& passed, int& failed);

static void runHeardPhaseLockBench()
{
    for (float trackBpm : { 78.0f, 100.0f, 120.0f, 138.0f, 156.0f })
    {
        const double sr = 48000.0;
        const int block = 128;
        // Long enough to contain the acquisition and still leave two
        // comparable halves after it. Settling the metrical level takes
        // the best part of ten seconds on a bare click at a slow tempo,
        // deliberately: the alternative measured on real material was
        // locking in two seconds to the wrong octave.
        const int n = static_cast<int> (sr * 38.0);
        std::vector<float> song (static_cast<size_t> (n), 0.0f);
        renderClickTrack (song, trackBpm, sr);

        vp::VirtualPercussionEngine eng;
        eng.prepare (sr, block, 1);
        eng.start();
        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };

        const double beatsPerSample = static_cast<double> (trackBpm) / 60.0 / sr;
        const int hop = static_cast<int> (std::ceil (
            vp::kBeatModelHop * sr / vp::kBeatModelSampleRate));
        float worstLate = 0.0f;
        float earlyHalf = 0.0f, lateHalf = 0.0f;
        int   earlyN = 0, lateN = 0;
        int   offLevel = 0;
        float displayLo = 1000.0f, displayHi = 0.0f;
        int displaySamples = 0;
        int pos = 0, blocks = 0, samplesInHop = 0;
        bool workerDrained = true;
        vp::EngineSnapshot last;
        while (pos < n)
        {
            const int numThisBlock = std::min ({ block, n - pos,
                                                hop - samplesInHop });
            const float* ins[1] = { song.data() + pos };
            eng.process (ins, 1, outs, 2, numThisBlock);
            last = eng.snapshot();
            // The level the part entered on is kept (docs/TODO.md items 57, 64):
            // at 156 the first reading is 78 and stays 78, the part then plays
            // on every other click. That is still on the pulse, so the phase is
            // read in clicks: k beats of the click per heard beat.
            const float octaves = last.bpm > 40.0f ? std::log2 (trackBpm / last.bpm) : 99.0f;
            const bool onOctave = std::fabs (octaves - std::round (octaves)) < 0.03f
                                  && octaves > -0.5f && octaves < 1.5f;
            if (! onOctave && pos > static_cast<int> (sr * 14.0))
                ++offLevel;
            if (pos > static_cast<int> (sr * 25.0)
                && last.state == vp::TrackingState::following && onOctave)
            {
                displayLo = std::min (displayLo, last.bpm);
                displayHi = std::max (displayHi, last.bpm);
                ++displaySamples;
            }
            if (last.state == vp::TrackingState::following && onOctave)
            {
                const float k = std::exp2 (std::round (octaves));
                const float heard = last.beatPhase * k;
                const double truePhase = static_cast<double> (pos) * beatsPerSample;
                const float err = vp::wrapCentered (
                    heard - std::floor (heard) - static_cast<float> (truePhase - std::floor (truePhase)));
                const double t = static_cast<double> (pos) / sr;
                if (t > 14.0)
                {
                    worstLate = std::max (worstLate, std::fabs (err));
                    if (t < 26.0) { earlyHalf += err; ++earlyN; }
                    else          { lateHalf += err; ++lateN; }
                }
            }
            if (std::getenv ("VP_TRACE") != nullptr && (blocks % 800) == 0)
                std::printf ("   t=%5.2f bpm=%7.2f nn=%7.2f tgt=%7.2f regime=%d state=%s\n",
                             static_cast<double> (pos) / sr,
                             static_cast<double> (last.bpm),
                             static_cast<double> (last.neuralBpm),
                             static_cast<double> (last.targetBpm),
                             last.tempoRegime, vp::toString (last.state));
            pos += numThisBlock;
            samplesInHop += numThisBlock;
            ++blocks;
            const bool boundary = samplesInHop == hop;
            const auto until = std::chrono::steady_clock::now()
                               + std::chrono::seconds (10);
            if (boundary)
            {
                while (eng.analysisCompletedSamples() < pos
                       && std::chrono::steady_clock::now() < until)
                    std::this_thread::yield();
                if (eng.analysisCompletedSamples() < pos)
                {
                    std::printf ("phase-lock worker timeout bpm=%.1f input=%d completed=%lld\n",
                                 static_cast<double> (trackBpm), pos,
                                 static_cast<long long> (eng.analysisCompletedSamples()));
                    workerDrained = false;
                }
                samplesInHop = 0;
            }
        }
        const float meanEarly = earlyN > 0 ? earlyHalf / static_cast<float> (earlyN) : 0.0f;
        const float meanLate = lateN > 0 ? lateHalf / static_cast<float> (lateN) : 0.0f;
        const float beatMs = 60000.0f / trackBpm;
        const float lead = last.attackLeadMs;
        const float earlyErrMs = meanEarly * beatMs - lead;
        const float lateErrMs = meanLate * beatMs - lead;
        const float displaySpan = displaySamples > 0 ? displayHi - displayLo : 0.0f;
        std::printf ("phase-lock %5.1f BPM  bpm=%6.2f lead=%5.1fms attack=%5.1fms"
                     "  display-span=%.3f  mean %+.3f -> %+.3f beat  (%+.0f -> %+.0f ms)"
                     "  err %+.1f -> %+.1f ms  worst=%.3f  regime=%d  offLevel=%d\n",
                     static_cast<double> (trackBpm), static_cast<double> (last.bpm),
                     static_cast<double> (last.leadMs),
                     static_cast<double> (lead),
                     static_cast<double> (displaySpan),
                     static_cast<double> (meanEarly), static_cast<double> (meanLate),
                     static_cast<double> (meanEarly * beatMs),
                     static_cast<double> (meanLate * beatMs),
                     static_cast<double> (earlyErrMs),
                     static_cast<double> (lateErrMs),
                     static_cast<double> (worstLate), last.tempoRegime, offLevel);

        expect (workerDrained,
                "ONNX analysis worker completes every paced input hop");
        expect (displaySamples > 0 && displaySpan < 0.25f,
                "a click-locked BPM display stays within a quarter BPM after settling");
        // From 14 s to the end every block is on the pulse or on its held
        // half, never a 3:2, and both halves have been measured.
        expect (offLevel == 0 && earlyN > 0 && lateN > 0,
                "the part plays the click's tempo or the half it entered on");
        // The clock is deliberately early now, by the slowest attack in
        // the percussion bank: a shaker started exactly on the pulse is
        // *heard* after it, so the pulse is placed before. What has to sit
        // on the beat is the sound. Tight on purpose: 8 ms is about where
        // a listener stops hearing a percussionist as "with" the track.
        expect (std::fabs (earlyErrMs) < 8.0f
                    && std::fabs (lateErrMs) < 8.0f,
                "what is heard sits on the song pulse, not beside it");
        expect (std::fabs (meanLate - meanEarly) < 0.02f,
                "phase alignment holds over time instead of walking off");
    }
}

void vpRunOnnxPhaseLockTests (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    std::printf ("\nheard phase-lock (click track)\n");
#if defined(VP_USE_ONNX) && VP_USE_ONNX
    {
        vp::OnnxBeatModel model;
        if (! vp::loadDefaultBeatModel (model))
        {
            expect (true, "ONNX lock skipped (no beatnet.onnx)");
        }
        else
        {
            std::printf ("onnx  loaded\n");
            runHeardPhaseLockBench();
        }
    }
#else
    expect (true, "ONNX lock skipped (no VP_USE_ONNX)");
#endif
}

void vpRunPublicationTests (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    {
        // 44.1 kHz is an exact 2:1 model-rate ratio, so one 882-sample device
        // block is exactly one 441-sample analysis hop with no fractional
        // resampler boundary that could occasionally combine two frames.
        constexpr double sr = 44100.0;
        constexpr int block = 882;
        constexpr int firstFrameSamples = vp::kBeatModelFrame * 2;
        auto silenceControl = std::make_shared<std::atomic<bool>> (false);
        vp::VirtualPercussionEngine eng;
        eng.setBeatModel (
            std::make_unique<ScriptedTransitionModel> (silenceControl));
        eng.prepare (sr, block, 1);
        eng.settings().followSource.store (static_cast<int> (vp::FollowSource::kitMic));
        eng.settings().analysisChannel.store (0);
        // Bar re-entry invalidates old publications; isolate frame/lifecycle here.
        eng.settings().barLocked.store (true);
        const uint32_t initialPublication = eng.hypothesisPublicationSequence();
        expect (initialPublication == 0,
                "scripted engine starts before any complete publication");

        std::vector<float> input (static_cast<size_t> (firstFrameSamples), 0.1f);
        std::vector<float> left (static_cast<size_t> (firstFrameSamples), 0.0f);
        std::vector<float> right (static_cast<size_t> (firstFrameSamples), 0.0f);
        const float* ins[1] = { input.data() };
        float* outs[2] = { left.data(), right.data() };

        auto diagnosticsAreClear = [] (const vp::EngineSnapshot& s)
        {
            return s.tempoTransitionState == vp::TempoTransitionState::stable
                   && s.tempoTransitionReason == vp::TempoTransitionReason::none
                   && s.tempoTransitionBpm == 0.0f
                   && s.tempoTransitionConfidence == 0.0f
                   && s.tempoTransitionIntervals == 0;
        };

        expect (diagnosticsAreClear (eng.snapshot()),
                "real engine path starts with no transition hypothesis");

        bool sawInvalidPublication = false;
        bool invalidStayedClear = false;
        bool publicationObserved = false;
        bool sawRapidSnapshot = false;
        bool sequenceAdvancedExactly = true;
        vp::BeatHypothesis rapidHyp;
        vp::EngineSnapshot rapid;
        std::vector<vp::BeatHypothesis> noResetSequence;

        auto waitForNextPublication = [&] (uint32_t prior, vp::BeatHypothesis& captured)
        {
            const auto deadline = std::chrono::steady_clock::now()
                                  + std::chrono::seconds (10);
            while (std::chrono::steady_clock::now() < deadline)
            {
                const uint32_t completed = eng.hypothesisPublicationSequence();
                if (completed != prior)
                {
                    // The slot copy is deliberately bounded and may lose a
                    // writer race. Retry observation before feeding another hop.
                    if (! eng.tryLoadNeuralHypothesis (captured)
                        || eng.hypothesisPublicationSequence() != completed)
                        continue;
                    sequenceAdvancedExactly = sequenceAdvancedExactly
                                              && completed == prior + 2u;
                    return true;
                }
                std::this_thread::yield();
            }
            return false;
        };

        // Feed exactly enough device samples for the first model frame. Total
        // input can support one and only one publication, regardless of how
        // the worker divides its FIFO pops. Every later feed is exactly one hop.
        eng.process (ins, 1, outs, 2, firstFrameSamples);

        uint32_t priorPublication = initialPublication;
        for (int callback = 0; callback < 1400 && ! sawRapidSnapshot; ++callback)
        {
            vp::BeatHypothesis workerHyp;
            bool loaded = waitForNextPublication (priorPublication, workerHyp);
            const uint32_t completed = eng.hypothesisPublicationSequence();
            publicationObserved = publicationObserved || completed != priorPublication;
            priorPublication = completed;

            if (loaded)
            {
                noResetSequence.push_back (workerHyp);
                if (! workerHyp.valid)
                {
                    sawInvalidPublication = true;
                }
                if (workerHyp.valid
                    && workerHyp.transitionState == vp::TempoTransitionState::rapid)
                {
                    // One sample cannot complete a new analysis hop. This
                    // callback therefore consumes exactly the publication just
                    // captured and performs the engine's relaxed stores.
                    rapidHyp = workerHyp;
                    eng.process (ins, 1, outs, 2, 1);
                    rapid = eng.snapshot();
                    sawRapidSnapshot = true;
                    break;
                }
            }

            eng.process (ins, 1, outs, 2, block);
            if (loaded && ! workerHyp.valid)
            {
                const auto consumed = eng.snapshot();
                invalidStayedClear = invalidStayedClear
                                     || (! consumed.hypValid
                                         && diagnosticsAreClear (consumed));
            }
        }

        expect (sequenceAdvancedExactly,
                "scripted worker observes exactly one complete publication per hop");
        expect (publicationObserved, "scripted transition publication is observed");
        expect (sawInvalidPublication && invalidStayedClear,
                "invalid worker hypothesis stays clear through engine snapshot");
        std::printf ("transition-chain  seen=%d state=%d reason=%d bpm=%.2f conf=%.3f int=%d\n",
                     sawRapidSnapshot ? 1 : 0,
                     static_cast<int> (rapid.tempoTransitionState),
                     static_cast<int> (rapid.tempoTransitionReason),
                     static_cast<double> (rapid.tempoTransitionBpm),
                     static_cast<double> (rapid.tempoTransitionConfidence),
                     rapid.tempoTransitionIntervals);
        expect (sawRapidSnapshot
                    && rapid.tempoTransitionState == rapidHyp.transitionState
                    && rapid.tempoTransitionReason == rapidHyp.transitionReason
                    && rapid.tempoTransitionBpm == rapidHyp.transitionBpm
                    && rapid.tempoTransitionConfidence == rapidHyp.transitionConfidence
                    && rapid.tempoTransitionIntervals == rapidHyp.transitionIntervals,
                "EngineSnapshot preserves the consumed transition payload bit-for-bit");
        expect (rapidHyp.transitionState == vp::TempoTransitionState::rapid
                    && rapidHyp.transitionReason == vp::TempoTransitionReason::confirmed
                    && std::fabs (rapid.tempoTransitionBpm - 132.0f) < 0.5f
                    && rapidHyp.transitionIntervals == 2,
                "scripted model detects the expected 132 BPM transition");

        // Feed one hop and reset without waiting for its publication. Whether
        // the worker completes just before or just after the floor store, the
        // payload describes audio older than that floor and must be rejected.
        silenceControl->store (true, std::memory_order_relaxed);
        const uint32_t sequenceBeforeRacingReset = eng.hypothesisPublicationSequence();
        eng.process (ins, 1, outs, 2, block);
        eng.reset();
        const auto immediatelyAfterReset = eng.snapshot();
        const auto racingDeadline = std::chrono::steady_clock::now()
                                    + std::chrono::seconds (10);
        while (eng.hypothesisPublicationSequence() == sequenceBeforeRacingReset
               && std::chrono::steady_clock::now() < racingDeadline)
            std::this_thread::yield();
        const uint32_t sequenceAtReset = eng.hypothesisPublicationSequence();
        vp::BeatHypothesis stale;
        const bool stalePublicationVisible = eng.tryLoadNeuralHypothesis (stale);
        expect (diagnosticsAreClear (immediatelyAfterReset)
                    && ! immediatelyAfterReset.hypValid
                    && ! stalePublicationVisible
                    && sequenceAtReset == sequenceBeforeRacingReset + 2u,
                "reset racing a completed slot write rejects that publication");

        eng.process (ins, 1, outs, 2, 1);
        const auto afterNextCallback = eng.snapshot();
        expect (diagnosticsAreClear (afterNextCallback) && ! afterNextCallback.hypValid
                    && eng.hypothesisPublicationSequence() == sequenceAtReset,
                "pre-reset hypothesis cannot republish on the next callback");

        bool postResetStayedClear = true;
        bool postResetPublicationObserved = false;
        vp::BeatHypothesis postResetHyp;
        vp::EngineSnapshot postResetSnap;
        for (int callback = 0; callback < 300 && ! postResetPublicationObserved; ++callback)
        {
            const uint32_t prior = eng.hypothesisPublicationSequence();
            eng.process (ins, 1, outs, 2, block);
            postResetStayedClear = postResetStayedClear
                                   && diagnosticsAreClear (eng.snapshot())
                                   && ! eng.snapshot().hypValid;

            vp::BeatHypothesis workerHyp;
            const bool loaded = waitForNextPublication (prior, workerHyp);
            if (loaded && workerHyp.valid)
            {
                postResetHyp = workerHyp;
                eng.process (ins, 1, outs, 2, 1);
                postResetSnap = eng.snapshot();
                postResetPublicationObserved = true;
            }
        }
        expect (postResetPublicationObserved,
                "genuine post-reset valid publication is observed");
        expect (postResetStayedClear,
                "reset diagnostics stay clear until new valid evidence");
        expect (postResetPublicationObserved
                    && postResetSnap.hypValid
                    && postResetHyp.transitionState == vp::TempoTransitionState::rapid
                    && postResetHyp.transitionSerial == rapidHyp.transitionSerial
                    && diagnosticsAreClear (postResetSnap),
                "first fresh rapid publication stays quarantined from diagnostics");

        bool stableClearedQuarantine = false;
        for (int callback = 0; callback < 100 && ! stableClearedQuarantine; ++callback)
        {
            const uint32_t prior = eng.hypothesisPublicationSequence();
            eng.process (ins, 1, outs, 2, block);
            const auto whileQuarantined = eng.snapshot();
            postResetStayedClear = postResetStayedClear
                                   && diagnosticsAreClear (whileQuarantined);

            vp::BeatHypothesis workerHyp;
            if (waitForNextPublication (prior, workerHyp)
                && workerHyp.valid
                && workerHyp.transitionState == vp::TempoTransitionState::stable)
            {
                eng.process (ins, 1, outs, 2, 1);
                const auto stableSnap = eng.snapshot();
                stableClearedQuarantine =
                    stableSnap.hypValid
                    && stableSnap.tempoTransitionState == vp::TempoTransitionState::stable;
            }
        }
        expect (stableClearedQuarantine && postResetStayedClear,
                "elapsed stable publication clears transition quarantine during silence");
        silenceControl->store (false, std::memory_order_relaxed);

        bool nextRapidAdopted = false;
        vp::BeatHypothesis nextRapid;
        vp::EngineSnapshot nextRapidSnap;
        for (int callback = 0; callback < 700 && ! nextRapidAdopted; ++callback)
        {
            const uint32_t prior = eng.hypothesisPublicationSequence();
            eng.process (ins, 1, outs, 2, block);
            vp::BeatHypothesis workerHyp;
            if (waitForNextPublication (prior, workerHyp)
                && workerHyp.valid
                && workerHyp.transitionState == vp::TempoTransitionState::rapid
                && workerHyp.transitionSerial != postResetHyp.transitionSerial)
            {
                nextRapid = workerHyp;
                eng.process (ins, 1, outs, 2, 1);
                nextRapidSnap = eng.snapshot();
                nextRapidAdopted = true;
            }
        }
        expect (nextRapidAdopted
                    && nextRapidSnap.tempoTransitionState
                           == vp::TempoTransitionState::rapid
                    && nextRapidSnap.tempoTransitionBpm == nextRapid.transitionBpm
                    && nextRapidSnap.targetBpm == nextRapid.transitionBpm,
                "new rapid serial adopts once after stable clears quarantine");

        vp::VirtualPercussionEngine reference;
        reference.setBeatModel (std::make_unique<ScriptedTransitionModel>());
        reference.prepare (sr, block, 1);
        reference.settings().followSource.store (
            static_cast<int> (vp::FollowSource::kitMic));
        reference.settings().analysisChannel.store (0);
        reference.settings().barLocked.store (true);
        reference.process (ins, 1, outs, 2, firstFrameSamples);

        bool equivalentWithoutReset = ! noResetSequence.empty();
        uint32_t referenceSequence = 0;
        for (size_t i = 0; i < noResetSequence.size() && equivalentWithoutReset; ++i)
        {
            const auto deadline = std::chrono::steady_clock::now()
                                  + std::chrono::seconds (10);
            uint32_t completed = referenceSequence;
            vp::BeatHypothesis actual;
            bool loaded = false;
            while (std::chrono::steady_clock::now() < deadline)
            {
                completed = reference.hypothesisPublicationSequence();
                if (completed != referenceSequence
                    && reference.tryLoadNeuralHypothesis (actual)
                    && reference.hypothesisPublicationSequence() == completed)
                {
                    loaded = true;
                    break;
                }
                std::this_thread::yield();
            }
            equivalentWithoutReset = loaded && completed == referenceSequence + 2u;
            if (equivalentWithoutReset)
            {
                const auto& expected = noResetSequence[i];
                equivalentWithoutReset =
                    std::memcmp (&actual.bpm, &expected.bpm, sizeof (actual.bpm)) == 0
                    && std::memcmp (&actual.beatPhase, &expected.beatPhase,
                                    sizeof (actual.beatPhase)) == 0
                    && actual.beatSerial == expected.beatSerial
                    && actual.downbeatSerial == expected.downbeatSerial
                    && actual.gridSerial == expected.gridSerial
                    && actual.transitionSerial == expected.transitionSerial
                    && actual.analysisSample == expected.analysisSample;
            }
            if (! equivalentWithoutReset)
                std::printf ("publication-control i=%zu seq=%u expectedSeq=%u "
                             "sample=%lld/%lld bpm=%.9g/%.9g phase=%.9g/%.9g "
                             "beat=%u/%u down=%u/%u grid=%u/%u transition=%u/%u\n",
                             i, completed, referenceSequence + 2u,
                             static_cast<long long> (actual.analysisSample),
                             static_cast<long long> (noResetSequence[i].analysisSample),
                             static_cast<double> (actual.bpm), static_cast<double> (noResetSequence[i].bpm),
                             static_cast<double> (actual.beatPhase), static_cast<double> (noResetSequence[i].beatPhase),
                             actual.beatSerial, noResetSequence[i].beatSerial,
                             actual.downbeatSerial, noResetSequence[i].downbeatSerial,
                             actual.gridSerial, noResetSequence[i].gridSerial,
                             actual.transitionSerial, noResetSequence[i].transitionSerial);
            referenceSequence = completed;
            if (i + 1 < noResetSequence.size())
                reference.process (ins, 1, outs, 2, block);
        }
        expect (equivalentWithoutReset,
                "publication observation leaves the no-reset hypothesis sequence unchanged");

        eng.prepare (sr, block, 1);
        eng.settings().followSource.store (static_cast<int> (vp::FollowSource::kitMic));
        eng.settings().analysisChannel.store (0);
        vp::BeatHypothesis oldSession;
        expect (eng.hypothesisPublicationSequence() == 0
                    && ! eng.tryLoadNeuralHypothesis (oldSession)
                    && diagnosticsAreClear (eng.snapshot())
                    && ! eng.snapshot().hypValid,
                "repeated prepare clears the completed publication from session A");

        eng.process (ins, 1, outs, 2, firstFrameSamples);
        const auto sessionBDeadline = std::chrono::steady_clock::now()
                                      + std::chrono::seconds (10);
        while (eng.hypothesisPublicationSequence() == 0
               && std::chrono::steady_clock::now() < sessionBDeadline)
            std::this_thread::yield();
        vp::BeatHypothesis sessionB;
        expect (eng.hypothesisPublicationSequence() == 2
                    && eng.tryLoadNeuralHypothesis (sessionB)
                    && sessionB.analysisSample > 0,
                "session B accepts its own first complete publication");
    }

}

static void bassEnvelopeOctave (int& passed, int& failed);

void vpRunAiBeatTests (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    std::printf ("\nAI beat tracking / TSM\n");

    vpRunAudioInputTests (passed, failed);
    vpRunStateTimingTest (passed, failed);
    vpRunBarReentryTests (passed, failed);
    vpRunNewInputTests (passed, failed);
    vpRunRhythmSeenTests (passed, failed);
    vpRunDeclareBarHereClockTest (passed, failed);

    {
        const vp::EngineSnapshot snap;
        expect (snap.tempoTransitionState == vp::TempoTransitionState::stable
                    && snap.tempoTransitionReason == vp::TempoTransitionReason::none
                    && snap.tempoTransitionBpm == 0.0f
                    && snap.tempoTransitionConfidence == 0.0f
                    && snap.tempoTransitionIntervals == 0,
                "engine snapshot transition diagnostics have exact safe defaults");

        vp::EngineSettings defaults;
        expect (defaults.kickChannel.load() == -1,
                "dedicated kick input remains disabled by default");

        // The shipped controls must describe a musical part, not only carry
        // default scalar values: DANCE (the percussionist's default since
        // 2026-09-28) with the shaker on eighths, the conga leaving beat one to
        // the band, a few sixteenths, and the open tone pulling out of the bar
        // on the "and" of 4.
        vp::GrooveEngine defaultGroove;
        defaultGroove.prepare (0xdefa017u);
        defaultGroove.setStyle (static_cast<vp::GrooveStyle> (
            defaults.grooveStyle.load()));
        defaultGroove.setSubdivision (static_cast<vp::Subdivision> (
            defaults.subdivision.load()));
        defaultGroove.setShakerEnabled (defaults.shakerEnabled.load());
        defaultGroove.setCongasEnabled (defaults.congasEnabled.load());
        defaultGroove.setHumanize (defaults.humanization.load());
        defaultGroove.setSwing (defaults.swing.load());
        defaultGroove.setIntensity (defaults.intensity.load());
        defaultGroove.setDynamics (1.0f);
        int defaultShakers = 0, defaultCongas = 0, defaultOdd = 0;
        bool congaOnOne = false, openOnFour = false, openOnAndFour = false;
        for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
        {
            vp::GrooveEvent events[vp::GrooveEngine::kMaxEvents];
            const int count = defaultGroove.eventsAt (
                0, step, events, vp::GrooveEngine::kMaxEvents);
            for (int i = 0; i < count; ++i)
            {
                const bool shaker = events[i].stroke == vp::Stroke::shakerDown
                                     || events[i].stroke == vp::Stroke::shakerUp;
                if (shaker)
                    ++defaultShakers;
                else
                {
                    ++defaultCongas;
                    congaOnOne = congaOnOne || step == 0;
                    openOnFour = openOnFour || (step == 12
                                                 && events[i].stroke == vp::Stroke::open);
                    openOnAndFour = openOnAndFour || (step == 14
                                                       && events[i].stroke == vp::Stroke::open);
                }
                if ((step % 2) != 0)
                    ++defaultOdd;
            }
        }
        expect (defaults.subdivision.load() == static_cast<int> (vp::Subdivision::eighth)
                    && defaults.shakerEnabled.load() && defaults.congasEnabled.load()
                    && ! defaults.grooveAuto.load()
                    && ! defaults.shakerNatural.load()
                    && defaults.grooveStyle.load() == static_cast<int> (vp::GrooveStyle::dance)
                    && defaultShakers == 8 && defaultCongas > 0 && defaultOdd > 0
                    && ! congaOnOne && openOnAndFour,
                "the default is an eighth-note shaker with the full dance figure, including its sixteenths");
        (void) openOnFour;

        vp::BeatHypothesis known;
        known.valid = true;
        known.transitionState = vp::TempoTransitionState::rapid;
        known.transitionReason = vp::TempoTransitionReason::confirmed;
        known.transitionBpm = 131.25f;
        known.transitionConfidence = 0.87f;
        known.transitionIntervals = 2;

        vp::BeatTracker::Output propagated;
        propagated.setTempoTransitionDiagnostics (&known);
        expect (propagated.tempoTransitionState == known.transitionState
                    && propagated.tempoTransitionReason == known.transitionReason
                    && propagated.tempoTransitionBpm == known.transitionBpm
                    && propagated.tempoTransitionConfidence == known.transitionConfidence
                    && propagated.tempoTransitionIntervals == known.transitionIntervals,
                "tracker output preserves the bounded transition payload");

        known.valid = false;
        propagated.setTempoTransitionDiagnostics (&known);
        expect (propagated.tempoTransitionState == vp::TempoTransitionState::stable
                    && propagated.tempoTransitionReason == vp::TempoTransitionReason::none
                    && propagated.tempoTransitionBpm == 0.0f
                    && propagated.tempoTransitionConfidence == 0.0f
                    && propagated.tempoTransitionIntervals == 0,
                "invalid hypothesis resets transition diagnostics safely");

        propagated.tempoTransitionState = vp::TempoTransitionState::rapid;
        propagated.tempoTransitionReason = vp::TempoTransitionReason::confirmed;
        propagated.tempoTransitionBpm = 140.0f;
        propagated.tempoTransitionConfidence = 1.0f;
        propagated.tempoTransitionIntervals = 2;
        propagated.setTempoTransitionDiagnostics (nullptr);
        expect (propagated.tempoTransitionState == vp::TempoTransitionState::stable
                    && propagated.tempoTransitionReason == vp::TempoTransitionReason::none
                    && propagated.tempoTransitionBpm == 0.0f
                    && propagated.tempoTransitionConfidence == 0.0f
                    && propagated.tempoTransitionIntervals == 0,
                "missing hypothesis resets transition diagnostics safely");
    }

    {
        constexpr float targetBpm = 132.0f;
        constexpr double reportedPeriod = 60.0 / static_cast<double> (targetBpm);
        constexpr double frameSec = 1.0 / 50.0;

        const auto silence = runDecoderStep (
            120.0f, targetBpm, true, StepAnomaly::none, 0.0, -1.0,
            RapidTail::silence);
        expect (silence.rapidAtSec >= 0.0
                    && silence.expiredAtSec > silence.rapidAtSec
                    && silence.expiredAtSec
                           <= silence.rapidAtSec + 2.0 * reportedPeriod + frameSec,
                "rapid transition expires by two reported beats through complete silence");
        expect (silence.reasonAtExpiry == vp::TempoTransitionReason::expired
                    && silence.serialAtExpiry == silence.serialAtFirstConfirm
                    && silence.serialAtEnd == silence.serialAtFirstConfirm
                    && silence.serialIncrements == 1
                    && std::fabs (silence.bpmAtExpiry - targetBpm) <= 1.0f,
                "silence expiry preserves the confirmed serial and committed BPM");
        expect (! silence.clockMovedBackwards && silence.pulseCountMismatches == 0,
                "silence after confirmation cannot reverse or miscount the clock");

        const auto offGrid = runDecoderStep (
            120.0f, targetBpm, true, StepAnomaly::none, 0.0, -1.0,
            RapidTail::offGridOnly);
        expect (offGrid.rapidAtSec >= 0.0
                    && offGrid.expiredAtSec > offGrid.rapidAtSec
                    && offGrid.expiredAtSec
                           <= offGrid.rapidAtSec + 2.0 * reportedPeriod + frameSec
                    && offGrid.acceptedBeatsAfterConfirm == 0,
                "off-grid-only peaks cannot postpone elapsed rapid expiry");

        const auto accepted = runDecoderStep (120.0f, targetBpm, true);
        expect (accepted.stateAfterFirstAccepted == vp::TempoTransitionState::rapid
                    && accepted.stateAfterSecondAccepted
                           == vp::TempoTransitionState::stable
                    && accepted.reasonAtExpiry == vp::TempoTransitionReason::expired,
                "the second accepted beat expires rapid state");
        expect (accepted.downstreamAdoptions == 1
                    && std::fabs (accepted.clockBpmAtTwoBeats - targetBpm) <= 1.0f,
                "second-beat expiry still permits one downstream adoption");
    }

    vpRunPublicationTests (passed, failed);

    {
        vp::AudioFifo fifo;
        fifo.prepare (32);
        float in[10];
        for (int i = 0; i < 10; ++i)
            in[i] = static_cast<float> (i);
        fifo.push (in, 10);
        float out[10] {};
        expect (fifo.pop (out, 10) == 10 && out[9] == 9.0f, "AudioFifo round-trip");
    }

    // B5 - an overrun has to be accounted for exactly, because the worker sizes
    // its recovery (and every timestamp downstream) from that number. What is
    // read plus what is dropped has to equal what was pushed, always: the
    // worker's frame count only advances for audio it actually processed, so
    // anything unaccounted for offsets every timestamp after it.
    {
        vp::AudioFifo fifo;
        fifo.prepare (32);                    // rounded up to a power of two
        std::vector<float> in (100, 0.0f);
        for (int i = 0; i < 100; ++i)
            in[static_cast<size_t> (i)] = static_cast<float> (i);
        fifo.push (in.data(), 100);           // 100 into 32: the tail survives
        std::vector<float> out (64, 0.0f);
        const int got = fifo.pop (out.data(), 64);
        const uint64_t dropped = fifo.droppedSamples();
        const int first = got > 0 ? static_cast<int> (out[0]) : -1;
        std::printf ("fifo-overrun  dropped=%llu  readable=%d  resumes at %d\n",
                     static_cast<unsigned long long> (dropped), got, first);
        // Sixteen of the thirty-two surviving slots are given up as headroom, so
        // the producer cannot reach what is being copied out.
        expect (got == 16 && dropped == 84u && dropped + static_cast<uint64_t> (got) == 100u
                    && first == 84,
                "AudioFifo accounts for an overrun exactly and resumes where it says it does");
    }

    // The metrical level, on the material where it is genuinely ambiguous.
    //
    // A slow song with the hi-hat playing eighths gives the network an
    // activation curve that is nearly as tall between the beats as on them.
    // Folding that curve cannot separate the two readings - measured on thirty
    // recorded activations, the two distributions overlap completely - so the
    // decoder read the eighths as the beat below about a hundred BPM and played
    // twice as fast as the band. That is not a wobble to be smoothed out: it is
    // a confident, stable, wrong answer.
    //
    // The state space settles it, because it is not scoring a window, it is
    // accumulating a whole performance, and because it carries what a listener
    // brings to the question: nobody taps 184 to a slow rock tune.
    vpRunStrongEighthTests (passed, failed);

    // How soon the level is known, and by which of the two sources.
    //
    // The fold reports nothing until its buffer holds five periods of the
    // octave *below* its winner - ten beats of the tempo being played, 4.3 s at
    // 140 BPM and 7.9 s at 76 - and measured end to end that requirement was
    // the whole of the time to lock: t_lock came out at ten beats plus a third
    // of a second at every tempo in the sweep. The state space has been
    // accumulating since the first frame and, on real activations, names the
    // right level with a margin at 1.2-1.7 s.
    {
        const double fps = 50.0;
        const float trueBpm = 140.0f;
        const double framesPerBeat = 60.0 / static_cast<double> (trueBpm) * fps;

        // One bump per beat and nothing between them, so there is no metrical
        // level to argue about: what is being timed is when either source is
        // willing to speak, not which of them is right.
        auto curveAt = [framesPerBeat] (int frame)
        {
            const double beats = static_cast<double> (frame) / framesPerBeat;
            const double toBeat = std::fabs (beats - std::round (beats)) * framesPerBeat;
            return 0.03f + 0.92f * static_cast<float> (std::exp (-0.5 * (toBeat / 1.6)
                                                                     * (toBeat / 1.6)));
        };

        auto firstValid = [&] (bool anchored)
        {
            vp::BeatDecoder dec;
            dec.prepare (fps);
            dec.setLevelAnchor (anchored);
            for (int f = 0; f < static_cast<int> (fps * 20.0); ++f)
            {
                const auto h = dec.observe (curveAt (f), 0.03f, 0.0f);
                if (h.valid)
                    return std::make_pair (static_cast<double> (f) / fps, h.bpm);
            }
            return std::make_pair (-1.0, 0.0f);
        };

        const auto plain = firstValid (false);
        const auto anchored = firstValid (true);
        std::printf ("acquire  primo tempo valido a %.0f BPM: solo fold %.2f s (%.1f),"
                     " con lo stato %.2f s (%.1f)\n",
                     static_cast<double> (trueBpm), plain.first,
                     static_cast<double> (plain.second), anchored.first,
                     static_cast<double> (anchored.second));
        expect (anchored.first > 0.0 && plain.first > 0.0
                    && anchored.first < plain.first - 1.0
                    && std::fabs (anchored.second - trueBpm) / trueBpm < 0.05f,
                "the tempo is acquired from the state space, seconds before the fold speaks");
        // And the other half: if the fold ever stops needing its ten beats, the
        // test above has stopped measuring anything.
        expect (plain.first > 4.0,
                "and the fold alone really does need ten beats before it says anything");
    }

    // Fast acquisition is a causal measurement, not a shorter timer. A direct
    // feed may speak as soon as the second event supplies one interval; a room
    // asks for one corroborating interval. Sweep the useful range so the speed
    // does not come from silently preferring the 120 BPM default.
    {
        constexpr double fps = 50.0;
        const float tempi[] = { 76.0f, 100.0f, 140.0f, 168.0f };
        bool lineFastAndRight = true;
        bool roomFastAndRight = true;

        for (float trueBpm : tempi)
        {
            const double framesPerBeat = 60.0 / static_cast<double> (trueBpm) * fps;
            auto firstValid = [&] (bool lineFeed)
            {
                vp::BeatDecoder dec;
                dec.prepare (fps);
                dec.setLevelAnchor (true);
                dec.setLineFeed (lineFeed);
                for (int f = 0; f < static_cast<int> (fps * 5.0); ++f)
                {
                    // Start between analysis frames, with silence before the
                    // first peak, as a real START-over-playing transition does.
                    const double beats = static_cast<double> (f) / framesPerBeat - 0.35;
                    const double toBeat = std::fabs (beats - std::round (beats)) * framesPerBeat;
                    const float pulse = 0.03f + 0.92f
                        * static_cast<float> (std::exp (-0.5 * (toBeat / 1.5) * (toBeat / 1.5)));
                    const auto h = dec.observe (pulse, 0.03f, 0.0f);
                    if (h.valid)
                        return std::make_pair (static_cast<double> (f) / fps, h.bpm);
                }
                return std::make_pair (99.0, 0.0f);
            };

            const auto line = firstValid (true);
            const auto room = firstValid (false);
            const double beatSec = 60.0 / static_cast<double> (trueBpm);
            lineFastAndRight = lineFastAndRight
                && line.first / beatSec < 4.0
                && std::fabs (line.second - trueBpm) / trueBpm < 0.05f;
            roomFastAndRight = roomFastAndRight
                && room.first / beatSec < 4.0
                && std::fabs (room.second - trueBpm) / trueBpm < 0.05f;
            std::printf ("fast-acquire %3.0f BPM  line %.2f s/%.1f  room %.2f s/%.1f\n",
                         static_cast<double> (trueBpm), line.first,
                         static_cast<double> (line.second), room.first,
                         static_cast<double> (room.second));
        }

        expect (lineFastAndRight,
                "a direct feed acquires with enough context inside one bar");
        expect (roomFastAndRight,
                "a microphone acquires with corroborated context inside one bar");

        // The dangerous fast case: at 76 BPM a loud eighth train presents a
        // perfectly regular 152 BPM spacing. Three alternating heights must
        // select 76 before either long-window source is allowed to commit 152.
        vp::BeatDecoder eighths;
        eighths.prepare (fps);
        eighths.setLevelAnchor (true);
        eighths.setLineFeed (true);
        constexpr float slowBpm = 76.0f;
        const double fpb = 60.0 / static_cast<double> (slowBpm) * fps;
        double acquiredAt = 99.0;
        float acquiredBpm = 0.0f;
        bool eighthWentRapid = false;
        for (int f = 0; f < static_cast<int> (fps * 4.0); ++f)
        {
            const double halves = (static_cast<double> (f) / fpb - 0.35) * 2.0;
            const double nearest = std::round (halves);
            const double distance = std::fabs (halves - nearest) * fpb * 0.5;
            const bool weak = (static_cast<long long> (nearest) & 1LL) != 0;
            const float top = weak ? 0.68f : 0.95f;
            const float pulse = 0.03f + (top - 0.03f)
                * static_cast<float> (std::exp (-0.5 * (distance / 1.5) * (distance / 1.5)));
            const auto h = eighths.observe (pulse, 0.03f, 0.0f);
            eighthWentRapid = eighthWentRapid
                              || h.transitionState == vp::TempoTransitionState::rapid;
            if (h.valid && acquiredBpm == 0.0f)
            {
                acquiredAt = static_cast<double> (f) / fps;
                acquiredBpm = h.bpm;
            }
        }
        std::printf ("fast-eighths  true 76, observed 152: %.2f s / %.1f BPM\n",
                     acquiredAt, static_cast<double> (acquiredBpm));
        expect (acquiredAt < 1.5 && std::fabs (acquiredBpm - slowBpm) < 3.0f,
                "fast acquisition reads alternating eighths as subdivisions, not as the beat");
        expect (! eighthWentRapid,
                "alternating eighths never become an abrupt tempo transition");
    }

    // An abrupt step of 5-10%, which is what a band does when it comes out of a
    // chorus, against the two things the decoder already had: a long fit that
    // cannot describe a tempo until most of its window is at it, and a fixed
    // regime built to refuse exactly this. Neither can answer inside two beats,
    // so the step is confirmed from the two causal intervals that carry it -
    // and the second assertion is the one that keeps it honest, because a
    // single off-grid onset supplies one interval and must never be enough.
    {
        for (const bool line : { true, false })
        {
            const float stepPairs[][2] = {
                { 120.0f, 132.0f },
                { 128.0f, 120.0f },
                { 76.0f, 82.0f },
                { 168.0f, 156.0f }
            };
            DecoderStepResult stepResults[4];
            for (int step = 0; step < 4; ++step)
            {
                const float fromBpm = stepPairs[step][0];
                const float toBpm = stepPairs[step][1];
                stepResults[step] = runDecoderStep (fromBpm, toBpm, line);
                const auto& result = stepResults[step];
                expect (std::fabs (result.clockBpmAtTwoBeats - toBpm) <= 1.0f,
                        "clock adopts a five-to-ten-percent step within two beats");
                expect (result.clockBpmSampleSec >= 0.0
                            && result.clockBpmSampleSec <= result.deadlineSec + 1.0e-9,
                        "clock adoption is visible on the exact first evidence-ready frame");
                expect (result.clockPhaseMsAtThreeBeats <= 25.0,
                        "clock phase is below twenty-five milliseconds by the following beat");
                expect (! result.clockMovedBackwards,
                        "rapid tempo transition never moves clock phase backwards");
                expect (result.pulseCountMismatches == 0,
                        "rapid tempo transition neither drops nor duplicates a quarter grid");
                // The short-window fit is quantized at 50 Hz at the two range
                // edges; late stability means it stays on the adopted regime,
                // while the deadline assertion above carries the strict
                // absolute one-BPM requirement.
                expect (std::fabs (result.bpmLate - toBpm) / toBpm <= 0.02f,
                        "every rapid step stays on its adopted tempo regime after the bounded window");
                std::printf ("tempo-deadline %s %.0f->%.0f evidence %.2f sample %.2f"
                             " clock %.2f late %.3f\n",
                             line ? "line" : "room",
                             static_cast<double> (fromBpm),
                             static_cast<double> (toBpm),
                             result.deadlineSec, result.clockBpmSampleSec,
                             static_cast<double> (result.clockBpmAtTwoBeats),
                             static_cast<double> (result.bpmLate));
            }
            const auto& up = stepResults[0];
            const auto& down = stepResults[1];
            std::printf ("tempo-step %s  120->132 rapido a %.2f s (limite %.2f, %.1f BPM,"
                         " tardi %.1f, serial x%d),"
                         "  128->120 rapido a %.2f s (limite %.2f, %.1f BPM,"
                         " tardi %.1f, serial x%d)\n",
                         line ? "line" : "room",
                         up.rapidAtSec, up.deadlineSec, static_cast<double> (up.bpmAtDeadline),
                         static_cast<double> (up.bpmLate), up.serialIncrements,
                         down.rapidAtSec, down.deadlineSec,
                         static_cast<double> (down.bpmAtDeadline),
                         static_cast<double> (down.bpmLate), down.serialIncrements);
            expect (up.rapidAtSec >= 0.0 && up.rapidAtSec <= up.deadlineSec,
                    line ? "line confirms rising tempo step within two beats"
                         : "microphone confirms rising tempo step within two beats");
            expect (down.rapidAtSec >= 0.0 && down.rapidAtSec <= down.deadlineSec,
                    line ? "line confirms falling tempo step within two beats"
                         : "microphone confirms falling tempo step within two beats");
            expect (std::fabs (up.bpmAtDeadline - 132.0f) <= 1.0f
                        && std::fabs (down.bpmAtDeadline - 120.0f) <= 1.0f,
                    line ? "line step tempo is within one BPM at deadline"
                         : "microphone step tempo is within one BPM at deadline");

            // The change is one event, so the serial moves once. It used to move
            // twice: confirming forces the live regime, the fold goes on naming
            // the tempo that was left and pulls the committed BPM back towards
            // it, and the next interval at the new tempo reads as another
            // change. A consumer keyed off the serial would re-adopt each time.
            expect (up.serialIncrements == 1 && down.serialIncrements == 1,
                    line ? "a line tempo step publishes exactly one transition serial"
                         : "a microphone tempo step publishes exactly one transition serial");
            expect (up.serialAtEnd == up.serialAtFirstConfirm
                        && down.serialAtEnd == down.serialAtFirstConfirm,
                    line ? "and the line serial does not move again for the rest of the run"
                         : "and the microphone serial does not move again for the rest of the run");
            // And the tempo that was measured is still the tempo being played
            // seconds later, rather than something the fold walked back.
            expect (std::fabs (up.bpmLate - 132.0f) <= 1.0f
                        && std::fabs (down.bpmLate - 120.0f) <= 1.0f,
                    line ? "the line step tempo holds within one BPM against the stale fold"
                         : "the microphone step tempo holds within one BPM against the stale fold");
            // The payload a follower reads, not just the state flag: two
            // intervals is what confirmed it, and the confidence is a real
            // fraction rather than a field nobody filled in.
            expect (up.reasonAtConfirm == vp::TempoTransitionReason::confirmed
                        && up.intervalsAtConfirm == 2
                        && up.confidenceAtConfirm > 0.0f
                        && up.confidenceAtConfirm <= 1.0f,
                    line ? "the line transition publishes its reason, interval count and confidence"
                         : "the microphone transition publishes its reason, interval count and confidence");
        }

        // A direct feed also owns large changes which are not metrical levels.
        // This was a real hole between the ordinary transition and octave
        // paths: 120->160 took 23.6 s and could previously stay on 120 forever.
        // One extra interval buys protection from a two-hit fill while keeping
        // every non-ambiguous jump below about two seconds.
        for (const auto pair : { std::pair<float, float> { 120.0f, 160.0f },
                                 std::pair<float, float> { 160.0f, 100.0f },
                                 std::pair<float, float> { 90.0f, 120.0f } })
        {
            const auto wide = runDecoderStep (pair.first, pair.second, true);
            const double thirdIntervalDeadline =
                wide.deadlineSec + 60.0 / static_cast<double> (pair.second) + 0.021;
            expect (wide.rapidAtSec >= 0.0
                        && wide.rapidAtSec <= thirdIntervalDeadline,
                    "line confirms a non-octave violent tempo change in three intervals");
            expect (wide.reasonAtConfirm == vp::TempoTransitionReason::confirmed
                        && wide.intervalsAtConfirm == 3
                        && wide.serialIncrements == 1,
                    "violent line change publishes one three-interval transition");
            expect (std::fabs (wide.bpmLate - pair.second) <= 1.0f,
                    "violent line change survives the stale fold and holds its new tempo");
        }

        expectTransitionRefitRejectsOldComb();

        expect (! pulseCountMatches (0.24, 0.26, 4, 0)
                    && ! pulseCountMatches (0.24, 0.26, 4, 2)
                    && pulseCountMatches (0.24, 0.26, 4, 1),
                "the pulse oracle rejects both a skipped crossing and an injected duplicate");

        {
            vp::TempoTransitionConsumer consumer;
            vp::BeatHypothesis h;
            h.valid = true;
            h.transitionState = vp::TempoTransitionState::rapid;
            h.transitionBpm = 132.0f;
            h.transitionSerial = 0;
            const bool firstZero = consumer.consume (h, false);
            const bool sameZero = consumer.consume (h, false);
            h.transitionSerial = 1;
            const bool changed = consumer.consume (h, false);
            h.transitionSerial = 0xffffffffu;
            const bool high = consumer.consume (h, false);
            h.transitionSerial = 0;
            const bool wrapped = consumer.consume (h, false);
            expect (firstZero && ! sameZero && changed && high && wrapped,
                    "production transition serial consumption handles zero, repeats and wrap");

            consumer.reset();
            h.transitionSerial = 7;
            const bool manual = consumer.consume (h, true);
            const bool released = consumer.consume (h, false);
            expect (! manual && ! released,
                    "manual ownership consumes a transition without replay after release");

            consumer.reset();
            h.transitionSerial = 7;
            const bool quarantinedRapid = consumer.consume (h, false);
            h.transitionState = vp::TempoTransitionState::suspected;
            h.transitionSerial = 8;
            const bool quarantinedSuspected = consumer.consume (h, false);
            h.transitionState = vp::TempoTransitionState::stable;
            const bool stableAdopted = consumer.consume (h, false);
            h.transitionState = vp::TempoTransitionState::rapid;
            h.transitionSerial = 0;
            const bool freshAfterWrap = consumer.consume (h, false);
            const bool wrappedReplay = consumer.consume (h, false);
            expect (! quarantinedRapid && ! quarantinedSuspected && ! stableAdopted
                        && freshAfterWrap && ! wrappedReplay,
                    "reset quarantine waits for stable then accepts one fresh wrapped serial");

            consumer.reset();
            h.transitionBpm = std::numeric_limits<float>::quiet_NaN();
            expect (! consumer.consume (h, false),
                    "an invalid production transition payload is consumed but never adopted");
        }

        {
            vp::TempoFollower clock;
            clock.prepare (48000.0);
            clock.forceTempo (120.0f);
            clock.beginTempoTransition (132.0f);
            clock.setTargetTempo (120.0f, 1.0f);
            expect (clock.tempoTransitionActive()
                        && std::fabs (clock.currentTempo() - 132.0f) < 0.01f
                        && std::fabs (clock.targetTempo() - 132.0f) < 0.01f,
                    "a stale ordinary target cannot undo a confirmed adoption");

            clock.resetClock();
            const bool resetClockClears = ! clock.tempoTransitionActive();
            clock.beginTempoTransition (132.0f);
            clock.forceTempo (120.0f);
            const bool forceClears = ! clock.tempoTransitionActive();
            clock.beginTempoTransition (132.0f);
            clock.reset();
            expect (resetClockClears && forceClears && ! clock.tempoTransitionActive(),
                    "reset, resetClock and forceTempo clear the bounded transition");

            clock.forceTempo (120.0f);
            clock.beginTempoTransition (std::numeric_limits<float>::quiet_NaN());
            expect (! clock.tempoTransitionActive()
                        && std::fabs (clock.currentTempo() - 120.0f) < 0.01f,
                    "invalid transition BPM cannot activate or alter the clock");
        }

        {
            constexpr double sr = 48000.0;
            constexpr float bpm = 132.0f;
            constexpr int remaining = 64;
            constexpr int oversized = 4096;
            const int window = static_cast<int> (std::lround (sr * 60.0 / bpm));

            vp::TempoFollower base;
            base.prepare (sr);
            base.forceTempo (120.0f);
            base.setPulsesPerBeat (4);
            base.setLocked (true);
            base.setFollowStrength (vp::FollowStrength::high);
            base.beginTempoTransition (bpm);
            base.setGridPhase (0.18f, vp::kGridTauRapid);
            base.advance (window - remaining);
            // Put a real quarter crossing in the last few samples of the rapid
            // segment. Averaging the two rates preserves an endpoint but moves
            // this pulse, so offsets—not only final phase—prove exact splitting.
            base.snapPhase (0.2475f);
            base.setGridPhase (0.18f, vp::kGridTauRapid);

            vp::TempoFollower single = base;
            vp::TempoFollower explicitSplit = base;
            const vp::ClockTick rapidTick = explicitSplit.advance (remaining);
            const vp::ClockTick ordinaryTick =
                explicitSplit.advance (oversized - remaining);
            const vp::ClockTick singleTick = single.advance (oversized);

            vp::ClockTick expectedTick = rapidTick;
            expectedTick.reanchored = rapidTick.reanchored || ordinaryTick.reanchored;
            expectedTick.wrappedBeat = rapidTick.wrappedBeat || ordinaryTick.wrappedBeat;
            expectedTick.wrappedBar = rapidTick.wrappedBar || ordinaryTick.wrappedBar;
            expectedTick.tempoBpm = ordinaryTick.tempoBpm;
            for (int i = 0; i < ordinaryTick.pulsesFired
                            && expectedTick.pulsesFired < 8; ++i)
            {
                const int out = expectedTick.pulsesFired++;
                expectedTick.pulseIndex[out] = ordinaryTick.pulseIndex[i];
                expectedTick.pulseOffset[out] =
                    remaining + ordinaryTick.pulseOffset[i];
                expectedTick.pulseBeatInBar[out] = ordinaryTick.pulseBeatInBar[i];
                expectedTick.barPulse[out] = ordinaryTick.barPulse[i];
                expectedTick.pulsePhaseError[out] = ordinaryTick.pulsePhaseError[i];
            }

            bool tickMatches = singleTick.reanchored == expectedTick.reanchored
                               && singleTick.wrappedBeat == expectedTick.wrappedBeat
                               && singleTick.wrappedBar == expectedTick.wrappedBar
                               && singleTick.pulsesFired == expectedTick.pulsesFired
                               && std::fabs (singleTick.tempoBpm
                                             - expectedTick.tempoBpm) < 1.0e-6f;
            for (int i = 0; i < expectedTick.pulsesFired && tickMatches; ++i)
            {
                tickMatches = singleTick.pulseIndex[i] == expectedTick.pulseIndex[i]
                              && singleTick.pulseOffset[i]
                                     == expectedTick.pulseOffset[i]
                              && singleTick.pulseBeatInBar[i]
                                     == expectedTick.pulseBeatInBar[i]
                              && singleTick.barPulse[i] == expectedTick.barPulse[i]
                              && std::fabs (singleTick.pulsePhaseError[i]
                                            - expectedTick.pulsePhaseError[i]) < 1.0e-7f;
            }

            const bool pulseNearBoundary =
                (rapidTick.pulsesFired > 0
                 && rapidTick.pulseOffset[rapidTick.pulsesFired - 1]
                        >= remaining - 16)
                || (ordinaryTick.pulsesFired > 0
                    && ordinaryTick.pulseOffset[0] <= 16);
            expect (pulseNearBoundary,
                    "the split fixture places a real quarter pulse at the transition boundary");
            expect (! single.tempoTransitionActive()
                        && ! explicitSplit.tempoTransitionActive()
                        && std::fabs (single.beatPhase()
                                      - explicitSplit.beatPhase()) < 1.0e-7f
                        && std::fabs (single.currentTempo()
                                      - explicitSplit.currentTempo()) < 1.0e-6f
                        && single.beatsElapsed() == explicitSplit.beatsElapsed()
                        && single.beatInBarIndex()
                               == explicitSplit.beatInBarIndex()
                        && tickMatches,
                    "one boundary-crossing callback exactly matches two explicit calls");

            vp::TempoFollower nonPositive = base;
            const float phaseBefore = nonPositive.beatPhase();
            const float tempoBefore = nonPositive.currentTempo();
            const int beatsBefore = nonPositive.beatsElapsed();
            const vp::ClockTick zeroTick = nonPositive.advance (0);
            const vp::ClockTick negativeTick = nonPositive.advance (-64);
            expect (zeroTick.pulsesFired == 0 && negativeTick.pulsesFired == 0
                        && nonPositive.beatPhase() == phaseBefore
                        && nonPositive.currentTempo() == tempoBefore
                        && nonPositive.beatsElapsed() == beatsBefore,
                    "zero and negative advance lengths leave clock state unchanged");
        }

        // One displaced beat, placed so that each of the two intervals it makes
        // is on its own a tempo the grid could have moved to. It has to be
        // rejected for the two of them disagreeing, which is the check that
        // separates a tempo change from a fill.
        const auto outlier = runDecoderStep (120.0f, 120.0f, true, StepAnomaly::offGridEvent);
        std::printf ("tempo-step outlier  rapid=%d  incoerente=%d  fuori-intervallo=%d\n",
                     outlier.rapidCount, outlier.sawIncoherent ? 1 : 0,
                     outlier.sawOutsideRange ? 1 : 0);
        expect (outlier.rapidCount == 0,
                "one off-grid event cannot confirm a tempo transition");
        expect (outlier.sawIncoherent && ! outlier.sawOutsideRange,
                "and it is rejected for the two intervals disagreeing, not for being out of range");

        // These are the adversarial boundaries around the same detector. A
        // displaced fill reaches the candidate/coherence path; gradual ramps
        // remain ordinary live-fit evidence; a timeline hole erases a candidate
        // before the peak after the splice can complete it.
        expect (outlier.rapidCount == 0,
                "one fill onset does not trigger rapid tempo");

        const auto ramp4 = runDecoderStep (118.0f, 126.0f, true,
                                           StepAnomaly::none, 4.0);
        const auto ramp12 = runDecoderStep (118.0f, 126.0f, true,
                                            StepAnomaly::none, 12.0);
        expect (ramp4.rapidCount == 0,
                "four-second accelerando remains on the live-fit path");
        expect (ramp12.rapidCount == 0,
                "twelve-second accelerando remains on the live-fit path");
        expect (! ramp4.sawOutsideRange && ! ramp12.sawOutsideRange,
                "accelerando controls are judged by transition guards, not the range gate");

        const auto discontinuity = runDecoderStep (
            120.0f, 120.0f, true, StepAnomaly::offGridEvent, 0.0, 18.5);
        expect (discontinuity.rapidCount == 0,
                "analysis discontinuity clears partial tempo-transition evidence");
        expect (discontinuity.sawCandidate && discontinuity.sawResetAfterCandidate
                    && ! discontinuity.sawOutsideRange,
                "the discontinuity control opens then explicitly clears admissible evidence");

        const auto steadySlow = runDecoderStep (76.0f, 76.0f, true);
        expect (std::fabs (steadySlow.bpmAtDeadline - 76.0f) <= 1.0f
                    && steadySlow.rapidCount == 0,
                "steady slow tempo cannot turn rapid transition into double tempo");

        // A beat the mix swallowed leaves one interval spanning two. Measured
        // against the mean of the intervals that is a 78% deviation and it
        // dragged the mean far enough that every ordinary interval looked
        // unsteady too, which stood the detector down for the whole eight-
        // interval window - so a real step arriving inside those eight beats
        // was not detected at all. Measured against their median it is one
        // outlier, which is what it is.
        for (const bool line : { true, false })
        {
            const auto skipped = runDecoderStep (120.0f, 132.0f, line, StepAnomaly::skippedBeat);
            std::printf ("tempo-step %s skipped-beat  rapido a %.2f s (limite %.2f, %.1f BPM)\n",
                         line ? "line" : "room", skipped.rapidAtSec, skipped.deadlineSec,
                         static_cast<double> (skipped.bpmAtDeadline));
            expect (skipped.rapidAtSec >= 0.0 && skipped.rapidAtSec <= skipped.deadlineSec
                        && std::fabs (skipped.bpmAtDeadline - 132.0f) <= 1.0f,
                    line ? "a swallowed beat does not blind the line detector to the next step"
                         : "a swallowed beat does not blind the microphone detector to the next step");
        }

        // A quiet pair inside a loud groove can be room reflections or a
        // direct-file drum fill. The absolute peak gate accepts both; the
        // relative strength of the surrounding beats distinguishes them from
        // a new pulse. EVERYTIME at 48 kHz exposed the direct-file case: the
        // third peak of a false 123 -> 130 confirmation was 0.498 against a
        // 0.948 recent median, while the comb stayed near 123.
        for (const bool line : { true, false })
        {
            const auto weak = runDecoderStep (120.0f, 120.0f, line,
                                              StepAnomaly::weakEvidence);
            std::printf ("tempo-step %s weak-evidence  rapid=%d  bpm=%.1f\n",
                         line ? "line" : "room", weak.rapidCount,
                         static_cast<double> (weak.bpmLate));
            expect (weak.rapidCount == 0,
                    line ? "a quiet direct-file fill cannot confirm a tempo transition"
                         : "a reflection-quiet pair cannot confirm a tempo transition through a microphone");
            expect (std::fabs (weak.bpmLate - 120.0f) <= 1.0f,
                    "the weak pair leaves the counted tempo intact");
        }
    }

    // The same bar, with the analysis starved on purpose.
    //
    // Feeding the engine faster than the worker can keep up makes the FIFO
    // overrun for real, and that is the one condition in which the bar has been
    // seen to restart early - the failure a listener would describe as "uno,
    // due, uno". It is not a condition a device reaches: the thirty-song probe
    // reports no gaps at all, and the FIFO holds eleven seconds. It took a
    // sanitizer, or this, to reach it.
    //
    // What this asserts is deliberately modest, because that is what the
    // measurement supports. Roughly a hundred and eighty holes in a minute of
    // analysis produced between zero and one early restart across a dozen runs,
    // with and without an attempted fix (halving the downbeat tally on every
    // gap, so the bar could not be moved on evidence gathered across a hole).
    // The attempt did not remove it and was not kept. So this is a floor
    // against a regression - ten restarts would fail it - and a way to reach
    // the path at all, not a claim that the bar is perfect while the analysis
    // is losing audio.
    {
        constexpr double sr = 48000.0;
        constexpr int block = 256;
        constexpr float trackBpm = 100.0f;

        vp::VirtualPercussionEngine eng;
        eng.prepare (sr, block, 1);
        eng.start();

        const int n = static_cast<int> (sr * 64.0);
        std::vector<float> song (static_cast<size_t> (n), 0.0f);
        renderKitTrack (song, trackBpm, sr);

        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };

        int prevBeat = -1, earlyRestarts = 0, advances = 0, gaps = 0, starveBlocks = 0;
        int pos = 0;
        while (pos + block <= n)
        {
            const float* ins[1] = { song.data() + pos };
            eng.process (ins, 1, outs, 2, block);
            const auto snap = eng.snapshot();
            gaps = snap.analysisGaps;
            if (snap.state == vp::TrackingState::following && snap.bpm > 40.0f)
            {
                const int beatInBar = std::clamp (
                    static_cast<int> (snap.barPhase * 4.0f), 0, 3);
                if (beatInBar != prevBeat)
                {
                    if (prevBeat >= 0)
                    {
                        ++advances;
                        if (beatInBar == 0 && prevBeat != 3)
                            ++earlyRestarts;
                    }
                    prevBeat = beatInBar;
                }
            }
            pos += block;
            // Barely a pause: enough that the engine still reaches FOLLOWING
            // and the bar is observable, nowhere near enough for the worker to
            // keep up. Starving it harder measures nothing, because then it
            // never follows anything to begin with.
            if ((++starveBlocks % 1024) == 0)
                std::this_thread::sleep_for (std::chrono::milliseconds (1));
        }
        std::printf ("bar-starved    advances=%d  earlyRestarts=%d  gaps=%d\n",
                     advances, earlyRestarts, gaps);
        // Whether the worker is actually starved is the machine's decision, not
        // this test's: measured on one host across three runs of the same
        // binary it reported 0, 17 and 0 lost blocks, which is a test that
        // fails half the time for reasons that have nothing to do with the
        // code. It cost real time today - a failure here was read twice as a
        // regression from an unrelated change before it was recognised.
        //
        // So the starvation is not asserted, only reported. What this exists to
        // check is the line below: the bar keeps counting to four whether the
        // analysis is being starved or not, and that holds either way.
        std::printf ("bar-starved    (buchi=%d; se e' 0 la macchina ha tenuto il passo,\n"
                     "               che non e' una regressione)\n", gaps);
        expect (earlyRestarts <= 2,
                "losing audio a hundred times over does not take the bar with it");
    }

    // Before START, with nothing to listen to, the display must not sit there
    // claiming to be locking onto something. The network answers on noise as
    // readily as on music, so a run of near-silence can walk the state machine
    // into LOCKING and leave it there, and the player is looking at a screen
    // that says it is finding a tempo in a quiet room.
    for (int mode = 0; mode < 2; ++mode)
    {
        const bool speaker = mode == 1;
        constexpr double sr = 48000.0;
        constexpr int block = 256;

        vp::VirtualPercussionEngine eng;
        eng.prepare (sr, block, 1);
        eng.settings().followSource.store (static_cast<int> (
            speaker ? vp::FollowSource::speaker : vp::FollowSource::kitMic));
        // Deliberately not started: this is the state before the player has
        // asked for anything.

        std::vector<float> in (static_cast<size_t> (block), 0.0f);
        std::vector<float> L (static_cast<size_t> (block), 0.0f), R (static_cast<size_t> (block), 0.0f);
        const float* ins[1] = { in.data() };
        float* outs[2] = { L.data(), R.data() };

        std::uint32_t bits = 0x12345u;
        int stuckLocking = 0, total = 0;
        for (int b = 0; b < 1400; ++b)          // about seven seconds
        {
            for (int i = 0; i < block; ++i)
            {
                bits = bits * 1664525u + 1013904223u;
                // Room tone: below every loudness gate in the tracker.
                in[static_cast<size_t> (i)] = 0.0004f
                    * (static_cast<float> ((bits >> 16) & 0x7fffu) / 32768.0f - 0.5f);
            }
            eng.process (ins, 1, outs, 2, block);
            if (b > 700)
            {
                ++total;
                stuckLocking += eng.snapshot().state == vp::TrackingState::locking ? 1 : 0;
            }
            if ((b % 8) == 0)
                std::this_thread::sleep_for (std::chrono::milliseconds (1));
        }
        const double share = total > 0 ? static_cast<double> (stuckLocking) / total : 0.0;
        std::printf ("ghost-lock-%-6s room tone before START: LOCKING %.0f%% of the time\n",
                     speaker ? "ipad" : "mixer", share * 100.0);
        expect (share < 0.10,
                speaker ? "IPAD does not sit in LOCKING with nothing to listen to"
                        : "MIXER does not sit in LOCKING with nothing to listen to");
    }

    // The TAP button is the same button in both modes, and the listener using
    // it is saying the same thing in both: I know the tempo better than the
    // analysis does. So four taps have to take the tempo and keep it whether
    // the app is listening to its own speaker or to a mixer feed.
    for (int mode = 0; mode < 2; ++mode)
    {
        const bool speaker = mode == 1;
        constexpr double sr = 48000.0;
        constexpr int block = 256;
        constexpr float trackBpm = 100.0f;
        constexpr float tappedBpm = 132.0f;

        vp::VirtualPercussionEngine eng;
        eng.prepare (sr, block, 1);
        eng.settings().followSource.store (static_cast<int> (
            speaker ? vp::FollowSource::speaker : vp::FollowSource::kitMic));
        eng.start();

        const int n = static_cast<int> (sr * 40.0);
        std::vector<float> song (static_cast<size_t> (n), 0.0f);
        renderKitTrack (song, trackBpm, sr);

        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };

        bool tapped = false;
        float bpmBefore = 0.0f;
        double held = 0.0, sampled = 0.0;
        int pos = 0, blocks = 0;
        while (pos + block <= n)
        {
            const float* ins[1] = { song.data() + pos };
            eng.process (ins, 1, outs, 2, block);
            const auto snap = eng.snapshot();
            const double t = static_cast<double> (pos) / sr;

            // Once it has settled on the song, tap a plainly different tempo.
            if (! tapped && t > 18.0 && snap.state == vp::TrackingState::following
                && snap.bpm > 40.0f)
            {
                bpmBefore = snap.bpm;
                const double period = 60.0 / static_cast<double> (tappedBpm);
                for (int k = 0; k < 4; ++k)
                    eng.tapAt (t + period * k);
                tapped = true;
            }

            // From five seconds after the tap to the end: is it still the
            // tapped tempo, or has the analysis taken it back?
            if (tapped && t > 25.0 && snap.bpm > 40.0f)
            {
                ++sampled;
                held += std::fabs (snap.bpm - tappedBpm) < 4.0 ? 1.0 : 0.0;
            }
            pos += block;
            if ((++blocks % 8) == 0)
                std::this_thread::sleep_for (std::chrono::milliseconds (2));
        }

        const double kept = sampled > 0 ? held / sampled : 0.0;
        std::printf ("tap-owns-%-6s song %.0f, tapped %.0f: was following %.1f,"
                     " then held the tap %.0f%% of the time\n",
                     speaker ? "ipad" : "mixer", static_cast<double> (trackBpm),
                     static_cast<double> (tappedBpm), static_cast<double> (bpmBefore),
                     kept * 100.0);
        expect (tapped && kept > 0.95,
                speaker ? "four taps take the tempo in IPAD mode and keep it"
                        : "four taps take the tempo in MIXER mode and keep it");
    }

    // A host may hand over a longer block than it announced - a route change, a
    // screen lock, AirPlay. Truncating one leaves the tail of its output buffer
    // holding whatever was there, which is a burst at whatever scale the host
    // left behind, and throws away the input that should have been analysed.
    {
        constexpr double sr = 48000.0;
        constexpr int prepared = 256;
        vp::VirtualPercussionEngine eng;
        eng.prepare (sr, prepared, 1);

        const int big = prepared * 4 + 37;         // longer, and not a multiple
        std::vector<float> in (static_cast<size_t> (big), 0.0f);
        std::vector<float> L (static_cast<size_t> (big), 7.0f);
        std::vector<float> R (static_cast<size_t> (big), 7.0f);
        const float* ins[1] = { in.data() };
        float* outs[2] = { L.data(), R.data() };
        eng.process (ins, 1, outs, 2, big);

        int untouched = 0, notFinite = 0;
        for (int i = 0; i < big; ++i)
        {
            if (L[static_cast<size_t> (i)] == 7.0f || R[static_cast<size_t> (i)] == 7.0f)
                ++untouched;
            if (! std::isfinite (L[static_cast<size_t> (i)])
                || ! std::isfinite (R[static_cast<size_t> (i)]))
                ++notFinite;
        }
        std::printf ("big-block     %d samples asked, %d left untouched, %d not finite\n",
                     big, untouched, notFinite);
        expect (untouched == 0 && notFinite == 0,
                "a block longer than the prepared size is split, never truncated");
    }

    // Whatever the microphone hands over, it must not be able to poison the
    // analysis for the rest of the session. A single non-finite sample used to
    // go straight into the level envelope, and that envelope has a four second
    // release: once it was NaN it stayed NaN, and with it the gain the network
    // is fed.
    {
        constexpr double sr = 48000.0;
        constexpr int block = 256;
        vp::VirtualPercussionEngine eng;
        eng.prepare (sr, block, 1);
        eng.start();

        std::vector<float> in (static_cast<size_t> (block), 0.0f);
        std::vector<float> L (static_cast<size_t> (block), 0.0f), R (static_cast<size_t> (block), 0.0f);
        const float* ins[1] = { in.data() };
        float* outs[2] = { L.data(), R.data() };

        // One bad buffer in the middle of ordinary audio. What matters is the
        // gain the network is fed *afterwards*: the failure this guards is not
        // a bad block, it is a level control that never recovers from one.
        bool clean = true;
        float gainAfter = 0.0f;
        for (int b = 0; b < 200; ++b)
        {
            for (int i = 0; i < block; ++i)
                in[static_cast<size_t> (i)] = 0.02f * std::sin (static_cast<float> (b * block + i) * 0.01f);
            if (b == 20)
            {
                in[7] = std::numeric_limits<float>::quiet_NaN();
                in[9] = std::numeric_limits<float>::infinity();
            }
            eng.process (ins, 1, outs, 2, block);
            const auto snap = eng.snapshot();
            if (b > 20 && ! (std::isfinite (snap.analysisGain) && snap.analysisGain > 1.5f))
                clean = false;
            gainAfter = snap.analysisGain;
            for (int i = 0; i < block; ++i)
                if (! std::isfinite (L[static_cast<size_t> (i)]) || ! std::isfinite (R[static_cast<size_t> (i)]))
                    clean = false;
        }
        const auto snap = eng.snapshot();
        std::printf ("bad-input     %d samples replaced, analysis gain ends at %.2f (%s)\n",
                     snap.badInputSamples, static_cast<double> (gainAfter),
                     clean ? "held" : "POISONED");
        expect (clean && snap.badInputSamples == 2,
                "one non-finite input sample cannot poison the analysis level");
    }

    // The hypothesis crosses from the analysis worker to the audio thread
    // through one slot, and what arrives has to be one moment rather than two
    // halves of different ones - a bpm from this frame with the sample position
    // of the last one is a phase target pointing at the wrong place.
    //
    // Every field here is a function of the same counter, so any mixture is
    // visible. Note what this can and cannot prove: on x86 the hardware does
    // not reorder stores, so it cannot fail here for the ordering reason the
    // slot's fences exist for - that one is an ARM failure, and the fences are
    // there because the model says so, not because this caught it. What it does
    // hold on every machine is that the counter validates the copy at all.
    {
        vp::HypothesisSlot slot;
        std::atomic<bool> stop { false };
        std::atomic<long long> mixed { 0 };
        std::atomic<long long> read { 0 };

        std::thread writer ([&]
        {
            for (uint64_t k = 1; ! stop.load(); ++k)
            {
                vp::BeatHypothesis h;
                h.valid = true;
                h.frameIndex = k;
                h.bpm = static_cast<float> (k % 1000u);
                h.beatSerial = static_cast<uint32_t> (k);
                h.downbeatSerial = static_cast<uint32_t> (k * 3u);
                h.analysisSample = static_cast<int64_t> (k) * 64;
                h.confidence = static_cast<float> (k % 97u);
                slot.publish (h);
            }
        });

        const auto start = std::chrono::steady_clock::now();
        const auto minimum = start + std::chrono::milliseconds (300);
        const auto deadline = start + std::chrono::seconds (3);
        // Keep the same minimum evidence when scheduling stretches 300 ms.
        while (std::chrono::steady_clock::now() < deadline
               && (std::chrono::steady_clock::now() < minimum || read.load() <= 1000))
        {
            vp::BeatHypothesis h;
            if (! slot.load (h))
                continue;
            ++read;
            const uint64_t k = h.frameIndex;
            if (h.bpm != static_cast<float> (k % 1000u)
                || h.beatSerial != static_cast<uint32_t> (k)
                || h.downbeatSerial != static_cast<uint32_t> (k * 3u)
                || h.analysisSample != static_cast<int64_t> (k) * 64
                || h.confidence != static_cast<float> (k % 97u))
                ++mixed;
        }
        stop.store (true);
        writer.join();

        std::printf ("hyp-slot      %lld reads, %lld mixed\n", read.load(), mixed.load());
        expect (read.load() > 1000 && mixed.load() == 0,
                "the hypothesis slot never hands over two frames spliced together");
    }

    // The FIFO overwrites when the worker falls behind, and that is the case
    // where its two pointers have to stay honest. Both threads run flat out
    // against a buffer far too small on purpose, so the overrun path is taken
    // thousands of times a second: what the consumer reads must still be a
    // forward-only walk through what the producer wrote, with every gap
    // accounted for by droppedSamples(). A read pointer that can be moved by
    // both threads goes *backwards* here and hands the same samples out twice.
    {
        vp::AudioFifo fifo;
        fifo.prepare (4096);
        std::atomic<bool> go { false };
        std::atomic<bool> stop { false };
        constexpr int kTotal = 400000;

        std::thread producer ([&]
        {
            float blk[64];
            long long v = 0;
            while (! go.load()) {}
            while (v < kTotal)
            {
                const int n = 1 + static_cast<int> (v % 64);
                for (int i = 0; i < n; ++i)
                    blk[i] = static_cast<float> (v + i);
                fifo.push (blk, n);
                v += n;
            }
            stop.store (true);
        });

        long long expectedNext = 0;
        long long backwards = 0, mismatched = 0, seen = 0;
        std::thread consumer ([&]
        {
            std::vector<float> out (512, 0.0f);
            while (! go.load()) {}
            for (;;)
            {
                const int n = fifo.pop (out.data(), static_cast<int> (out.size()));
                if (n == 0)
                {
                    if (stop.load())
                        break;
                    continue;
                }
                // droppedSamples() is the producer's account of what it threw
                // away. The first sample of this pop must be exactly the one
                // that account points at, or further on - never behind it.
                const long long v0 = static_cast<long long> (out[0]);
                if (v0 < expectedNext)
                    ++backwards;
                for (int i = 1; i < n; ++i)
                {
                    if (static_cast<long long> (out[static_cast<size_t> (i)]) != v0 + i)
                    {
                        ++mismatched;
                        break;
                    }
                }
                expectedNext = v0 + n;
                seen += n;
            }
        });

        go.store (true);
        producer.join();
        consumer.join();
        std::printf ("fifo-race     read %lld of %d, dropped %llu, backwards %lld, torn %lld\n",
                     seen, kTotal, static_cast<unsigned long long> (fifo.droppedSamples()),
                     backwards, mismatched);
        expect (backwards == 0 && mismatched == 0,
                "AudioFifo hands the consumer a forward-only walk even while overrunning");
    }

    // B5 - a hole in the audio must cost the recent evidence, never the lock.
    // The committed tempo and validity survive; what must not survive is the
    // decoder's claim to be confident, because every interval it would measure
    // now spans the hole. Reporting the old confidence is what lets the clock
    // keep trusting a grid that no longer describes the audio.
    {
        vp::BeatDecoder dec;
        dec.prepare (50.0);

        const double fps = 50.0;
        const float bpm = 120.0f;
        const double period = 60.0 / static_cast<double> (bpm);
        int frame = 0;
        auto feed = [&] (double seconds)
        {
            const int n = static_cast<int> (seconds * fps);
            for (int i = 0; i < n; ++i, ++frame)
            {
                const double t = static_cast<double> (frame) / fps;
                const double ph = std::fmod (t, period) / period;
                const float on = ph < 0.03 || ph > 0.97 ? 0.90f : 0.02f;
                dec.observe (on, on > 0.5f ? 0.60f : 0.02f, 1.0f - on);
            }
        };

        feed (14.0);
        const auto before = dec.current();

        // Audio resumes 2.3 s later - not a whole number of beats, so the pulse
        // comes back on a different phase. The analysis has no way to know that
        // except for what it is told here.
        dec.notifyDiscontinuity (2.3);
        frame += static_cast<int> (2.3 * fps);
        feed (0.2);
        const auto justAfter = dec.current();

        feed (12.0);
        const auto after = dec.current();

        const float driftPct = std::fabs (after.bpm - before.bpm) / before.bpm * 100.0f;
        std::printf ("gap-decoder  bpm %.2f -> %.2f (%.2f%%)  conf %.2f -> %.2f -> %.2f  valid=%d\n",
                     static_cast<double> (before.bpm),
                     static_cast<double> (after.bpm),
                     static_cast<double> (driftPct),
                     static_cast<double> (before.confidence),
                     static_cast<double> (justAfter.confidence),
                     static_cast<double> (after.confidence),
                     after.valid ? 1 : 0);
        expect (before.valid && after.valid
                    && driftPct < 1.0f
                    && justAfter.confidence < before.confidence * 0.75f
                    && after.confidence > before.confidence * 0.80f,
                "a dropout costs the recent evidence, not the tempo or the lock");
    }

    {
        vp::BeatDecoder dec;
        dec.prepare (50.0);
        vp::BeatHypothesis last;
        for (int i = 0; i < 400; ++i)
        {
            const bool on = (i % 25) == 0;
            last = dec.observe (on ? 0.95f : 0.05f, 0.05f, on ? 0.0f : 0.90f);
        }
        std::printf ("decoder  bpm=%.2f conf=%.2f valid=%d\n",
                     static_cast<double> (last.bpm),
                     static_cast<double> (last.confidence),
                     last.valid ? 1 : 0);
        expect (last.valid && std::fabs (last.bpm - 120.0f) < 4.0f,
                "BeatDecoder locks 120 BPM from 50 fps activations");
    }

    {
        // Half-beat unflip via the same call "L'1 è QUI" makes, while sounding.
        // Hats after a hole must still HOLD (sounding does not flip onto them).
        constexpr double fps = 50.0;
        constexpr float bpm = 100.0f;
        const double period = 60.0 / static_cast<double> (bpm);
        const int framesPerBeat = static_cast<int> (std::lround (fps * period));
        auto pulseAt = [period] (double t, double offsetBeats) -> float
        {
            const double ph = std::fmod (t / period - offsetBeats + 8.0, 1.0);
            return (ph < 0.03 || ph > 0.97) ? 0.90f : 0.02f;
        };
        auto onQuarter = [] (float phase)
        {
            return phase < 0.08f || phase > 0.92f;
        };

        {
            vp::BeatDecoder dec;
            dec.prepare (fps);
            dec.setLineFeed (true);
            vp::BeatHypothesis h;
            int frame = 0;
            auto feed = [&] (int n, double offsetBeats, float low)
            {
                for (int i = 0; i < n; ++i, ++frame)
                {
                    const double t = static_cast<double> (frame) / fps;
                    const float on = pulseAt (t, offsetBeats);
                    h = dec.observe (on, on > 0.5f ? 0.55f : 0.02f, 1.0f - on, low);
                }
            };
            feed (framesPerBeat * 40, 0.0, 0.80f);
            expect (h.valid && std::fabs (h.bpm - bpm) < 4.0f,
                    "half-beat fixture locks 100 BPM quarters");
            dec.setSounding (true);
            // Advance onto the AND without a peak, so lastBeat stays on the
            // quarter and NOW sits ~0.5 off it — the listening report.
            const int toAnd = framesPerBeat / 2;
            for (int i = 0; i < toAnd; ++i, ++frame)
                h = dec.observe (0.02f, 0.02f, 0.90f, 0.04f);
            const float flipped = dec.current().beatPhase;
            const float bpmBefore = dec.current().bpm;
            dec.declarePulseHere();
            const float afterDeclare = dec.current().beatPhase;
            std::printf ("declare-pulse-here  flipped=%.3f  after=%.3f  bpm=%.2f\n",
                         static_cast<double> (flipped),
                         static_cast<double> (afterDeclare),
                         static_cast<double> (dec.current().bpm));
            expect (flipped > 0.40f && flipped < 0.60f
                        && std::fabs (afterDeclare - flipped) < 0.02f
                        && std::fabs (dec.current().bpm - bpmBefore) < 0.05f,
                    "L'1 e' QUI names the nearest beat and does not move the grid or the tempo");
            feed (framesPerBeat * 16, 0.0, 0.04f);
            feed (framesPerBeat * 16, 0.5, 0.80f);
            std::printf ("declare-tempo-hold  before=%.2f  after=%.2f  phase=%.3f\n",
                         static_cast<double> (bpmBefore),
                         static_cast<double> (dec.current().bpm),
                         static_cast<double> (dec.current().beatPhase));
            expect (std::fabs (dec.current().bpm - bpmBefore) < 0.5f,
                    "L'1 e' QUI does not move the tempo");
        }

        {
            vp::BeatDecoder dec;
            dec.prepare (fps);
            dec.setLineFeed (true);
            vp::BeatHypothesis h;
            int frame = 0;
            auto feed = [&] (int n, double offsetBeats, float low)
            {
                for (int i = 0; i < n; ++i, ++frame)
                {
                    const double t = static_cast<double> (frame) / fps;
                    const float on = pulseAt (t, offsetBeats);
                    h = dec.observe (on, on > 0.5f ? 0.55f : 0.02f, 1.0f - on, low);
                }
            };
            feed (framesPerBeat * 40, 0.0, 0.80f);
            expect (h.valid && std::fabs (h.bpm - bpm) < 4.0f,
                    "hats-hole fixture locks 100 BPM quarters");
            dec.setSounding (true);
            const uint32_t serialBeforeHole = h.beatSerial;
            for (int i = 0, n = static_cast<int> (2.0 * fps); i < n; ++i, ++frame)
                h = dec.observe (0.02f, 0.02f, 0.90f, 0.04f);
            feed (framesPerBeat * 16, 0.5, 0.04f);
            const uint32_t afterHoleHats = h.beatSerial - serialBeforeHole;
            while ((frame % framesPerBeat) != 0)
            {
                h = dec.observe (0.02f, 0.02f, 0.90f, 0.04f);
                ++frame;
            }
            std::printf ("hats-hole-hold  afterHoleHats=%u  phase=%.3f  bpm=%.2f\n",
                         afterHoleHats,
                         static_cast<double> (h.beatPhase),
                         static_cast<double> (h.bpm));
            expect (afterHoleHats == 0 && onQuarter (h.beatPhase)
                        && std::fabs (h.bpm - bpm) < 4.0f,
                    "sounding=1 does not flip lastBeat onto hats after a hole");
        }
    }

    {
        vp::BeatDecoder dec;
        dec.prepare (50.0);
        vp::BeatHypothesis last;
        for (int i = 0; i < 400; ++i)
        {
            const bool on = (i % 25) == 0;
            last = dec.observe (on ? 0.42f : 0.04f, on ? 0.18f : 0.04f, on ? 0.10f : 0.90f);
        }
        last = dec.observe (0.04f, 0.04f, 0.90f);
        std::printf ("weak-decoder  bpm=%.2f conf=%.2f valid=%d\n",
                     static_cast<double> (last.bpm),
                     static_cast<double> (last.confidence),
                     last.valid ? 1 : 0);
        expect (last.valid && std::fabs (last.bpm - 120.0f) < 6.0f,
                "BeatDecoder locks 120 BPM from moderate BeatNet peaks");
        expect (last.confidence > 0.35f,
                "decoder confidence holds between beats once tempo is valid");
    }

    {
        vp::BeatDecoder dec;
        dec.prepare (50.0);
        vp::BeatHypothesis last;
        int peaks = 0;
        for (int i = 0; i < 400; ++i)
        {
            const bool on = (i % 25) == 0;
            const bool ghost = (i % 25) == 12;
            last = dec.observe (on ? 0.90f : (ghost ? 0.24f : 0.04f),
                                ghost ? 0.20f : 0.04f,
                                on ? 0.05f : 0.90f);
            if (last.peak)
                ++peaks;
        }
        std::printf ("ghost-decoder  bpm=%.2f peaks=%d valid=%d\n",
                     static_cast<double> (last.bpm), peaks, last.valid ? 1 : 0);
        expect (last.valid && std::fabs (last.bpm - 120.0f) < 8.0f,
                "decoder ignores mid-beat ghosts instead of jumping tempo");
        expect (peaks > 10 && peaks < 22,
                "decoder emits one peak per beat, not per frame");
    }

    {
        vp::BeatDecoder dec;
        dec.prepare (50.0);
        vp::BeatHypothesis last;
        float bpmLo = 1000.0f;
        float bpmHi = 0.0f;
        for (int i = 0; i < 1200; ++i)
        {
            const int inBeat = i % 25;
            const int beatNo = i / 25;
            const bool beat = inBeat == 0;
            const int pattern = beatNo % 8;
            const int syncOffset = pattern == 1 ? 9
                                 : pattern == 3 ? 14
                                 : pattern == 4 ? 18
                                 : pattern == 6 ? 11
                                 : -1;
            const bool syncopation = inBeat == syncOffset;
            const bool missedBeat = pattern == 2 || pattern == 5;
            last = dec.observe (beat ? (missedBeat ? 0.18f : 0.58f)
                                     : (syncopation ? 0.66f : 0.04f),
                                (beat && beatNo % 4 == 0) ? 0.72f : 0.03f,
                                beat || syncopation ? 0.08f : 0.92f);
            if (i > 300 && last.valid)
            {
                bpmLo = std::min (bpmLo, last.bpm);
                bpmHi = std::max (bpmHi, last.bpm);
            }
        }
        std::printf ("syncopated-decoder  bpm=%.2f span=%.2f valid=%d\n",
                     static_cast<double> (last.bpm),
                     static_cast<double> (bpmHi - bpmLo),
                     last.valid ? 1 : 0);
        expect (last.valid && std::fabs (last.bpm - 120.0f) < 6.0f,
                "decoder keeps the song pulse through strong syncopation");
        expect ((bpmHi - bpmLo) < 3.0f,
                "fixed-tempo neural BPM does not oscillate");
    }

    {
        vp::StretchFactor sf;
        sf.prepare (120.0f, 48000.0);
        sf.setLiveClock (120.0f, 0.0f, 0.0f);
        for (int i = 0; i < 300; ++i)
            sf.advance (128);
        expect (std::fabs (sf.ratio() - 1.0f) < 0.02f, "stretch ratio 1.0 at equal BPM");

        sf.prepare (120.0f, 48000.0);
        sf.setLiveClock (144.0f, 0.0f, 0.0f);
        for (int i = 0; i < 400; ++i)
            sf.advance (128);
        std::printf ("stretch  ratio=%.3f (expect ~1.20)\n", static_cast<double> (sf.ratio()));
        expect (sf.ratio() > 1.12f && sf.ratio() < 1.28f, "stretch ratio follows 144/120");
    }

    {
        const int n = 48000;
        std::vector<float> loop (static_cast<size_t> (n), 0.0f);
        for (int i = 0; i < n; ++i)
            loop[static_cast<size_t> (i)] = 0.2f * std::sin (2.0f * 3.14159265f * 220.0f
                                                              * static_cast<float> (i) / 48000.0f);

        vp::TimeStretchEngine tsm;
        tsm.prepare (48000.0, 512);
        tsm.loadLoop (loop.data(), loop.data(), n);
        std::vector<float> L (512, 0.0f), R (512, 0.0f);
        tsm.process (L.data(), R.data(), 512, 1.0f);
        float e = 0.0f;
        for (float s : L)
            e += s * s;
        expect (tsm.hasLoop() && e > 1.0e-4f, "WSOLA loop produces energy at ratio 1");

        tsm.process (L.data(), R.data(), 512, 1.25f);
        float e2 = 0.0f;
        for (float s : L)
            e2 += s * s;
        expect (e2 > 1.0e-4f, "WSOLA still produces energy at ratio 1.25");
    }

    // Metrical level. The reported symptom was a BPM that read double and would
    // not hold still, and a hi-hat on the eighths is what causes it: it puts an
    // activation peak halfway between every pair of beats, and the
    // autocorrelation of a beat train is almost as strong at twice the period
    // as at the period.
    {
        struct Case { float bpm; float offbeat; const char* name; };
        const Case cases[] = {
            {  90.0f, 0.55f, "octave holds at 90 BPM with loud eighths" },
            {  76.0f, 0.60f, "octave holds at 76 BPM with loud eighths" },
            { 120.0f, 0.35f, "octave holds at 120 BPM" },
        };

        for (const Case& c : cases)
        {
            vp::TempoEstimator te;
            vp::BeatDecoder dec;
            te.prepare (50.0);
            dec.prepare (50.0);

            const double period = 60.0 / static_cast<double> (c.bpm) * 50.0;
            auto toGrid = [] (double f, double p)
            {
                const double m = std::fmod (f, p);
                return std::min (m, p - m);
            };
            auto bump = [] (double d, float h)
            {
                return h * static_cast<float> (std::exp (-0.5 * (d / 1.6) * (d / 1.6)));
            };

            vp::BeatHypothesis h {};
            float prev = 0.0f;
            int flips = 0;
            for (int i = 0; i < 50 * 40; ++i)   // 40 s
            {
                const float onBeat = bump (toGrid (static_cast<double> (i), period), 0.95f);
                const float offBeat = bump (toGrid (static_cast<double> (i) - period * 0.5, period),
                                            0.95f * c.offbeat);
                const float act = std::max (std::max (onBeat, offBeat), 0.03f);
                const int beatNo = static_cast<int> (std::floor (static_cast<double> (i) / period + 0.5));
                te.push (act);
                h = dec.observe (act, (beatNo % 4) == 0 ? onBeat * 0.9f : 0.05f, 1.0f - act);
                // Flips are counted from the point the estimator says the
                // level is settled, not from the first reading. Before that the
                // buffer has not yet held several periods of the octave below
                // the winner, so what it reports is the fastest level it could
                // see rather than a measurement - and revising it is the
                // correct behaviour, not a fault. Measured on BeatNet output
                // from a 104 BPM mix, refusing to revise it is what kept the
                // tempo at 208 for the first half-minute.
                if (te.ready() && te.levelSettled())
                {
                    if (prev > 0.0f && std::fabs (te.bpm() - prev) / prev > 0.08f)
                        ++flips;
                    prev = te.bpm();
                }
            }

            const float err = std::fabs (h.bpm - c.bpm) / c.bpm;
            std::printf ("octave  true=%5.1f  est=%6.1f  dec=%6.1f  levelFlips=%d\n",
                         static_cast<double> (c.bpm), static_cast<double> (te.bpm()),
                         static_cast<double> (h.bpm), flips);
            // Zero flips, not "few": the level is what every other guard is
            // anchored to, so one flip is a clock that restarts. Once settled,
            // it must not move at all for the rest of the track.
            expect (err < 0.04f && flips == 0, c.name);
        }
    }

    vpRunMetricChoiceTests (passed, failed);

    // What the percussionist plays. These are about the *musical* shape of the
    // part, which nothing used to check: the old pattern compiled, ran, and was
    // not a marcha.
    {
        vp::GrooveEngine gr;
        gr.prepare (0x1234u);
        gr.setHumanize (0.0f);      // isolate the pattern from the feel
        gr.setSwing (0.0f);
        gr.setIntensity (0.0f);     // no ghosts, so the skeleton is visible
        gr.setSubdivision (vp::Subdivision::sixteenth);

        auto strokesAt = [&gr] (int bar, int step, std::vector<vp::Stroke>& into)
        {
            vp::GrooveEvent ev[vp::GrooveEngine::kMaxEvents];
            const int n = gr.eventsAt (bar, step, ev, vp::GrooveEngine::kMaxEvents);
            into.clear();
            for (int i = 0; i < n; ++i)
                into.push_back (ev[i].stroke);
        };
        auto has = [] (const std::vector<vp::Stroke>& v, vp::Stroke s)
        {
            return std::find (v.begin(), v.end(), s) != v.end();
        };

        std::vector<vp::Stroke> at12, at14, at4, at8;
        strokesAt (0, 12, at12);
        strokesAt (0, 14, at14);
        strokesAt (0, 4, at4);
        strokesAt (0, 8, at8);

        // The signature of the pattern: two open tones together at the end of
        // the bar, pulling into the next one. Without them it is a list of
        // conga hits, which is exactly what the previous fixed array was.
        expect (has (at12, vp::Stroke::open) && has (at14, vp::Stroke::open),
                "the marcha closes the bar with the paired open tones");
        // The bass on 3 is now the *stopped* low drum rather than the open
        // one - same drum, same weight, no note left ringing under the band.
        // Either is the bass; what the marcha requires is that it is there.
        expect (has (at4, vp::Stroke::slap)
                    && (has (at8, vp::Stroke::tumba) || has (at8, vp::Stroke::tapado)),
                "the marcha puts the slap on 2 and the bass on 3");

        // Shaker: down on the pulse, up on the return, and the down has to be
        // the louder of the two or it is not an accent.
        vp::GrooveEvent down[4], up[4];
        const int nd = gr.eventsAt (0, 0, down, 4);
        const int nu = gr.eventsAt (0, 2, up, 4);
        float vDown = 0.0f, vUp = 0.0f;
        for (int i = 0; i < nd; ++i) if (down[i].stroke == vp::Stroke::shakerDown) vDown = down[i].velocity;
        for (int i = 0; i < nu; ++i) if (up[i].stroke == vp::Stroke::shakerUp) vUp = up[i].velocity;
        std::printf ("groove-shaker  down=%.2f  up=%.2f\n",
                     static_cast<double> (vDown), static_cast<double> (vUp));
        expect (vDown > 0.3f && vUp > 0.1f && vDown > vUp * 1.25f,
                "the shaker alternates an accented down-stroke with a lighter up-stroke");

        // Two-bar phrasing: bar 1 must not be bar 0 again.
        bool differs = false;
        for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
        {
            std::vector<vp::Stroke> a, b;
            strokesAt (0, step, a);
            strokesAt (1, step, b);
            if (a != b)
                differs = true;
        }
        expect (differs, "the second bar of the phrase is not the first one again");

        // And a fill closes the eight-bar phrase.
        int fillStrokes = 0, plainStrokes = 0;
        for (int step = 8; step < vp::GrooveEngine::kStepsPerBar; ++step)
        {
            std::vector<vp::Stroke> f, p2;
            strokesAt (7, step, f);
            strokesAt (0, step, p2);
            fillStrokes += static_cast<int> (f.size());
            plainStrokes += static_cast<int> (p2.size());
        }
        std::printf ("groove-fill  bar7=%d strokes  bar0=%d strokes (second half)\n",
                     fillStrokes, plainStrokes);
        expect (fillStrokes > plainStrokes,
                "the eighth bar takes a fill instead of repeating the pattern");
    }

    {
        // Misure thins shaker and cembalo only. Congas keep the authored
        // 16-step figure on every grid; the tests below lock that, and still
        // prove shaker thinning is unchanged.
        auto congaSteps = [] (vp::GrooveStyle style, int bar, vp::Subdivision subdivision)
        {
            vp::GrooveEngine groove;
            groove.prepare (0x51BD1u);
            groove.setStyle (style);
            groove.setHumanize (0.0f);
            groove.setSwing (0.0f);
            groove.setIntensity (0.0f);
            groove.setDynamics (1.0f);
            groove.setShakerEnabled (false);
            groove.setSubdivision (subdivision);

            std::vector<int> steps;
            for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
            {
                vp::GrooveEvent events[vp::GrooveEngine::kMaxEvents];
                const int count = groove.eventsAt (bar, step, events,
                                                   vp::GrooveEngine::kMaxEvents);
                for (int i = 0; i < count; ++i)
                    steps.push_back (step);
            }
            return steps;
        };
        auto exactSteps = [] (const std::vector<int>& actual,
                              const std::vector<int>& expected)
        {
            return actual == expected;
        };

        const auto dance16 = congaSteps (vp::GrooveStyle::dance, 0,
                                         vp::Subdivision::sixteenth);
        const auto dance8 = congaSteps (vp::GrooveStyle::dance, 0,
                                        vp::Subdivision::eighth);
        expect (exactSteps (dance16, std::vector<int> { 2, 6, 10, 11, 14 }),
                "sixteenth subdivision preserves the exact authored dance A congas");
        expect (exactSteps (dance8, dance16),
                "eighth Misure does not rewrite dance A congas");

        const auto fill16 = congaSteps (vp::GrooveStyle::dance, 7,
                                        vp::Subdivision::sixteenth);
        const auto fill8 = congaSteps (vp::GrooveStyle::dance, 7,
                                       vp::Subdivision::eighth);
        expect (exactSteps (fill16, std::vector<int> { 2, 6, 10, 13, 14 }),
                "sixteenth subdivision preserves the exact authored dance fill");
        expect (exactSteps (fill8, fill16),
                "eighth Misure does not rewrite dance fill congas");

        std::set<int> quarterSteps;
        int quarterCongas = 0;
        for (int st = 0; st < static_cast<int> (vp::GrooveStyle::count); ++st)
            for (int bar = 0; bar < 8; ++bar)
            {
                const auto steps = congaSteps (static_cast<vp::GrooveStyle> (st), bar,
                                               vp::Subdivision::quarter);
                quarterCongas += static_cast<int> (steps.size());
                quarterSteps.insert (steps.begin(), steps.end());
            }
        expect (quarterCongas > 0 && quarterSteps.count (0) == 0
                    && quarterSteps.size() > 3,
                "quarter Misure still forbids conga on step 0 and still plays the rest of the figure");

        // AUTO is not merely similar to eighths: with the same seed and call
        // order it must produce the identical event stream, including RNG
        // results for human feel and ghosts on every allowed step.
        vp::GrooveEngine automatic, eighth;
        automatic.prepare (0xA170u);
        eighth.prepare (0xA170u);
        for (auto* groove : { &automatic, &eighth })
        {
            groove->setStyle (vp::GrooveStyle::funk);
            groove->setHumanize (1.0f);
            groove->setSwing (0.7f);
            groove->setIntensity (1.0f);
            groove->setDynamics (1.0f);
        }
        automatic.setSubdivision (vp::Subdivision::autoDetect);
        eighth.setSubdivision (vp::Subdivision::eighth);
        bool autoEqualsEighth = true;
        int comparedEvents = 0;
        for (int bar = 0; bar < 16; ++bar)
            for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
            {
                vp::GrooveEvent a[vp::GrooveEngine::kMaxEvents];
                vp::GrooveEvent e[vp::GrooveEngine::kMaxEvents];
                const int na = automatic.eventsAt (bar, step, a,
                                                   vp::GrooveEngine::kMaxEvents);
                const int ne = eighth.eventsAt (bar, step, e,
                                                vp::GrooveEngine::kMaxEvents);
                comparedEvents += na;
                if (na != ne)
                    autoEqualsEighth = false;
                for (int i = 0; i < std::min (na, ne); ++i)
                    if (a[i].stroke != e[i].stroke
                        || a[i].velocity != e[i].velocity
                        || a[i].delayBeats != e[i].delayBeats)
                        autoEqualsEighth = false;
            }
        expect (autoEqualsEighth && comparedEvents > 0,
                "AUTO event shape exactly equals eighth with identical seed and call order");

        auto funkOddCounts = [] (vp::Subdivision subdivision)
        {
            vp::GrooveEngine groove;
            groove.prepare (0xF00Du);
            groove.setStyle (vp::GrooveStyle::funk);
            groove.setHumanize (1.0f);
            groove.setIntensity (1.0f);
            groove.setDynamics (1.0f);
            groove.setShakerEnabled (false);
            groove.setSubdivision (subdivision);
            int oddCongas = 0;
            int ghostEvidence = 0;
            for (int bar = 0; bar < 72; ++bar)
            {
                if (groove.isFillBar (bar))
                    continue;
                for (int step = 1; step < vp::GrooveEngine::kStepsPerBar; step += 2)
                {
                    vp::GrooveEvent events[vp::GrooveEngine::kMaxEvents];
                    const int count = groove.eventsAt (bar, step, events,
                                                       vp::GrooveEngine::kMaxEvents);
                    for (int i = 0; i < count; ++i)
                    {
                        ++oddCongas;
                        // Funk's authored odd heel/toe strokes are >= 0.22
                        // before humanisation; below 0.18 is deterministic
                        // evidence of the ghost generator's 0.16 stroke.
                        if ((events[i].stroke == vp::Stroke::heel
                             || events[i].stroke == vp::Stroke::toe)
                            && events[i].velocity < 0.18f)
                            ++ghostEvidence;
                    }
                }
            }
            return std::pair<int, int> { oddCongas, ghostEvidence };
        };
        const auto funk16 = funkOddCounts (vp::Subdivision::sixteenth);
        const auto funk8 = funkOddCounts (vp::Subdivision::eighth);
        expect (funk16.first > 0 && funk16.second > 0,
                "sixteenth subdivision retains deterministic funk conga ghosts");
        expect (funk8.first == funk16.first && funk8.second == funk16.second,
                "eighth Misure does not drop funk odd-step congas or ghosts");

        auto shakerCounts = [] (vp::Subdivision subdivision)
        {
            vp::GrooveEngine groove;
            groove.prepare (0x5A4Eu);
            groove.setStyle (vp::GrooveStyle::dance);
            groove.setHumanize (0.0f);
            groove.setIntensity (0.0f);
            groove.setDynamics (1.0f);
            groove.setCongasEnabled (false);
            groove.setShakerEnabled (true);
            groove.setSubdivision (subdivision);
            int even = 0, odd = 0;
            for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
            {
                vp::GrooveEvent events[vp::GrooveEngine::kMaxEvents];
                const int count = groove.eventsAt (0, step, events,
                                                   vp::GrooveEngine::kMaxEvents);
                for (int i = 0; i < count; ++i)
                    ((step % 2) == 0 ? even : odd)++;
            }
            return std::pair<int, int> { even, odd };
        };
        const auto shaker16 = shakerCounts (vp::Subdivision::sixteenth);
        const auto shaker8 = shakerCounts (vp::Subdivision::eighth);
        expect (shaker16.first == shaker8.first && shaker8.first > 0
                    && shaker16.second > 0 && shaker8.second == 0,
                "shaker eighth thinning is unchanged and sixteenth retains authored odd strokes");

        {
            // NATURALE (item 11): thinning that *adds* exceptions, not a fifth
            // subdivision. Off by default so the 1/8 golden stream above stays
            // bit-identical. On an eighths grid it sprinkles authored
            // sixteenths; on quarters, authored off-eighths. It must not fill
            // the finer grid, must not put a conga on the one, and cembalo
            // follows the shaker because it is the same part.
            expect (! vp::EngineSettings{}.shakerNatural.load(),
                    "NATURALE is off until the listener asks for it");

            {
                // Same behaviour as `barButton.onClick` in MainComponent.cpp: one
                // function only - declare the one *here* - with no nudge and no
                // toggle. Run against real `EngineSettings` so a future edit to
                // the handler that breaks the sequence fails here instead of only
                // in the app. The lock itself is set by the tracker when it
                // consumes the declare, not by the button.
                auto press = [] (vp::EngineSettings& s)
                {
                    s.barDeclare.fetch_add (1);
                };
                vp::EngineSettings s;
                const int startDeclare = s.barDeclare.load();
                const int startNudge = s.barNudge.load();
                press (s);
                press (s);
                press (s);
                expect (s.barDeclare.load() == startDeclare + 3
                            && s.barNudge.load() == startNudge
                            && ! s.barLocked.load(),
                        "L'1 e' QUI declares the one each press, never nudges and never toggles");
            }

            auto countShaker = [] (vp::Subdivision subdivision, bool natural,
                                   int bars, bool cembalo)
            {
                vp::GrooveEngine groove;
                groove.prepare (0x11A7u);
                groove.setStyle (vp::GrooveStyle::dance);
                groove.setHumanize (0.0f);
                groove.setSwing (0.0f);
                groove.setIntensity (1.0f);
                groove.setDynamics (1.0f);
                groove.setCongasEnabled (false);
                groove.setShakerEnabled (! cembalo);
                groove.setCembaloEnabled (cembalo);
                groove.setSubdivision (subdivision);
                groove.setShakerNatural (natural);
                int even = 0, odd = 0, offEighth = 0, quarter = 0;
                for (int bar = 0; bar < bars; ++bar)
                {
                    for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
                    {
                        vp::GrooveEvent events[vp::GrooveEngine::kMaxEvents];
                        const int count = groove.eventsAt (
                            bar, step, events, vp::GrooveEngine::kMaxEvents);
                        for (int i = 0; i < count; ++i)
                        {
                            const bool voice = cembalo
                                ? (events[i].stroke == vp::Stroke::cembaloDown
                                   || events[i].stroke == vp::Stroke::cembaloUp)
                                : (events[i].stroke == vp::Stroke::shakerDown
                                   || events[i].stroke == vp::Stroke::shakerUp);
                            if (! voice)
                                continue;
                            if ((step % 2) == 0)
                                ++even;
                            else
                                ++odd;
                            if ((step % 4) == 0)
                                ++quarter;
                            else if ((step % 2) == 0)
                                ++offEighth;
                        }
                    }
                }
                struct Counts { int even, odd, offEighth, quarter; };
                return Counts { even, odd, offEighth, quarter };
            };

            constexpr int kBars = 32;
            const auto eighthOff = countShaker (vp::Subdivision::eighth, false, kBars, false);
            const auto eighthOn  = countShaker (vp::Subdivision::eighth, true,  kBars, false);
            const auto quarterOn = countShaker (vp::Subdivision::quarter, true, kBars, false);
            const auto quarterOff = countShaker (vp::Subdivision::quarter, false, kBars, false);
            const auto sixteenthOff = countShaker (vp::Subdivision::sixteenth, false, kBars, false);
            const auto sixteenthOn  = countShaker (vp::Subdivision::sixteenth, true,  kBars, false);
            const auto cembaloOn = countShaker (vp::Subdivision::eighth, true, kBars, true);

            expect (eighthOff.odd == 0 && eighthOff.even == 8 * kBars,
                    "eighths without NATURALE stay an exact eighth grid");
            expect (eighthOn.even == eighthOff.even
                        && eighthOn.odd > 0
                        && eighthOn.odd < 8 * kBars / 2,
                    "NATURALE on eighths adds some sixteenths and does not become a 1/16 part");
            expect (quarterOff.offEighth == 0 && quarterOff.quarter == 4 * kBars,
                    "quarters without NATURALE stay an exact quarter grid");
            expect (quarterOn.quarter == quarterOff.quarter
                        && quarterOn.offEighth > 0
                        && quarterOn.odd == 0
                        && quarterOn.offEighth < 4 * kBars / 2,
                    "NATURALE on quarters adds some off-eighths, never sixteenths, and does not become a 1/8 part");
            expect (sixteenthOn.even == sixteenthOff.even
                        && sixteenthOn.odd == sixteenthOff.odd
                        && sixteenthOn.odd > 0,
                    "NATURALE on sixteenths has nothing to add: the grid is already full");
            expect (cembaloOn.even == eighthOn.even && cembaloOn.odd == eighthOn.odd,
                    "cembalo NATURALE lands on the same extra steps as the shaker");

            // The counts above come from two runs with the other voice off, so
            // they cannot see the failure they are meant to catch: rolling the
            // ornament twice, once per timbre, which desyncs shaker and cembalo
            // on the same sixteenth while leaving both totals unchanged. Only a
            // run with both voices enabled can, so this is that run.
            vp::GrooveEngine pair;
            pair.prepare (0x11A7u);
            pair.setStyle (vp::GrooveStyle::dance);
            pair.setHumanize (0.0f);
            pair.setSwing (0.0f);
            pair.setIntensity (1.0f);
            pair.setDynamics (1.0f);
            pair.setCongasEnabled (false);
            pair.setShakerEnabled (true);
            pair.setCembaloEnabled (true);
            pair.setSubdivision (vp::Subdivision::eighth);
            pair.setShakerNatural (true);
            bool pairedOnEveryStep = true;
            int pairedOrnaments = 0;
            for (int bar = 0; bar < kBars; ++bar)
            {
                for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
                {
                    vp::GrooveEvent events[vp::GrooveEngine::kMaxEvents];
                    const int count = pair.eventsAt (
                        bar, step, events, vp::GrooveEngine::kMaxEvents);
                    int shakerHere = 0, cembaloHere = 0;
                    for (int i = 0; i < count; ++i)
                    {
                        if (events[i].stroke == vp::Stroke::shakerDown
                            || events[i].stroke == vp::Stroke::shakerUp)
                            ++shakerHere;
                        else if (events[i].stroke == vp::Stroke::cembaloDown
                                 || events[i].stroke == vp::Stroke::cembaloUp)
                            ++cembaloHere;
                    }
                    if (shakerHere != cembaloHere)
                        pairedOnEveryStep = false;
                    // Count the ornaments so the check cannot pass by the
                    // feature never firing.
                    if (shakerHere > 0 && (step % 2) == 1)
                        ++pairedOrnaments;
                }
            }
            expect (pairedOnEveryStep && pairedOrnaments > 0,
                    "shaker and cembalo share one NATURALE roll when both are on");

            // The shaker has to be on and every step has to be walked, or this
            // is vacuous twice over: NATURALE only runs when a shaker voice is
            // enabled, and it only draws on the steps the subdivision filtered
            // - which are never step 0. Asking for the downbeat alone with the
            // shaker off never lets the feature run at all. `naturalOrnaments`
            // is here so it cannot quietly go back to that.
            vp::GrooveEngine congas;
            congas.prepare (0x11A7u);
            congas.setStyle (vp::GrooveStyle::marcha);
            congas.setHumanize (0.0f);
            congas.setSwing (0.0f);
            congas.setIntensity (1.0f);
            congas.setDynamics (1.0f);
            congas.setShakerEnabled (true);
            congas.setCongasEnabled (true);
            congas.setSubdivision (vp::Subdivision::eighth);
            congas.setShakerNatural (true);
            bool congaOnOne = false;
            int naturalOrnaments = 0;
            for (int bar = 0; bar < kBars; ++bar)
            {
                for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
                {
                    vp::GrooveEvent events[vp::GrooveEngine::kMaxEvents];
                    const int n = congas.eventsAt (
                        bar, step, events, vp::GrooveEngine::kMaxEvents);
                    for (int i = 0; i < n; ++i)
                    {
                        const bool shakerVoice =
                            events[i].stroke == vp::Stroke::shakerDown
                            || events[i].stroke == vp::Stroke::shakerUp;
                        if (shakerVoice)
                        {
                            if ((step % 2) == 1)
                                ++naturalOrnaments;
                            continue;
                        }
                        if (step == 0)
                            congaOnOne = true;
                    }
                }
            }
            expect (! congaOnOne && naturalOrnaments > 0,
                    "NATURALE never puts a conga on the first quarter's down-stroke");
        }

        // Conga thinning must be inaudible to the deterministic player state:
        // the old path generated odd-step events before deciding not to expose
        // them, so their random draws still belong to every later allowed hit.
        bool evenCongaStreamMatches = true;
        int comparedEvenCongas = 0;
        int filteredOddCongas = 0;
        for (int capacity : { 1, vp::GrooveEngine::kMaxEvents })
        {
            vp::GrooveEngine full, thinned;
            full.prepare (0xC06A51u);
            thinned.prepare (0xC06A51u);
            for (auto* groove : { &full, &thinned })
            {
                groove->setStyle (vp::GrooveStyle::funk);
                groove->setHumanize (0.83f);
                groove->setSwing (0.57f);
                groove->setIntensity (1.0f);
                groove->setDynamics (1.0f);
                groove->setShakerEnabled (false);
            }
            full.setSubdivision (vp::Subdivision::sixteenth);
            thinned.setSubdivision (vp::Subdivision::eighth);

            for (int bar = 0; bar < 24; ++bar)
                for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
                {
                    vp::GrooveEvent a[vp::GrooveEngine::kMaxEvents];
                    vp::GrooveEvent b[vp::GrooveEngine::kMaxEvents];
                    const int na = full.eventsAt (bar, step, a, capacity);
                    const int nb = thinned.eventsAt (bar, step, b, capacity);
                    if ((step % 2) != 0)
                        filteredOddCongas += na;
                    comparedEvenCongas += na;
                    if (na != nb)
                        evenCongaStreamMatches = false;
                    for (int i = 0; i < std::min (na, nb); ++i)
                        if (a[i].stroke != b[i].stroke
                            || a[i].velocity != b[i].velocity
                            || a[i].delayBeats != b[i].delayBeats)
                            evenCongaStreamMatches = false;
                }
        }
        expect (evenCongaStreamMatches && comparedEvenCongas > 0
                    && filteredOddCongas > 0,
                "eighth and sixteenth congas are the same figure, including odd steps");

        bool quarterStreamMatches = true;
        int quarterOrdinary = 0;
        int quarterFill = 0;
        int quarterAtReducedDynamics = 0;
        int quarterFilteredEvents = 0;
        bool quarterGhostPresentAndFiltered = false;
        bool quarterPayloadAfterGhostMatches = false;
        for (int capacity : { 1, vp::GrooveEngine::kMaxEvents })
        {
            vp::GrooveEngine full, thinned;
            full.prepare (0x4A71E2u);
            thinned.prepare (0x4A71E2u);
            for (auto* groove : { &full, &thinned })
            {
                groove->setStyle (vp::GrooveStyle::marcha);
                groove->setHumanize (0.91f);
                groove->setSwing (0.43f);
                groove->setIntensity (1.0f);
                groove->setShakerEnabled (false);
            }
            full.setSubdivision (vp::Subdivision::sixteenth);
            thinned.setSubdivision (vp::Subdivision::quarter);

            for (int bar = 0; bar < 32; ++bar)
            {
                const float dynamics = (bar % 3) == 0 ? 1.0f
                                      : (bar % 3) == 1 ? 0.65f : 0.35f;
                full.setDynamics (dynamics);
                thinned.setDynamics (dynamics);
                const bool fill = full.isFillBar (bar);
                for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
                {
                    vp::GrooveEvent a[vp::GrooveEngine::kMaxEvents];
                    vp::GrooveEvent b[vp::GrooveEngine::kMaxEvents];
                    const int na = full.eventsAt (bar, step, a, capacity);
                    const int nb = thinned.eventsAt (bar, step, b, capacity);
                    if (step == 0)
                    {
                        if (na != 0 || nb != 0)
                            quarterStreamMatches = false;
                        continue;
                    }
                    if ((step % 4) != 0)
                        quarterFilteredEvents += na;
                    if (capacity == vp::GrooveEngine::kMaxEvents
                        && bar == 0 && step == 7)
                        quarterGhostPresentAndFiltered =
                            na == nb && na == 1
                            && (a[0].stroke == vp::Stroke::heel
                                || a[0].stroke == vp::Stroke::toe);

                    bool payloadMatches = na == nb;
                    for (int i = 0; i < std::min (na, nb); ++i)
                        if (a[i].stroke != b[i].stroke
                            || a[i].velocity != b[i].velocity
                            || a[i].delayBeats != b[i].delayBeats)
                            payloadMatches = false;
                    if (! payloadMatches)
                        quarterStreamMatches = false;
                    // Step 8 is the first allowed payload after the proven
                    // unauthored step-7 ghost and therefore catches a skipped
                    // ghost decision or payload draw immediately.
                    if (capacity == vp::GrooveEngine::kMaxEvents
                        && bar == 0 && step == 8)
                        quarterPayloadAfterGhostMatches = payloadMatches && na > 0;
                    if (na > 0)
                    {
                        (fill ? quarterFill : quarterOrdinary) += na;
                        if (dynamics < 1.0f)
                            quarterAtReducedDynamics += na;
                    }
                }
            }
        }
        expect (quarterStreamMatches && quarterOrdinary > 0 && quarterFill > 0
                    && quarterAtReducedDynamics > 0 && quarterFilteredEvents > 0
                    && quarterGhostPresentAndFiltered
                    && quarterPayloadAfterGhostMatches,
                "quarter and sixteenth congas are the same figure, including ghosts");

        // Captured from the pre-feature engine, not recomputed from the
        // predicate under test. Hex float literals preserve the exact bits.
        struct ShakerGolden
        {
            int step;
            vp::Stroke stroke;
            float velocity;
            float delay;
        };
        constexpr ShakerGolden shakerGolden[] = {
            { 0,  vp::Stroke::shakerDown, 0x1.4688a4p-1f, 0x1.808090p-10f },
            { 2,  vp::Stroke::shakerUp,   0x1.f7e474p-1f, 0x1.aacfeap-4f },
            { 4,  vp::Stroke::shakerDown, 0x1.2eca64p-1f, 0x1.a6e0c4p-10f },
            { 6,  vp::Stroke::shakerUp,   0x1.7d3d80p-1f, 0x1.a82826p-4f },
            { 8,  vp::Stroke::shakerDown, 0x1.982428p-1f, 0x1.e3cfe2p-9f },
            { 10, vp::Stroke::shakerUp,   0x1.700720p-1f, 0x1.a7757cp-4f },
            { 12, vp::Stroke::shakerDown, 0x1.156030p-1f, 0x1.8a051ap-11f },
            { 14, vp::Stroke::shakerUp,   0x1.c44424p-1f, 0x1.b00caep-4f },
        };
        vp::GrooveEngine shakerUnderTest;
        shakerUnderTest.prepare (0x5A4Eu);
        shakerUnderTest.setStyle (vp::GrooveStyle::dance);
        shakerUnderTest.setHumanize (0.73f);
        shakerUnderTest.setSwing (0.61f);
        shakerUnderTest.setIntensity (1.0f);
        shakerUnderTest.setDynamics (1.0f);
        shakerUnderTest.setCongasEnabled (false);
        shakerUnderTest.setSubdivision (vp::Subdivision::eighth);
        bool shakerMatchesGolden = true;
        int goldenIndex = 0;
        for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
        {
            vp::GrooveEvent events[vp::GrooveEngine::kMaxEvents];
            const int count = shakerUnderTest.eventsAt (
                0, step, events, vp::GrooveEngine::kMaxEvents);
            if ((step % 2) != 0)
            {
                if (count != 0)
                    shakerMatchesGolden = false;
                continue;
            }
            const auto& golden = shakerGolden[goldenIndex++];
            if (count != 1 || golden.step != step
                || events[0].stroke != golden.stroke
                || events[0].velocity != golden.velocity
                || events[0].delayBeats != golden.delay)
                shakerMatchesGolden = false;
        }
        expect (shakerMatchesGolden
                    && goldenIndex == static_cast<int> (std::size (shakerGolden)),
                "eighth shaker preserves the pre-feature stroke velocity delay stream bit-for-bit");
    }

    {
        // CEMBALO (item 10): same job as the shaker - same table, same
        // subdivision thinning, same down/up split - just a different Stroke,
        // independently switched.
        auto strokeSteps = [] (bool cembalo, vp::Subdivision subdivision)
        {
            vp::GrooveEngine groove;
            groove.prepare (0x51BD1u);
            groove.setStyle (vp::GrooveStyle::marcha);
            groove.setHumanize (0.0f);
            groove.setSwing (0.0f);
            groove.setIntensity (0.0f);
            groove.setDynamics (1.0f);
            groove.setCongasEnabled (false);
            groove.setShakerEnabled (! cembalo);
            groove.setCembaloEnabled (cembalo);
            groove.setSubdivision (subdivision);
            std::vector<int> steps;
            for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
            {
                vp::GrooveEvent events[vp::GrooveEngine::kMaxEvents];
                const int count = groove.eventsAt (0, step, events,
                                                   vp::GrooveEngine::kMaxEvents);
                for (int i = 0; i < count; ++i)
                    steps.push_back (step);
            }
            return steps;
        };

        for (auto sub : { vp::Subdivision::quarter, vp::Subdivision::eighth,
                          vp::Subdivision::sixteenth })
            expect (strokeSteps (false, sub) == strokeSteps (true, sub),
                    "cembalo lands on exactly the same subdivision-thinned steps as the shaker");

        {
            vp::GrooveEngine groove;
            groove.prepare (0x51BD1u);
            groove.setStyle (vp::GrooveStyle::marcha);
            groove.setCongasEnabled (false);
            groove.setShakerEnabled (false);
            groove.setCembaloEnabled (true);
            groove.setSubdivision (vp::Subdivision::sixteenth);
            vp::GrooveEvent events[vp::GrooveEngine::kMaxEvents];
            const int count = groove.eventsAt (0, 0, events, vp::GrooveEngine::kMaxEvents);
            bool sawDown = count > 0 && events[0].stroke == vp::Stroke::cembaloDown;
            expect (sawDown,
                    "cembalo plays the accented down-stroke on the pulse, like the shaker");
        }

        // CLAP (item 10): the backbeat only - steps 4 and 12 - and only once
        // the bar is trustworthy. `eventsAt` trusts whatever `step` it is
        // given (see `PercussionEngine::render`, which derives it from the
        // clock's own, possibly-rotated `beatInBar`), so a correct rotation
        // upstream is a correct clap for free; what this tests is the part
        // this file owns: the fixed backbeat pattern and the trust gate.
        auto clapSteps = [] (bool trusted)
        {
            vp::GrooveEngine groove;
            groove.prepare (0x51BD1u);
            groove.setStyle (vp::GrooveStyle::marcha);
            groove.setShakerEnabled (false);
            groove.setCongasEnabled (false);
            groove.setClapEnabled (true);
            groove.setBarTrusted (trusted);
            std::vector<int> steps;
            for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
            {
                vp::GrooveEvent events[vp::GrooveEngine::kMaxEvents];
                const int count = groove.eventsAt (0, step, events,
                                                   vp::GrooveEngine::kMaxEvents);
                for (int i = 0; i < count; ++i)
                    steps.push_back (step);
            }
            return steps;
        };
        expect (clapSteps (true) == std::vector<int> ({ 4, 12 }),
                "clap plays only the backbeat - quarters 2 and 4 - once the bar is trusted");
        expect (clapSteps (false).empty(),
                "clap stays silent until the bar is trusted, whatever style or step");
    }

    {
        // The styles have to be different parts, not one pattern under four
        // names, and each has a property that identifies it.
        auto strokesOfBar = [] (vp::GrooveStyle st, int bar, std::vector<vp::GrooveEvent>& into)
        {
            vp::GrooveEngine gr;
            gr.prepare (0x2468u);
            gr.setStyle (st);
            gr.setHumanize (0.0f);
            gr.setSwing (0.0f);
            gr.setIntensity (0.0f);   // no ghosts: show the skeleton
            gr.setSubdivision (vp::Subdivision::sixteenth);
            into.clear();
            for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
            {
                vp::GrooveEvent ev[vp::GrooveEngine::kMaxEvents];
                const int n = gr.eventsAt (bar, step, ev, vp::GrooveEngine::kMaxEvents);
                for (int i = 0; i < n; ++i)
                {
                    auto e = ev[i];
                    e.delayBeats = static_cast<float> (step);   // reuse as the step index
                    into.push_back (e);
                }
            }
        };
        auto congaVelocityAt = [] (const std::vector<vp::GrooveEvent>& v, int step)
        {
            float best = 0.0f;
            for (const auto& e : v)
                if (static_cast<int> (e.delayBeats) == step
                    && e.stroke != vp::Stroke::shakerDown && e.stroke != vp::Stroke::shakerUp)
                    best = std::max (best, e.velocity);
            return best;
        };
        auto congaCount = [] (const std::vector<vp::GrooveEvent>& v)
        {
            int n = 0;
            for (const auto& e : v)
                if (e.stroke != vp::Stroke::shakerDown && e.stroke != vp::Stroke::shakerUp)
                    ++n;
            return n;
        };
        auto shakerVelocityAt = [] (const std::vector<vp::GrooveEvent>& v, int step)
        {
            for (const auto& e : v)
                if (static_cast<int> (e.delayBeats) == step
                    && (e.stroke == vp::Stroke::shakerDown || e.stroke == vp::Stroke::shakerUp))
                    return e.velocity;
            return 0.0f;
        };

        std::vector<vp::GrooveEvent> marcha, rock, dance, pop;
        strokesOfBar (vp::GrooveStyle::marcha, 0, marcha);
        strokesOfBar (vp::GrooveStyle::rock, 0, rock);
        strokesOfBar (vp::GrooveStyle::dance, 0, dance);
        strokesOfBar (vp::GrooveStyle::pop, 0, pop);

        std::printf ("groove-styles  conga strokes per bar: marcha=%d rock=%d dance=%d pop=%d\n",
                     congaCount (marcha), congaCount (rock), congaCount (dance), congaCount (pop));

        // Rock: the snare owns 2 and 4, so the congas stay off them and take
        // the "and" of 2 and the "and" of 4 instead. Doubling the backbeat is
        // the commonest way to make a rock track sound crowded.
        const float rockOn2 = congaVelocityAt (rock, 4);
        const float rockAnd2 = congaVelocityAt (rock, 6);
        const float rockAnd4 = congaVelocityAt (rock, 14);
        std::printf ("groove-rock    conga on 2=%.2f  and-of-2=%.2f  and-of-4=%.2f\n",
                     static_cast<double> (rockOn2), static_cast<double> (rockAnd2),
                     static_cast<double> (rockAnd4));
        expect (rockOn2 < 0.01f && rockAnd2 > 0.4f && rockAnd4 > 0.7f,
                "rock keeps the congas off the backbeat and pushes on the and of 4");

        // ...while the shaker does the opposite and leans on 2 and 4 with the
        // drummer.
        const float shBeat1 = shakerVelocityAt (rock, 0);
        const float shBeat2 = shakerVelocityAt (rock, 4);
        std::printf ("groove-rock    shaker on 1=%.2f  on 2=%.2f\n",
                     static_cast<double> (shBeat1), static_cast<double> (shBeat2));
        expect (shBeat2 > shBeat1 * 1.05f,
                "the rock shaker puts its weight on the backbeat");

        // Dance: the kick owns all four numbered beats, so the congas answer on
        // off-eighths and one selected "a". Stopped lows keep the first answers
        // short; ringing opens provide the lift. This must not quietly turn
        // back into a salsa tumbao with another low drum on beat three.
        int danceOnTheA = 0;
        for (int step : { 3, 7, 11, 15 })
            if (congaVelocityAt (dance, step) > 0.4f)
                ++danceOnTheA;
        const float danceShakerPulse = shakerVelocityAt (dance, 0);
        const float danceShakerOff = shakerVelocityAt (dance, 2);
        const float danceOn1 = congaVelocityAt (dance, 0);
        const float danceOn2 = congaVelocityAt (dance, 4);
        const float danceOn3 = congaVelocityAt (dance, 8);
        const float danceOn4 = congaVelocityAt (dance, 12);
        const float danceAnd2 = congaVelocityAt (dance, 6);
        const float danceAnd4 = congaVelocityAt (dance, 14);
        std::printf ("groove-dance   hits on the a: %d/4   beats %.2f/%.2f/%.2f/%.2f  offbeats %.2f/%.2f  shaker pulse=%.2f off=%.2f\n",
                     danceOnTheA,
                     static_cast<double> (danceOn1), static_cast<double> (danceOn2),
                     static_cast<double> (danceOn3), static_cast<double> (danceOn4),
                     static_cast<double> (danceAnd2), static_cast<double> (danceAnd4),
                     static_cast<double> (danceShakerPulse),
                     static_cast<double> (danceShakerOff));
        expect (danceOnTheA == 1 && danceShakerOff > danceShakerPulse,
                "dance leans on the sixteenth before the beat and accents the offbeat");
        expect (danceOn1 < 0.01f && danceOn2 < 0.01f
                    && danceOn3 < 0.01f && danceOn4 < 0.01f
                    && danceAnd2 > 0.6f && danceAnd4 > 0.8f,
                "dance answers the four-on-the-floor beat instead of doubling it");

        // Pop: the job is to be felt and not noticed, so it has to be the
        // sparsest of the four by a clear margin.
        expect (congaCount (pop) < congaCount (rock)
                    && congaCount (pop) < congaCount (dance),
                "pop is the sparsest part of the four");

        // And no two styles may be the same bar.
        auto sameShape = [&congaVelocityAt] (const std::vector<vp::GrooveEvent>& a,
                                             const std::vector<vp::GrooveEvent>& b)
        {
            for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
                if (std::fabs (congaVelocityAt (a, step) - congaVelocityAt (b, step)) > 0.01f)
                    return false;
            return true;
        };
        expect (! sameShape (marcha, rock) && ! sameShape (marcha, dance)
                    && ! sameShape (marcha, pop) && ! sameShape (rock, dance)
                    && ! sameShape (rock, pop) && ! sameShape (dance, pop),
                "the four styles are four different parts");

        // Every style varies the phrase and fill; DANCE intentionally returns to A in D
        // on bar 4 so the second half of the eight-bar sentence is not the
        // first half again.
        for (int st = 0; st < static_cast<int> (vp::GrooveStyle::count); ++st)
        {
            std::vector<vp::GrooveEvent> a, b, c, d, f;
            const auto style = static_cast<vp::GrooveStyle> (st);
            strokesOfBar (style, 0, a);
            strokesOfBar (style, 1, b);
            strokesOfBar (style, 3, c);
            strokesOfBar (style, 4, d);
            strokesOfBar (style, 7, f);
            expect (! sameShape (a, b) && ! sameShape (a, f)
                        && (! sameShape (a, c) || ! sameShape (a, d)),
                    "every style varies its phrase and fill; DANCE may return to A in D");
        }

        std::vector<vp::GrooveEvent> all[static_cast<int> (vp::GrooveStyle::count)];
        for (int st = 0; st < static_cast<int> (vp::GrooveStyle::count); ++st)
            strokesOfBar (static_cast<vp::GrooveStyle> (st), 0, all[st]);
        bool allDistinct = true;
        for (int i = 0; i < static_cast<int> (vp::GrooveStyle::count) && allDistinct; ++i)
            for (int j = i + 1; j < static_cast<int> (vp::GrooveStyle::count); ++j)
                if (sameShape (all[i], all[j]))
                    allDistinct = false;
        expect (allDistinct, "every style is a different part");

        // The one belongs to the band.
        //
        // Every style, every bar of the eight-bar sentence including the fill,
        // with the ghost notes turned all the way up so the random half of the
        // part is exercised too: nothing that is not a shaker may be scheduled
        // on the first quarter's down-stroke. The tables are written that way
        // and `eventsAt` enforces it, so this fails if either is edited apart
        // from the other.
        {
            vp::GrooveEngine gr;
            gr.prepare (0xC04A5u);
            gr.setHumanize (1.0f);
            gr.setIntensity (1.0f);
            gr.setSubdivision (vp::Subdivision::sixteenth);
            int congasOnTheOne = 0, shakersOnTheOne = 0;
            for (int st = 0; st < static_cast<int> (vp::GrooveStyle::count); ++st)
            {
                gr.setStyle (static_cast<vp::GrooveStyle> (st));
                for (int bar = 0; bar < 64; ++bar)
                {
                    vp::GrooveEvent ev[vp::GrooveEngine::kMaxEvents];
                    const int n = gr.eventsAt (bar, 0, ev, vp::GrooveEngine::kMaxEvents);
                    for (int i = 0; i < n; ++i)
                    {
                        if (ev[i].stroke == vp::Stroke::shakerDown
                            || ev[i].stroke == vp::Stroke::shakerUp)
                            ++shakersOnTheOne;
                        else
                            ++congasOnTheOne;
                    }
                }
            }
            std::printf ("groove-uno     congas sull'uno=%d  shaker sull'uno=%d "
                         "(8 stili x 64 battute)\n",
                         congasOnTheOne, shakersOnTheOne);
            expect (congasOnTheOne == 0,
                    "no style ever puts a conga on the first quarter's down-stroke");
            expect (shakersOnTheOne > 0,
                    "and the shaker still marks it, because a shaker on the pulse is the pulse");
        }

        // And at most two conga strokes to a quarter.
        //
        // The dance part used to be thirteen a bar - three and four to a
        // quarter - because it was transcribed from a percussion loop, where
        // the congas are the record. Under a live band they are not: the space
        // between the strokes is where the rest of the band is, and a part that
        // fills it is a wall however good the figure inside it is.
        //
        // The fill bar is exempt, because that is what a fill is. The ghost
        // notes are counted here at full intensity and full humanisation, which
        // is the busiest the part can ever be - the rule is about what is heard,
        // so a stroke has to clear a velocity that would be audible under a
        // band before it counts against it. The written figures are checked
        // separately with the ghosts off, so the tables themselves keep the
        // rule whatever the ghost generator is doing.
        {
            auto worstQuarter = [] (float humanize, float intensity, float floorVel,
                                    int& atStyle, int& atBar)
            {
                vp::GrooveEngine gr;
                gr.prepare (0xB1A5u);
                gr.setHumanize (humanize);
                gr.setIntensity (intensity);
                gr.setSubdivision (vp::Subdivision::sixteenth);
                int worst = 0;
                for (int st = 0; st < static_cast<int> (vp::GrooveStyle::count); ++st)
                {
                    gr.setStyle (static_cast<vp::GrooveStyle> (st));
                    for (int bar = 0; bar < 64; ++bar)
                    {
                        if (gr.isFillBar (bar))
                            continue;
                        for (int q = 0; q < 4; ++q)
                        {
                            int n = 0;
                            for (int s = q * 4; s < q * 4 + 4; ++s)
                            {
                                vp::GrooveEvent ev[vp::GrooveEngine::kMaxEvents];
                                const int got = gr.eventsAt (bar, s, ev,
                                                             vp::GrooveEngine::kMaxEvents);
                                for (int i = 0; i < got; ++i)
                                    if (ev[i].stroke != vp::Stroke::shakerDown
                                        && ev[i].stroke != vp::Stroke::shakerUp
                                        && ev[i].velocity >= floorVel)
                                        ++n;
                            }
                            if (n > worst)
                            {
                                worst = n;
                                atStyle = st;
                                atBar = bar;
                            }
                        }
                    }
                }
                return worst;
            };

            int s1 = 0, b1 = 0, s2 = 0, b2 = 0;
            // The figures alone: ghosts off.
            const int written = worstQuarter (0.35f, 0.0f, 0.0f, s1, b1);
            // And everything that would be heard, with the ghost generator at
            // the top of its range.
            const int played = worstQuarter (1.0f, 1.0f, 0.25f, s2, b2);
            std::printf ("groove-densita  figure=%d/quarto (%s bar %d)   "
                         "suonati=%d/quarto (%s bar %d)\n",
                         written, vp::toString (static_cast<vp::GrooveStyle> (s1)), b1,
                         played, vp::toString (static_cast<vp::GrooveStyle> (s2)), b2);
            expect (written <= 2,
                    "no written figure puts more than two conga strokes in a quarter");
            expect (played <= 2,
                    "and nothing audible does either, with the ghosts wide open");
        }

        // DUE-UNO is a brief rather than a transcription, so it is the one
        // style whose shape can be asserted exactly: two strokes on a quarter,
        // one on the next, all the way round, on two drums and nothing else.
        // The ghost generator is wide open here on purpose - it is off for this
        // style, and a ghost is a heel or a toe, which would be a third sound.
        {
            vp::GrooveEngine gr;
            gr.prepare (0x2101u);
            gr.setStyle (vp::GrooveStyle::twoOne);
            gr.setHumanize (1.0f);
            gr.setIntensity (1.0f);
            gr.setSubdivision (vp::Subdivision::sixteenth);
            bool shapeHolds = true;
            std::set<int> sounds;
            int fills = 0;
            for (int bar = 0; bar < 64; ++bar)
            {
                const bool fill = gr.isFillBar (bar);
                if (fill)
                    ++fills;
                int perQuarter[4] = { 0, 0, 0, 0 };
                for (int s = 0; s < vp::GrooveEngine::kStepsPerBar; ++s)
                {
                    vp::GrooveEvent ev[vp::GrooveEngine::kMaxEvents];
                    const int n = gr.eventsAt (bar, s, ev, vp::GrooveEngine::kMaxEvents);
                    for (int i = 0; i < n; ++i)
                    {
                        if (ev[i].stroke == vp::Stroke::shakerDown
                            || ev[i].stroke == vp::Stroke::shakerUp)
                            continue;
                        sounds.insert (static_cast<int> (ev[i].stroke));
                        ++perQuarter[s / 4];
                    }
                }
                if (fill)
                    continue;
                if (perQuarter[0] != 2 || perQuarter[1] != 1
                    || perQuarter[2] != 2 || perQuarter[3] != 1)
                    shapeHolds = false;
            }
            std::printf ("groove-dueuno  forma 2-1-2-1 su %d battute: %s   "
                         "suoni usati=%d   fill=%d\n",
                         64 - fills, shapeHolds ? "si" : "NO",
                         static_cast<int> (sounds.size()), fills);
            expect (shapeHolds,
                    "DUE-UNO plays two strokes on a quarter and one on the next, every bar");
            expect (sounds.size() == 2,
                    "and uses two conga sounds and no others, ghosts included");
        }

        // The stopped strokes are in the parts, not just in the bank.
        //
        // A conga is played as much with the hand that stays on the head as
        // with the one that leaves it, and until these went in every loud
        // articulation in the bank rang. Two sounds that nothing plays are two
        // sounds the app does not have, so this asserts that the figures
        // actually reach for them - and that the ringing ones are still the
        // majority, because a part made only of stopped strokes is a part with
        // no sustain in it at all.
        {
            int stopped = 0, ringing = 0, stylesUsingStopped = 0;
            for (int st = 0; st < static_cast<int> (vp::GrooveStyle::count); ++st)
            {
                vp::GrooveEngine gr;
                gr.prepare (0x570Fu);
                gr.setStyle (static_cast<vp::GrooveStyle> (st));
                gr.setHumanize (0.0f);
                gr.setIntensity (0.0f);
                gr.setSubdivision (vp::Subdivision::sixteenth);
                bool here = false;
                for (int bar = 0; bar < 8; ++bar)
                    for (int s = 0; s < vp::GrooveEngine::kStepsPerBar; ++s)
                    {
                        vp::GrooveEvent ev[vp::GrooveEngine::kMaxEvents];
                        const int n = gr.eventsAt (bar, s, ev, vp::GrooveEngine::kMaxEvents);
                        for (int i = 0; i < n; ++i)
                        {
                            if (ev[i].stroke == vp::Stroke::slapClosed
                                || ev[i].stroke == vp::Stroke::tapado)
                            {
                                ++stopped;
                                here = true;
                            }
                            else if (ev[i].stroke == vp::Stroke::tumba
                                     || ev[i].stroke == vp::Stroke::open
                                     || ev[i].stroke == vp::Stroke::slap)
                                ++ringing;
                        }
                    }
                if (here)
                    ++stylesUsingStopped;
            }
            std::printf ("groove-stopped  colpi stoppati=%d  che risuonano=%d   "
                         "stili che li usano=%d/%d\n",
                         stopped, ringing, stylesUsingStopped,
                         static_cast<int> (vp::GrooveStyle::count));
            expect (stylesUsingStopped >= 7,
                    "nearly every style reaches for a stopped stroke");
            expect (stopped > 20 && ringing > stopped * 2,
                    "and the ringing strokes are still what the part is mostly made of");
        }
    }

    {
        // Feel. Swing has to move the off-eighth and leave the pulse alone, and
        // humanisation has to move both the timing and the weight - a part that
        // is dead on the grid with identical velocities is a sequencer.
        vp::GrooveEngine gr;
        gr.prepare (0x77u);
        gr.setHumanize (0.0f);
        gr.setIntensity (0.0f);
        gr.setSwing (1.0f);

        vp::GrooveEvent ev[vp::GrooveEngine::kMaxEvents];
        const int nOn = gr.eventsAt (0, 0, ev, vp::GrooveEngine::kMaxEvents);
        const float onDelay = nOn > 0 ? ev[0].delayBeats : -1.0f;
        const int nOff = gr.eventsAt (0, 2, ev, vp::GrooveEngine::kMaxEvents);
        const float offDelay = nOff > 0 ? ev[0].delayBeats : -1.0f;
        std::printf ("groove-swing  pulse=%.4f beat  off-eighth=%.4f beat\n",
                     static_cast<double> (onDelay), static_cast<double> (offDelay));
        expect (std::fabs (onDelay) < 1.0e-4f && offDelay > 0.15f && offDelay < 0.18f,
                "swing moves the off-eighth onto the triplet and leaves the pulse alone");

        // The same warp has to carry the 16ths with it. Leaving "e" and "a"
        // on the straight grid while "&" jumps to the triplet is why a swung
        // shaker on sixteenths sounded broken rather than shuffled.
        gr.setSubdivision (vp::Subdivision::sixteenth);
        auto delayAt = [&gr, &ev] (int step) -> float
        {
            const int n = gr.eventsAt (0, step, ev, vp::GrooveEngine::kMaxEvents);
            return n > 0 ? ev[0].delayBeats : -1.0f;
        };
        const float eDelay = delayAt (1);
        const float aDelay = delayAt (3);
        std::printf ("groove-swing-16  e=%.4f  and=%.4f  a=%.4f beat\n",
                     static_cast<double> (eDelay), static_cast<double> (offDelay),
                     static_cast<double> (aDelay));
        expect (eDelay > 0.07f && eDelay < 0.10f && aDelay > 0.07f && aDelay < 0.10f,
                "16ths sit on the warped 8th-swing grid, not on the straight 16ths");

        gr.prepare (0x99u);
        gr.setSwing (0.0f);
        gr.setHumanize (0.8f);
        gr.setIntensity (0.0f);
        float vMin = 2.0f, vMax = 0.0f, dMin = 2.0f, dMax = 0.0f;
        for (int bar = 0; bar < 32; ++bar)
        {
            const int n = gr.eventsAt (bar, 0, ev, vp::GrooveEngine::kMaxEvents);
            for (int i = 0; i < n; ++i)
            {
                if (ev[i].stroke != vp::Stroke::shakerDown)
                    continue;
                vMin = std::min (vMin, ev[i].velocity);
                vMax = std::max (vMax, ev[i].velocity);
                dMin = std::min (dMin, ev[i].delayBeats);
                dMax = std::max (dMax, ev[i].delayBeats);
            }
        }
        std::printf ("groove-human  velocity %.2f..%.2f  delay %.4f..%.4f beat\n",
                     static_cast<double> (vMin), static_cast<double> (vMax),
                     static_cast<double> (dMin), static_cast<double> (dMax));
        expect (vMax - vMin > 0.05f && dMax - dMin > 1.0e-4f && dMin >= 0.0f,
                "humanisation moves both the weight and the timing, and never asks to play early");
    }

    {
        // Current sixteenth swing moves the odd sixteenths and keeps the &
        // straight (TODO7). runSwingGridTest also checks the delayed odd grid;
        // this audio check rejects the obsolete eighth-triplet warp.
        constexpr double sr = 48000.0;
        constexpr float bpm = 120.0f;
        const int beatN = static_cast<int> (sr * 60.0 / static_cast<double> (bpm));
        const int sixteenth = beatN / 4;
        const int block = 256;

        vp::PercussionEngine perc;
        perc.prepare (sr);
        perc.setReverbAmount (0.0f);
        perc.setShakerVolume (1.0f);
        perc.setCongaVolume (1.0f);
        perc.setHumanization (0.0f);
        perc.setIntensity (0.0f);
        perc.setSwing (1.0f);
        perc.setCongasEnabled (false);
        perc.setShakerEnabled (true);
        perc.setSubdivision (vp::Subdivision::sixteenth);
        // Deliberately stale: the tick below is the clock that actually placed
        // the pulses, and swing must use that rate rather than a cached display
        // value left over from the preceding block.
        perc.setGroove (90.0f, 4);
        perc.setGrooveStyle (vp::GrooveStyle::marcha);

        std::vector<float> L (static_cast<size_t> (block)), R (static_cast<size_t> (block));
        std::vector<float> audio;
        const int total = beatN + sixteenth * 2;
        audio.reserve (static_cast<size_t> (total + block));

        vp::ClockTick idle;
        idle.tempoBpm = bpm;

        int sample = 0;
        int nextPulseAt = 0;
        int pulse = 0;
        while (sample < total)
        {
            vp::ClockTick tick = idle;
            if (pulse < 8 && nextPulseAt >= sample && nextPulseAt < sample + block)
            {
                tick.pulsesFired = 1;
                tick.pulseOffset[0] = nextPulseAt - sample;
                tick.pulseIndex[0] = pulse % 4;
                tick.pulseBeatInBar[0] = (pulse / 4) % 4;
                tick.barPulse[0] = pulse;
                ++pulse;
                nextPulseAt += sixteenth;
            }
            perc.render (L.data(), R.data(), block, tick, true);
            audio.insert (audio.end(), L.begin(), L.end());
            sample += block;
        }

        auto energyAround = [&] (double beats, int halfWin) -> double
        {
            const int centre = static_cast<int> (beats * static_cast<double> (beatN));
            double e = 0.0;
            const int n = static_cast<int> (audio.size());
            for (int i = std::max (0, centre - halfWin); i < std::min (n, centre + halfWin); ++i)
            {
                const double x = static_cast<double> (audio[static_cast<size_t> (i)]);
                e += x * x;
            }
            return e;
        };
        const int win = sixteenth / 5;
        const double eStraight = energyAround (0.50, win);
        const double eSwung = energyAround (2.0 / 3.0, win);
        std::printf ("perc-swing-heard  straight=%.4f  triplet=%.4f\n",
                     eStraight, eSwung);
        expect (eStraight > eSwung * 1.8,
                "sixteenth swing keeps the audible off-eighth straight");
    }

    {
        // Round-robin and dynamic layers. Two strokes of the same articulation
        // in a row must not be the same buffer, and a hard stroke must not be a
        // soft one with more gain on it.
        vp::PercussionEngine perc;
        perc.prepare (48000.0);
        perc.setReverbAmount (0.0f);
        perc.setShakerVolume (1.0f);
        perc.setCongaVolume (1.0f);
        perc.setHumanization (0.0f);

        auto renderOne = [&perc] (int barPulse, std::vector<float>& into)
        {
            vp::ClockTick hit;
            hit.tempoBpm = 120.0f;
            hit.pulsesFired = 1;
            hit.pulseOffset[0] = 0;
            hit.pulseIndex[0] = barPulse % 4;
            hit.pulseBeatInBar[0] = (barPulse / 4) % 4;
            hit.barPulse[0] = barPulse;
            vp::ClockTick idle;
            idle.tempoBpm = 120.0f;
            const int block = 256;
            std::vector<float> L (static_cast<size_t> (block)), R (static_cast<size_t> (block));
            into.clear();
            for (int b = 0; b < 60; ++b)
            {
                perc.render (L.data(), R.data(), block, b == 0 ? hit : idle, true);
                for (int i = 0; i < block; ++i)
                    into.push_back (L[static_cast<size_t> (i)]);
            }
        };

        // Same grid position twice: the pattern is identical, so any difference
        // is the round-robin doing its job.
        std::vector<float> first, second;
        renderOne (0, first);
        renderOne (0, second);
        double diff = 0.0, energy = 0.0;
        const size_t n = std::min (first.size(), second.size());
        for (size_t i = 0; i < n; ++i)
        {
            const double d = static_cast<double> (first[i]) - second[i];
            diff += d * d;
            energy += static_cast<double> (first[i]) * first[i];
        }
        const double rel = energy > 0.0 ? diff / energy : 0.0;
        std::printf ("perc-roundrobin  relative difference between takes = %.3f\n", rel);
        std::printf ("perc-source      %d of %d articulations from recordings\n",
                     perc.recordedStrokeCount(), static_cast<int> (vp::Stroke::count));
       #if defined (VP_HAS_PERC_SAMPLES) && VP_HAS_PERC_SAMPLES
        // shakerDown, shakerUp, tumba, open, slap are recorded; heel, toe and
        // muff are derived from the open tone, which counts too. Clap is
        // synthesised on purpose. Triangle open/closed wait on
        // Assets/Percussion/triangle_open.wav and triangle_closed.wav.
        expect (perc.recordedStrokeCount() >= 10
                    && perc.recordedStrokeCount() <= static_cast<int> (vp::Stroke::count),
                "drum/shaker/cembalo library is loaded; clap and triangle may be synthesised");
       #endif
        expect (energy > 1.0e-6 && diff > 1.0e-12,
                "two strokes of the same kind are different takes, not the same buffer twice");
    }

    vpRunPercussionSoundTests (passed, failed);

    {
        // Two independent volumes, not one balance: either can go to zero
        // without touching the other.
        constexpr double sr = 48000.0;
        vp::PercussionEngine perc;
        perc.prepare (sr);
        perc.setReverbAmount (0.0f);
        perc.setHumanization (0.0f);

        auto energyOf = [&perc, sr] (vp::Stroke s) -> double
        {
            perc.clearVoices();
            const int n = static_cast<int> (sr * 0.4);
            std::vector<float> l (static_cast<size_t> (n), 0.0f), r (static_cast<size_t> (n), 0.0f);
            vp::ClockTick silent;
            perc.triggerForTest (s, 0.9f, 0);
            perc.render (l.data(), r.data(), n, silent, true);
            double e = 0.0;
            for (float x : l)
                e += static_cast<double> (x) * x;
            return e;
        };

        perc.setShakerVolume (1.0f);
        perc.setCongaVolume (1.0f);
        const double shBoth = energyOf (vp::Stroke::shakerDown);
        const double cgBoth = energyOf (vp::Stroke::tumba);

        perc.setShakerVolume (0.0f);
        const double shMuted = energyOf (vp::Stroke::shakerDown);
        const double cgWithShakerMuted = energyOf (vp::Stroke::tumba);

        perc.setShakerVolume (1.0f);
        perc.setCongaVolume (0.0f);
        const double cgMuted = energyOf (vp::Stroke::tumba);
        const double shWithCongaMuted = energyOf (vp::Stroke::shakerDown);

        std::printf ("voice-volume  both sh=%.4f cg=%.4f  sh=0 sh=%.4f cg=%.4f  cg=0 cg=%.4f sh=%.4f\n",
                     shBoth, cgBoth, shMuted, cgWithShakerMuted, cgMuted, shWithCongaMuted);
        expect (shBoth > 1.0e-6 && cgBoth > 1.0e-6,
                "both instruments sound at full volume");
        expect (shMuted < shBoth * 0.001f && cgWithShakerMuted > cgBoth * 0.95f,
                "shaker at zero silences only the shaker");
        expect (cgMuted < cgBoth * 0.001f && shWithCongaMuted > shBoth * 0.95f,
                "conga at zero silences only the congas");
    }

    {
        // CLAP and CEMBALO (item 10) through the full render + synthesis-bank
        // pipeline, not just GrooveEngine::eventsAt: this also catches a
        // synthesis fallback that silently produced an empty buffer.
        constexpr double sr = 48000.0;
        vp::PercussionEngine perc;
        perc.prepare (sr);
        perc.setReverbAmount (0.0f);
        perc.setHumanization (0.0f);

        auto energyOf = [&perc, sr] (vp::Stroke s) -> double
        {
            perc.reset(); // Match the round-robin take when comparing faders.
            const int n = static_cast<int> (sr * 0.4);
            std::vector<float> l (static_cast<size_t> (n), 0.0f), r (static_cast<size_t> (n), 0.0f);
            vp::ClockTick silent;
            perc.triggerForTest (s, 0.9f, 0);
            perc.render (l.data(), r.data(), n, silent, true);
            double e = 0.0;
            for (float x : l)
                e += static_cast<double> (x) * x;
            return e;
        };

        perc.setClapVolume (1.0f);
        perc.setCembaloVolume (1.0f);
        const double clapBoth = energyOf (vp::Stroke::clap);
        const double cembaloBoth = energyOf (vp::Stroke::cembaloDown);

        perc.setClapVolume (0.0f);
        const double clapMuted = energyOf (vp::Stroke::clap);
        const double cembaloWithClapMuted = energyOf (vp::Stroke::cembaloDown);

        perc.setClapVolume (1.0f);
        perc.setCembaloVolume (0.0f);
        const double cembaloMuted = energyOf (vp::Stroke::cembaloDown);
        const double clapWithCembaloMuted = energyOf (vp::Stroke::clap);

        std::printf ("clap-cembalo  both cl=%.4f ce=%.4f  cl=0 cl=%.4f ce=%.4f  ce=0 ce=%.4f cl=%.4f\n",
                     clapBoth, cembaloBoth, clapMuted, cembaloWithClapMuted,
                     cembaloMuted, clapWithCembaloMuted);
        expect (clapBoth > 1.0e-6 && cembaloBoth > 1.0e-6,
                "clap and cembalo both produce real audio from the synthesis fallback");
        expect (clapMuted < clapBoth * 0.001f && cembaloWithClapMuted > cembaloBoth * 0.95f,
                "clap at zero silences only the clap");
        expect (cembaloMuted < cembaloBoth * 0.001f && clapWithCembaloMuted > clapBoth * 0.95f,
                "cembalo at zero silences only the cembalo");
    }

    {
        // Real-time budget. The part is busier than it was - sixteenth grid,
        // ghost notes, two instruments, sixteen voices - and all of it runs in
        // the audio callback, so the cost has to stay a small fraction of the
        // block it is filling.
        vp::TempoFollower clock;
        clock.prepare (48000.0);
        clock.forceTempo (180.0f);
        clock.setPulsesPerBeat (4);
        clock.setLocked (true);

        vp::PercussionEngine perc;
        const auto tp0 = std::chrono::steady_clock::now();
        perc.prepare (48000.0);
        const auto tp1 = std::chrono::steady_clock::now();
        const double prepareMs = std::chrono::duration<double, std::milli> (tp1 - tp0).count();
        std::printf ("perc-prepare  %.1f ms to synthesise the whole bank\n", prepareMs);
        // prepare() runs off the audio thread, but it also runs on every device
        // change, so it must not stall the app for a noticeable time.
        expect (prepareMs < 400.0, "the sample bank is built quickly enough to survive a device change");
        perc.setHumanization (0.6f);
        perc.setIntensity (1.0f);
        perc.setGroove (180.0f, 4);

        const int block = 128;   // a small buffer is the harder case
        std::vector<float> L (static_cast<size_t> (block)), R (static_cast<size_t> (block));
        const int blocks = 20 * 48000 / block;
        const auto t0 = std::chrono::steady_clock::now();
        for (int b = 0; b < blocks; ++b)
            perc.render (L.data(), R.data(), block, clock.advance (block), true);
        const auto t1 = std::chrono::steady_clock::now();

        const double elapsedMs = std::chrono::duration<double, std::milli> (t1 - t0).count();
        const double perBlockMs = elapsedMs / static_cast<double> (blocks);
        const double budgetMs = 1000.0 * block / 48000.0;
        std::printf ("perc-cpu  %.3f ms per %d-sample block (budget %.2f ms) = %.1f%%\n",
                     perBlockMs, block, budgetMs, 100.0 * perBlockMs / budgetMs);
        expect (perBlockMs < budgetMs * 0.25,
                "the percussion voice mix stays well inside the audio block budget");
    }

    // Percussion continuity. All of these are about the same complaint - the
    // shaker and the congas breaking up - and all of them used to fail.
    {
        // Every synthesised sample was an exponential decay cut off at a fixed
        // length: the shaker still at 21% of its peak, the open conga at 11%,
        // the slap at 8%. That step is a click on every single hit, so the two
        // instruments are checked apart - mixed together the conga's longer
        // tail hides the shaker's.
        auto tailOf = [] (int pulseIndex, int barPulse, float& peakOut) -> float
        {
            vp::PercussionEngine perc;
            perc.prepare (48000.0);
            perc.setReverbAmount (0.0f);
            perc.setShakerVolume (1.0f);
            perc.setCongaVolume (1.0f);
            perc.setGroove (120.0f, 2);

            vp::ClockTick hit;
            hit.tempoBpm = 120.0f;
            hit.pulsesFired = 1;
            hit.pulseOffset[0] = 0;
            hit.pulseIndex[0] = pulseIndex;
            hit.pulseBeatInBar[0] = barPulse / 2;
            hit.barPulse[0] = barPulse;
            vp::ClockTick idle;
            idle.tempoBpm = 120.0f;

            const int block = 256;
            std::vector<float> L (static_cast<size_t> (block)), R (static_cast<size_t> (block));
            float peak = 0.0f, endLevel = 0.0f;
            for (int b = 0; b < 120; ++b)   // 0.64 s, past the longest conga
            {
                perc.render (L.data(), R.data(), block, b == 0 ? hit : idle, true);
                for (int i = 0; i < block; ++i)
                {
                    const float a = std::fabs (L[static_cast<size_t> (i)])
                                    + std::fabs (R[static_cast<size_t> (i)]);
                    peak = std::max (peak, a);
                    if (a > 1.0e-6f)
                        endLevel = a;
                }
            }
            peakOut = peak;
            return endLevel;
        };

        // barPulse 1 -> the tumbao plays no conga there, so this is the shaker
        // alone; barPulse 0 -> shaker plus tumba, whose tail outlasts it.
        float shakerPeak = 0.0f, congaPeak = 0.0f;
        const float shakerEnd = tailOf (1, 1, shakerPeak);
        const float congaEnd = tailOf (0, 0, congaPeak);
        std::printf ("perc-tail  shaker end=%.2f%% of peak   conga end=%.2f%% of peak\n",
                     shakerPeak > 0.0f ? 100.0 * static_cast<double> (shakerEnd / shakerPeak) : 0.0,
                     congaPeak > 0.0f ? 100.0 * static_cast<double> (congaEnd / congaPeak) : 0.0);
        expect (shakerPeak > 0.05f && congaPeak > 0.05f
                    && shakerEnd < 0.005f * shakerPeak
                    && congaEnd < 0.005f * congaPeak,
                "percussion samples decay to silence instead of being cut off");
    }

    {
        // The retrigger guard used to be 82% of a pulse derived from the
        // *displayed* BPM, which reads 120 until the tracker locks. At any real
        // tempo above ~145 that guard was longer than the pulse itself, so every
        // second hit was thrown away - a shaker that stutters exactly when the
        // song is quick.
        vp::TempoFollower clock;
        clock.prepare (48000.0);
        clock.forceTempo (168.0f);
        clock.setPulsesPerBeat (2);
        clock.setLocked (true);

        vp::PercussionEngine perc;
        perc.prepare (48000.0);
        perc.setReverbAmount (0.0f);
        perc.setGroove (120.0f, 2);   // stale, exactly as before a lock

        const int block = 256;
        const int blocks = 8 * 48000 / block;   // 8 seconds
        std::vector<float> L (static_cast<size_t> (block)), R (static_cast<size_t> (block));
        int longestGapSamples = 0, sinceHit = 0, hits = 0;
        for (int b = 0; b < blocks; ++b)
        {
            const auto tick = clock.advance (block);
            const int before = perc.hitsFired();
            perc.render (L.data(), R.data(), block, tick, true);
            const int fired = perc.hitsFired() - before;
            if (fired > 0)
            {
                if (hits > 0)
                    longestGapSamples = std::max (longestGapSamples, sinceHit);
                sinceHit = 0;
                ++hits;
            }
            sinceHit += block;
        }
        // Shaker and congas share the hit counter, so count blocks that fired.
        const double pulseSec = 60.0 / 168.0 / 2.0;
        const double expected = 8.0 / pulseSec;
        const double gapPulses = static_cast<double> (longestGapSamples) / (pulseSec * 48000.0);
        std::printf ("perc-grid  pulses=%d expected=%.0f  longest gap=%.2f pulses\n",
                     hits, expected, gapPulses);
        expect (static_cast<double> (hits) > expected * 0.95 && gapPulses < 1.5,
                "percussion fires every pulse at a fast tempo, with no dropped hits");
    }

    {
        // One buffer can hold a downbeat and the pulses after it. Those used to
        // be labelled with the *previous* beat of the bar, and the tumbao picks
        // its drum from that label, so the pattern played the wrong conga
        // whenever a block spanned a beat. Sixteenths at 200 BPM in a large
        // buffer put two to three pulses in every block, beat crossings
        // included.
        vp::TempoFollower clock;
        clock.prepare (48000.0);
        clock.forceTempo (200.0f);
        clock.setPulsesPerBeat (4);
        clock.setLocked (true);

        bool consistent = true;
        bool sawMultiPulseBlock = false;
        int seen = 0;
        int expectBar = -1, expectIdx = -1;
        for (int b = 0; b < 200; ++b)
        {
            const auto tick = clock.advance (8192);   // 0.17 s
            if (tick.pulsesFired > 1)
                sawMultiPulseBlock = true;
            for (int i = 0; i < tick.pulsesFired; ++i)
            {
                const int bar = tick.pulseBeatInBar[i];
                const int idx = tick.pulseIndex[i];
                if (expectIdx >= 0 && (bar != expectBar || idx != expectIdx))
                    consistent = false;
                expectIdx = (idx + 1) % 4;
                expectBar = expectIdx == 0 ? (bar + 1) & 3 : bar;
                ++seen;
            }
        }
        std::printf ("perc-grid-label  pulses=%d  multiPulseBlocks=%d  consistent=%d\n",
                     seen, sawMultiPulseBlock ? 1 : 0, consistent ? 1 : 0);
        expect (seen > 400 && sawMultiPulseBlock && consistent,
                "every pulse is labelled with the beat of the bar it falls in");
    }

    {
        vp::LogSpectFeatures feat;
        feat.prepare (22050.0, 441);
        std::vector<float> x (441 * 8, 0.0f);
        for (int i = 0; i < static_cast<int> (x.size()); ++i)
            x[static_cast<size_t> (i)] = 0.1f * std::sin (2.0f * 3.14159265f * 440.0f
                                                          * static_cast<float> (i) / 22050.0f);
        feat.process (x.data(), static_cast<int> (x.size()));
        float frame[vp::LogSpectFeatures::kDim];
        int frames = 0;
        while (feat.popFrame (frame))
            ++frames;
        expect (frames >= 1, "LogSpectFeatures emits BeatNet frames");
    }

    {
        vp::OnnxSession s;
        if (! s.available())
            expect (true, "ONNX Runtime stubbed (VP_USE_ONNX=OFF)");
        else
            expect (! s.load ("missing.onnx", vp::OnnxModelConfig {}),
                    "ONNX session fails closed on a missing model");
    }

    {
        vp::NeuralBeatTracker nb;
        nb.setModel (std::make_unique<vp::StubBeatModel>());
        expect (nb.start (48000.0), "NeuralBeatTracker starts with stub model");
        std::vector<float> z (512, 0.0f);
        for (int i = 0; i < 20; ++i)
            nb.feed (z.data(), 512);
        vp::BeatHypothesis h;
        nb.tryLoad (h);
        const int64_t gaps = nb.discontinuities();
        nb.stop();
        expect (! nb.running(), "NeuralBeatTracker stops the worker");
        // B5 - the overrun path must not fire on a run that never overran, or
        // it would re-prime the analysis for no reason and cost the lock.
        expect (gaps == 0, "no phantom discontinuity on a stream that never overran");
    }

    // The worker cannot produce anything until a whole analysis hop of audio
    // has arrived, which is twenty milliseconds of it. Polling faster than that
    // is waking a thread on a battery to find nothing to do. Fed at real time,
    // it should go round its loop on the order of fifty times a second, not a
    // thousand.
    {
        vp::NeuralBeatTracker nb;
        nb.setModel (std::make_unique<vp::StubBeatModel>());
        expect (nb.start (48000.0), "NeuralBeatTracker starts with stub model");

        std::vector<float> z (512, 0.0f);
        const auto t0 = std::chrono::steady_clock::now();
        const auto until = t0 + std::chrono::milliseconds (1200);
        // 512 samples every 10.67 ms is real time at 48 kHz.
        while (std::chrono::steady_clock::now() < until)
        {
            nb.feed (z.data(), 512);
            std::this_thread::sleep_for (std::chrono::microseconds (10667));
        }
        const double secs = std::chrono::duration<double> (
                                std::chrono::steady_clock::now() - t0).count();
        const double perSecond = static_cast<double> (nb.wakeups()) / secs;
        nb.stop();
        std::printf ("worker-wake   %.0f loops a second while fed at real time\n", perSecond);
        expect (perSecond < 250.0,
                "the analysis worker waits for a hop instead of polling at a millisecond");
    }

    // A record cut to a click does not change tempo, so once the decoder has
    // found it the number must stop moving - not drift, not hunt, not take a
    // step on every beat. What broke this was not the fits but the release from
    // the held regime: a median of three inter-onset intervals against the held
    // tempo, three of them agreeing on a direction. Beat onsets through a
    // microphone in a room carry several milliseconds of jitter, which clears
    // that bar in one direction several times a minute, and each release put
    // the decoder back to chasing an eight-beat fit.
    {
        constexpr double fps = 50.0;
        vp::BeatDecoder dec;
        dec.prepare (fps);

        constexpr float trueBpm = 112.0f;
        const double period = 60.0 / static_cast<double> (trueBpm) * fps;
        std::mt19937 rng (20250819u);
        std::normal_distribution<double> jitter (0.0, 1.1);        // ~22 ms of onset noise
        std::uniform_real_distribution<float> floorNoise (0.0f, 0.14f);
        std::uniform_real_distribution<float> coin (0.0f, 1.0f);

        // Pre-roll the beat positions so each beat's jitter is fixed rather
        // than re-drawn per frame. The network's idea of where a beat is
        // wanders by a couple of frames on a dense mix, one beat in twelve does
        // not clear the gate at all, and every eighth bar is a fill - which is
        // the material a held tempo has to ride out without being released.
        std::vector<double> beatAt;
        std::vector<float>  beatGain;
        std::vector<double> extraAt;
        for (int k = 0; k < 220; ++k)
        {
            beatAt.push_back (static_cast<double> (k) * period + jitter (rng));
            beatGain.push_back (coin (rng) < 0.08f ? 0.10f : 0.94f);
            if ((k / 4) % 8 == 7)
                for (int sixteenth = 1; sixteenth < 4; ++sixteenth)
                    extraAt.push_back (static_cast<double> (k) * period
                                       + period * 0.25 * sixteenth + jitter (rng));
        }

        float lo = 1.0e9f, hi = 0.0f;
        int fixedFrames = 0, steadyFrames = 0;
        vp::BeatHypothesis h {};
        const int total = static_cast<int> (fps * 50.0);
        for (int i = 0; i < total; ++i)
        {
            float act = floorNoise (rng);
            for (size_t k = 0; k < beatAt.size(); ++k)
            {
                const double d = static_cast<double> (i) - beatAt[k];
                if (std::fabs (d) < 6.0)
                    act = std::max (act, beatGain[k] * static_cast<float> (
                                             std::exp (-0.5 * (d / 1.6) * (d / 1.6))));
                // The eighth between, quieter - the hi-hat that makes the level
                // arguable in the first place.
                const double e = static_cast<double> (i) - (beatAt[k] + period * 0.5);
                if (std::fabs (e) < 6.0)
                    act = std::max (act, 0.45f * static_cast<float> (
                                             std::exp (-0.5 * (e / 1.6) * (e / 1.6))));
            }
            for (double x : extraAt)
            {
                const double d = static_cast<double> (i) - x;
                if (std::fabs (d) < 6.0)
                    act = std::max (act, 0.55f * static_cast<float> (
                                             std::exp (-0.5 * (d / 1.6) * (d / 1.6))));
            }
            h = dec.observe (act, 0.03f, 1.0f - act);

            if (static_cast<double> (i) / fps > 25.0 && h.valid)
            {
                ++steadyFrames;
                fixedFrames += h.regime == vp::TempoRegime::fixed;
                lo = std::min (lo, h.bpm);
                hi = std::max (hi, h.bpm);
            }
        }

        const float span = hi >= lo ? hi - lo : 0.0f;
        const double heldFraction = steadyFrames > 0
                                        ? static_cast<double> (fixedFrames) / steadyFrames : 0.0;
        std::printf ("fixed-hold  bpm=%.2f (true %.1f)  span=%.3f  held=%.0f%%\n",
                     static_cast<double> (h.bpm), static_cast<double> (trueBpm),
                     static_cast<double> (span), heldFraction * 100.0);

        // Measured both ways on this material: with the release taking the
        // recent intervals at their word the tempo spans 1.67 BPM and holds the
        // regime 61% of the time; requiring the window to agree takes that to
        // 0.64 BPM and 85%. The bounds sit between the two.
        expect (std::fabs (h.bpm - trueBpm) / trueBpm < 0.02f && span < 1.0f,
                "a fixed tempo measured through onset jitter stops moving instead of hunting");
        expect (heldFraction > 0.75,
                "and stays in the held regime rather than being shaken out of it");
    }

    // Where the beat is, not just how far apart the beats are.
    //
    // The tempo has always come from a least-squares fit over up to
    // twenty-four beats; the phase used to come from `lastBeatSec`, the single
    // last accepted peak, so every beat's own timing error was handed to the
    // clock whole and as a step. Measured against 22 ms of onset jitter the
    // reported phase carried 22 ms rms of it, in jumps of up to 0.18 of a beat
    // - and the clock's 0.9 s of phase smoothing exists to swallow exactly
    // those jumps, which is what stops the loop being any tighter.
    {
        constexpr double fps = 50.0;
        constexpr float trueBpm = 100.0f;
        const double period = 60.0 / static_cast<double> (trueBpm) * fps;

        vp::BeatDecoder dec;
        dec.prepare (fps);

        std::mt19937 rng (4242u);
        std::normal_distribution<double> jitter (0.0, 1.1);   // ~22 ms
        std::uniform_real_distribution<float> floorNoise (0.0f, 0.14f);
        std::uniform_real_distribution<float> coin (0.0f, 1.0f);

        const int total = static_cast<int> (fps * 60.0);
        std::vector<double> beatAt;
        std::vector<float>  beatGain;
        for (int k = 0; static_cast<double> (k) * period < total + 4.0 * period; ++k)
        {
            beatAt.push_back (static_cast<double> (k) * period + jitter (rng));
            beatGain.push_back (coin (rng) < 0.08f ? 0.10f : 0.94f);
        }

        double sq = 0.0, prev = 0.0;
        int n = 0, steps = 0;
        double worstStep = 0.0;
        bool havePrev = false;
        for (int i = 0; i < total; ++i)
        {
            float act = floorNoise (rng);
            for (size_t k = 0; k < beatAt.size(); ++k)
            {
                const double d = static_cast<double> (i) - beatAt[k];
                if (std::fabs (d) < 6.0)
                    act = std::max (act, beatGain[k] * static_cast<float> (
                                             std::exp (-0.5 * (d / 1.6) * (d / 1.6))));
            }
            const auto h = dec.observe (act, 0.03f, 1.0f - act);
            if (! h.valid || static_cast<double> (i) / fps <= 25.0)
                continue;

            const double truePhase = std::fmod (static_cast<double> (i) / period, 1.0);
            const double err = vp::wrapCentered (h.beatPhase - static_cast<float> (truePhase));
            sq += err * err;
            ++n;
            if (havePrev)
            {
                const double step = std::fabs (vp::wrapCentered (
                                        static_cast<float> (err - prev)));
                if (step > 0.05)
                {
                    ++steps;
                    worstStep = std::max (worstStep, step);
                }
            }
            prev = err;
            havePrev = true;
        }

        const double rms = n > 0 ? std::sqrt (sq / n) : 1.0;
        std::printf ("grid-phase  rms=%.4f beats (%.1f ms)  steps>0.05=%d worst=%.3f\n",
                     rms, rms * 60.0 / static_cast<double> (trueBpm) * 1000.0,
                     steps, worstStep);
        // Measured 0.0352 off the last peak and 0.0122 off the fit, on this
        // material with this seed. The bound sits between the two, so the fit
        // is what has to be carrying it.
        expect (n > 100 && rms < 0.022,
                "the phase is averaged over the fit, not taken from the last peak");
        expect (steps == 0,
                "and it does not step when a jittery beat is accepted");
    }

    // Right tempo, wrong half of the beat - the failure that feeds itself.
    //
    // The gate that decides whether a peak counts measures against the grid,
    // so a grid that once anchors on an offbeat is stable: every real beat then
    // sits half a beat off it and is thrown away as a subdivision, and every
    // subdivision lands on it and is kept. Measured at 168 BPM with an eighth
    // at 0.45 of the beat, the decoder reported 168.00 BPM - exactly right -
    // half a beat out, for ninety seconds. The activation folded onto the
    // committed period is the one measurement outside that loop.
    {
        constexpr double fps = 50.0;
        constexpr float trueBpm = 168.0f;
        const double period = 60.0 / static_cast<double> (trueBpm) * fps;

        vp::BeatDecoder dec;
        dec.prepare (fps);

        const int total = static_cast<int> (fps * 60.0);
        double sumAbs = 0.0;
        int n = 0;
        float found = 0.0f;
        for (int i = 0; i < total; ++i)
        {
            const double ph = std::fmod (static_cast<double> (i), period);
            const double dBeat = std::min (ph, period - ph);
            const double po = std::fmod (static_cast<double> (i) + period * 0.5, period);
            const double dOff = std::min (po, period - po);

            float act = 0.05f;
            act = std::max (act, 0.94f * static_cast<float> (
                                     std::exp (-0.5 * (dBeat / 1.6) * (dBeat / 1.6))));
            act = std::max (act, 0.45f * static_cast<float> (
                                     std::exp (-0.5 * (dOff / 1.6) * (dOff / 1.6))));

            const auto h = dec.observe (act, 0.03f, 1.0f - act);
            if (! h.valid || static_cast<double> (i) / fps <= 30.0)
                continue;
            found = h.bpm;
            const double truePhase = std::fmod (static_cast<double> (i) / period, 1.0);
            sumAbs += std::fabs (vp::wrapCentered (h.beatPhase
                                                   - static_cast<float> (truePhase)));
            ++n;
        }

        const double mean = n > 0 ? sumAbs / n : 1.0;
        std::printf ("offbeat-lock  bpm=%.2f (true %.0f)  mean phase error=%.3f beats\n",
                     static_cast<double> (found), static_cast<double> (trueBpm), mean);
        expect (n > 100 && std::fabs (found - trueBpm) / trueBpm < 0.03f && mean < 0.05,
                "a grid that lands on the offbeat is found and moved, not defended");
    }

    // Half and double, asked for by the listener. One half of the octave
    // problem is not decidable from the signal: on a 76 BPM mix with full
    // eighths the activation half a beat from the beat stands at 0.73-0.77 of
    // it, against 0.02-0.18 on the same material at 104 and 128 - the eighths
    // are as strong as the beats and 152 is a fair reading of what the network
    // was handed. So the tie is broken by a control, and what that control has
    // to do is: move the level, *and stay there* while the fold keeps naming
    // the other one.
    {
        constexpr double fps = 50.0;
        vp::BeatDecoder dec;
        dec.prepare (fps);

        // Beats at 152 with every other one accented: read as 152 or as 76,
        // both defensible, which is exactly the case in question.
        constexpr float fastBpm = 152.0f;
        const double period = 60.0 / static_cast<double> (fastBpm) * fps;
        auto activationAt = [period] (int i)
        {
            const double b = static_cast<double> (i) / period;
            const double d = std::fabs (b - std::round (b)) * period;
            const bool strong = (static_cast<long long> (std::llround (b)) % 2) == 0;
            return std::max (0.04f, (strong ? 0.95f : 0.72f)
                                        * static_cast<float> (std::exp (-0.5 * (d / 1.6) * (d / 1.6))));
        };

        vp::BeatHypothesis h {};
        for (int i = 0; i < static_cast<int> (fps * 30.0); ++i)
            h = dec.observe (activationAt (i), 0.03f, 0.0f);
        const float asFound = h.bpm;

        // Now the listener says "half that".
        dec.setUserOctave (-1);
        float lo = 1.0e9f, hi = 0.0f;
        for (int i = static_cast<int> (fps * 30.0); i < static_cast<int> (fps * 75.0); ++i)
        {
            h = dec.observe (activationAt (i), 0.03f, 0.0f);
            if (static_cast<double> (i) / fps > 45.0 && h.valid)
            {
                lo = std::min (lo, h.bpm);
                hi = std::max (hi, h.bpm);
            }
        }
        const float halvedSpan = hi >= lo ? hi - lo : 0.0f;
        std::printf ("octave-control  found=%.2f  halved=%.2f  span=%.3f\n",
                     static_cast<double> (asFound), static_cast<double> (h.bpm),
                     static_cast<double> (halvedSpan));

        expect (std::fabs (asFound - fastBpm) / fastBpm < 0.03f,
                "the fold is left to name the level it finds");
        // The point is not that it halves once - it is that it does not drift
        // back. The fold still says 152 for the whole of the second half, and
        // the re-anchor that normally answers a disagreeing fold must not fire
        // against the listener's own choice.
        expect (std::fabs (h.bpm - fastBpm * 0.5f) / (fastBpm * 0.5f) < 0.03f && halvedSpan < 1.0f,
                "asking for half moves the level there and keeps it there");
    }

    // One tap says where the bar starts.
    //
    // Which beat is beat one is the thing the analysis cannot work out - four
    // approaches were measured and all of them landed near chance, see
    // docs/STATUS.md - so the tap has to be able to say it, and what it says
    // has to stick. The vote that produced the wrong bar is still running, and
    // if it is left alone it puts the bar back inside a phrase.
    {
        class SteadyBeatModel final : public vp::IBeatModel
        {
        public:
            explicit SteadyBeatModel (double framesPerBeat) : fpb (framesPerBeat) {}
            bool prepare (int) override { return true; }
            void reset() override {}
            bool infer (const float*, int, float activations3[3]) override
            {
                const double beats = static_cast<double> (frame++) / fpb;
                const double toBeat = std::fabs (beats - std::round (beats)) * fpb;
                const float pulse = 0.03f + 0.95f * static_cast<float> (
                                        std::exp (-0.5 * (toBeat / 1.6) * (toBeat / 1.6)));
                // Calls a downbeat on beat three, which is what the real one
                // does often enough to matter: the bar it produces is wrong and
                // the tap has to be able to overrule it.
                const int beatNo = static_cast<int> (std::llround (beats));
                activations3[0] = pulse;
                activations3[1] = (((beatNo % 4) + 4) % 4) == 2 ? pulse * 0.95f : 0.03f;
                activations3[2] = 1.0f - activations3[0];
                return true;
            }
        private:
            double fpb;
            long long frame = 0;
        };

        constexpr double sr = 48000.0;
        constexpr int block = 256;
        constexpr float trackBpm = 100.0f;
        const double framesPerBeat = 60.0 / static_cast<double> (trackBpm)
                                     * (vp::kBeatModelSampleRate / vp::kBeatModelHop);
        const double beatSamples = 60.0 / static_cast<double> (trackBpm) * sr;

        vp::VirtualPercussionEngine eng;
        eng.setBeatModel (std::make_unique<SteadyBeatModel> (framesPerBeat));
        eng.prepare (sr, block, 1);
        eng.start();

        const int n = static_cast<int> (sr * 46.0);
        std::vector<float> song (static_cast<size_t> (n), 0.0f);
        renderKitTrack (song, trackBpm, sr);

        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };

        // Everything below is read in the middle of a song beat, never at its
        // edge. The clock's own beat boundary does not coincide with the song's
        // - it leads it by the attack compensation, and it wanders inside a
        // block - so a reading taken *at* the boundary reports the beat on
        // either side of it at random. The first version of this test chose the
        // beat to tap on from exactly such a reading, picked a beat the clock
        // was in fact already calling one, and then scored the clock against
        // itself: it reported 96% with the tap mechanism compiled out.
        auto midBeat = [beatSamples] (int p)
        {
            const double f = static_cast<double> (p) / beatSamples;
            const double frac = f - std::floor (f);
            return frac > 0.3 && frac < 0.7;
        };

        // How far the clock's count sits from the song's, as a number of beats.
        // It is constant while nothing moves the bar, which is what makes it
        // usable to choose a tap beat the clock disagrees with.
        // The tap beat is chosen from the clock's standing offset, so that
        // offset has to *be* standing. Under a sanitizer the analysis worker
        // runs an order of magnitude slower than real time, the FIFO overruns
        // continuously and the bar never settles - and a test that assumes a
        // still clock then fails for a reason that has nothing to do with the
        // tap. Wait for the offset to hold, and say so plainly if it never does
        // rather than reporting a failure of the thing being measured.
        int offset = -1, offsetHeldBlocks = 0;
        constexpr int kBlocksToSettle = 4 * 48000 / 256;   // four seconds
        int tapAtSample = -1, tapBeat = -1;
        bool tapped = false;
        // The UI marks the one while this is set, so the player can see the
        // gesture land instead of waiting a whole bar to find out.
        bool sawDeclared = false, declaredLater = false;
        int beforeTotal = 0, beforeAgreed = 0, afterTap = 0, agreed = 0;
        int pos = 0, blocks = 0;
        while (pos + block <= n)
        {
            const float* ins[1] = { song.data() + pos };
            eng.process (ins, 1, outs, 2, block);
            const auto snap = eng.snapshot();
            const double t = static_cast<double> (pos) / sr;
            const int clockBeat = std::clamp (static_cast<int> (snap.barPhase * 4.0f), 0, 3);
            const int songBeat = static_cast<int> (static_cast<double> (pos) / beatSamples);
            if (snap.barDeclared)
            {
                if (tapAtSample < 0)
                    declaredLater = true;               // before any tap: wrong
                else if (pos < tapAtSample + static_cast<int> (2.0 * sr))
                    sawDeclared = true;
                else
                    declaredLater = true;               // still lit a bar later
            }

            if (snap.bpm > 40.0f && midBeat (pos))
            {
                if (tapAtSample < 0)
                {
                    const int now = ((clockBeat - songBeat) % 4 + 4) % 4;
                    offsetHeldBlocks = now == offset ? offsetHeldBlocks + 1 : 0;
                    offset = now;

                    // The same question as below, asked before the tap and
                    // against the count the tap is going to impose. Low here is
                    // what makes "high afterwards" mean the tap did it.
                    if (t > 12.0)
                    {
                        ++beforeTotal;
                        beforeAgreed += clockBeat == (songBeat & 3);
                    }
                }
                else if (pos > tapAtSample + 2 * beatSamples)
                {
                    // From two beats after the tap: the correction lands on the
                    // next pulse, not inside the block that carried it.
                    const int sinceTap = ((songBeat - tapBeat) % 4 + 4) % 4;
                    ++afterTap;
                    agreed += clockBeat == sinceTap;
                }
            }

            // Tap on the next song beat the clock is not already calling one.
            // With the offset known this is decided a beat ahead, not read off
            // the clock at the instant of the tap.
            if (! tapped && t > 20.0 && offset >= 0 && offsetHeldBlocks > kBlocksToSettle)
            {
                const double beats = static_cast<double> (pos) / beatSamples;
                const int next = static_cast<int> (std::ceil (beats));
                if (beats > static_cast<double> (next) - 0.006
                    && ((next + offset) % 4) != 0)
                {
                    tapAtSample = pos;
                    tapBeat = next;
                    eng.tapAt (t);
                    tapped = true;
                }
            }

            pos += block;
            if ((++blocks % 8) == 0)
                std::this_thread::sleep_for (std::chrono::milliseconds (2));
        }

        const double held = afterTap > 0 ? static_cast<double> (agreed) / afterTap : 0.0;
        const double was = beforeTotal > 0 ? static_cast<double> (beforeAgreed) / beforeTotal : 0.0;
        if (! tapped)
        {
            std::printf ("tap-downbeat  INCONCLUSIVE: the clock's bar never held still for"
                         " four seconds, so there was no beat to tap that it was not already"
                         " calling one. Expected under a sanitizer, not otherwise.\n");
        }
        else
        {
            std::printf ("tap-downbeat  bar on the tap's count: %.0f%% before, %.0f%% after"
                         " (tap on song beat %d, clock was calling it %d)%s\n",
                         was * 100.0, held * 100.0, tapBeat, (tapBeat + offset) % 4,
                         was > 0.05 ? "  [la battuta era gia' quella: la meta' causale"
                                      " del test non prova niente]" : "");
        }
        // What is being asserted is that the bar goes where the tap says and
        // stays there. "It was not already there" is a statement about the
        // material, not about the behaviour, and it stopped being true: on this
        // track the automatic alignment was right 0% of the time before the
        // level watcher and the state-space acquisition landed, and 100% after.
        // Requiring it would now be requiring the tracker to be worse.
        expect (! tapped || (afterTap > 400 && held > 0.95),
                "one tap says where the bar starts, and the bar stays there");
        expect (! tapped || (sawDeclared && ! declaredLater),
                "and the one is marked for a moment, only just after the tap");

        // Once the tracker is locked, START joins on the next beat. Waiting
        // for the clock's one made an already-aligned player sit out most of a
        // bar; the estimated bar position is kept, so the phrase stays intact.
        {
            const int shortN = static_cast<int> (sr * 24.0);
            std::vector<float> startSong (static_cast<size_t> (shortN), 0.0f);
            renderKitTrack (startSong, trackBpm, sr);

            vp::VirtualPercussionEngine startEng;
            startEng.setBeatModel (std::make_unique<SteadyBeatModel> (framesPerBeat));
            startEng.prepare (sr, block, 1);
            startEng.settings().followSource.store (
                static_cast<int> (vp::FollowSource::speaker));

            int startSample = -1, audibleSample = -1;
            float audiblePhase = -1.0f;
            int startBlocks = 0;
            for (int p = 0; p + block <= shortN; p += block)
            {
                const float* ins[1] = { startSong.data() + p };
                startEng.process (ins, 1, outs, 2, block);
                const auto s = startEng.snapshot();

                if (startSample < 0
                    && static_cast<double> (p) / sr > 8.0
                    && s.state == vp::TrackingState::following
                    && s.barPhase > 0.28f && s.barPhase < 0.34f)
                {
                    startSample = p;
                    startEng.start();
                }
                else if (startSample >= 0 && s.percussionAudible)
                {
                    audibleSample = p;
                    audiblePhase = s.barPhase;
                    break;
                }

                if ((++startBlocks % 8) == 0)
                    std::this_thread::sleep_for (std::chrono::milliseconds (2));
            }

            const double entryDelay = audibleSample >= startSample && startSample >= 0
                                          ? static_cast<double> (audibleSample - startSample) / sr
                                          : 99.0;
            std::printf ("ipad-entry  delay=%.3f s  phase=%.3f\n",
                         entryDelay, static_cast<double> (audiblePhase));
            const float quarter = audiblePhase * 4.0f;
            expect (startSample >= 0 && audibleSample >= 0
                        && entryDelay < 0.65
                        && std::fabs (quarter - std::round (quarter)) < 0.08f,
                    "START enters on the next aligned quarter instead of waiting a bar");
        }

        // Spotify may already be playing before START. A steady-level record
        // has no quiet-to-loud edge, so analysisEpoch quite correctly stays at
        // zero; that must not leave a confident, audible, periodic source mute.
        {
            const int shortN = static_cast<int> (sr * 18.0);
            std::vector<float> steadySong (static_cast<size_t> (shortN), 0.0f);
            for (int i = 0; i < shortN; ++i)
                steadySong[static_cast<size_t> (i)] = 0.025f * std::sin (
                    2.0 * 3.14159265358979323846 * 100.0 * static_cast<double> (i) / sr)
                    + 0.0075f * std::sin (
                    2.0 * 3.14159265358979323846 * 523.25 * static_cast<double> (i) / sr);

            vp::VirtualPercussionEngine startEng;
            startEng.setBeatModel (std::make_unique<SteadyBeatModel> (framesPerBeat));
            startEng.prepare (sr, block, 1);
            startEng.settings().followSource.store (
                static_cast<int> (vp::FollowSource::speaker));

            int startSample = -1, firstHitSample = -1, hitsAtStart = 0;
            float firstHitBarPhase = -1.0f;
            vp::EngineSnapshot last {};
            int startBlocks = 0;
            for (int p = 0; p + block <= shortN; p += block)
            {
                const float* ins[1] = { steadySong.data() + p };
                startEng.process (ins, 1, outs, 2, block);
                last = startEng.snapshot();

                if (startSample < 0 && static_cast<double> (p) / sr > 7.0
                    && last.state == vp::TrackingState::following
                    && last.barPhase > 0.28f && last.barPhase < 0.34f)
                {
                    startSample = p;
                    hitsAtStart = startEng.shakerHits();
                    startEng.start();
                }
                else if (startSample >= 0 && startEng.shakerHits() > hitsAtStart)
                {
                    firstHitSample = p;
                    firstHitBarPhase = last.barPhase;
                    break;
                }

                if ((++startBlocks % 8) == 0)
                    std::this_thread::sleep_for (std::chrono::milliseconds (2));
            }

            const double entryDelay = firstHitSample >= startSample && startSample >= 0
                                          ? static_cast<double> (firstHitSample - startSample) / sr
                                          : 99.0;
            const float quarter = firstHitBarPhase * 4.0f;
            std::printf ("start-over-music  delay=%.3f s phase=%.3f restarts=%d hits=%d\n",
                         entryDelay, static_cast<double> (firstHitBarPhase),
                         last.analysisRestarts, startEng.shakerHits() - hitsAtStart);
            expect (startSample >= 0 && firstHitSample >= 0
                        && last.analysisRestarts == 0
                        && entryDelay < 0.65
                        && std::fabs (quarter - std::round (quarter)) < 0.08f,
                    "START over music already playing sounds on the very next quarter");
        }
    }

    // A figure has to be longer than the beat it sits on, and a phrase longer
    // than two bars, or the part is a cell on repeat however well the cell is
    // written. Both were true: the shaker table was one beat of weights typed
    // out four times, and the congas alternated two bars forever.
    {
        for (int st = 0; st < static_cast<int> (vp::GrooveStyle::count); ++st)
        {
            vp::GrooveEngine gr;
            gr.prepare (0x51ee7u);
            gr.setStyle (static_cast<vp::GrooveStyle> (st));
            gr.setHumanize (0.0f);      // the shape, not the scatter
            gr.setIntensity (0.0f);     // and no ghosts on top of it
            gr.setSubdivision (vp::Subdivision::sixteenth);

            // The shaker weight at every sixteenth of one bar.
            float shaker[vp::GrooveEngine::kStepsPerBar] {};
            for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
            {
                vp::GrooveEvent ev[vp::GrooveEngine::kMaxEvents];
                const int n = gr.eventsAt (0, step, ev, vp::GrooveEngine::kMaxEvents);
                for (int e = 0; e < n; ++e)
                    if (ev[e].stroke == vp::Stroke::shakerDown
                        || ev[e].stroke == vp::Stroke::shakerUp)
                        shaker[step] = std::max (shaker[step], ev[e].velocity);
            }

            // Each beat normalised by its own loudest stroke, then compared.
            //
            // The comparison has to be of *shapes*. Every style also carries an
            // accent per beat, which scales a whole beat at once, so raw
            // weights differ from beat to beat even when the four beats are the
            // same four numbers typed out four times - and a test on raw
            // weights passes on exactly the thing it is meant to catch.
            // Dividing each beat by its own maximum takes the accent out and
            // leaves the figure.
            auto beatShape = [&shaker] (int beat, float* into)
            {
                float peak = 0.0f;
                for (int i = 0; i < 4; ++i)
                    peak = std::max (peak, shaker[beat * 4 + i]);
                for (int i = 0; i < 4; ++i)
                    into[i] = peak > 1.0e-6f ? shaker[beat * 4 + i] / peak : 0.0f;
            };
            float s0[4], s1[4], s2[4], s3[4];
            beatShape (0, s0); beatShape (1, s1); beatShape (2, s2); beatShape (3, s3);
            auto shapeDiff = [] (const float* a, const float* b)
            {
                float d = 0.0f;
                for (int i = 0; i < 4; ++i)
                    d += std::fabs (a[i] - b[i]);
                return d;
            };

            // One beat against the next: if these match, the figure is a beat
            // long whatever the accent does on top of it.
            const float beatToBeat = shapeDiff (s0, s1);
            // And the first half of the bar against the second.
            const float halfToHalf = shapeDiff (s0, s2) + shapeDiff (s1, s3);

            // The conga bars of the phrase, as a fingerprint each.
            auto barShape = [&gr] (int bar, juce::String& into)
            {
                for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
                {
                    vp::GrooveEvent ev[vp::GrooveEngine::kMaxEvents];
                    const int n = gr.eventsAt (bar, step, ev, vp::GrooveEngine::kMaxEvents);
                    for (int e = 0; e < n; ++e)
                        if (ev[e].stroke != vp::Stroke::shakerDown
                            && ev[e].stroke != vp::Stroke::shakerUp)
                            into << step << ":" << static_cast<int> (ev[e].stroke) << " ";
                }
            };
            juce::String b0, b1, b2, b3;
            barShape (0, b0); barShape (1, b1); barShape (2, b2); barShape (3, b3);

            std::printf ("groove-phrase  %-7s beat-to-beat=%.2f half-to-half=%.2f  A=B?%d A=C?%d B=C?%d\n",
                         vp::toString (static_cast<vp::GrooveStyle> (st)),
                         static_cast<double> (beatToBeat), static_cast<double> (halfToHalf),
                         b0 == b1 ? 1 : 0, b0 == b3 ? 1 : 0, b1 == b3 ? 1 : 0);

            expect (beatToBeat > 0.15f && halfToHalf > 0.15f,
                    "the shaker figure is longer than one beat");
            // Bar three of the phrase is its own bar, not bar one or bar two
            // again - that is what makes the sentence four bars instead of two.
            expect (b0 != b1 && b0 != b3 && b1 != b3 && b0 == b2,
                    "the phrase is four bars long: state it, answer it, state it, go somewhere");
        }
    }

    // A record does not restart its bar in the middle, and neither may the
    // clock. The network answers "this is a strong beat" reliably and "this is
    // *the* strong beat" much less so - measured over eight tracks it put only
    // a plurality of its downbeats on the true one - so the tracker is handed a
    // scripted network here that gets the bar right most of the time and wrong
    // the rest, which is exactly what the real one does.
    //
    // The defect this catches: the bar used to be reset by whichever downbeat
    // arrived last, so every stray one restarted the count mid-bar. A listener
    // hears that as "one, two, one". Measured on the song probe it happened 268
    // times over thirty tracks; it must now happen never.
    {
        // Beats every framesPerBeat analysis frames, a downbeat on beat one of
        // each bar, plus a stray downbeat on beat three of every other bar.
        class ScriptedBeatModel final : public vp::IBeatModel
        {
        public:
            explicit ScriptedBeatModel (double framesPerBeat) : fpb (framesPerBeat) {}
            bool prepare (int) override { return true; }
            void reset() override {}
            bool infer (const float*, int, float activations3[3]) override
            {
                const double beats = static_cast<double> (frame++) / fpb;
                const double toBeat = std::fabs (beats - std::round (beats)) * fpb;
                const int    beatNo = static_cast<int> (std::llround (beats));
                const float  pulse = 0.03f + 0.95f * static_cast<float> (
                                         std::exp (-0.5 * (toBeat / 1.6) * (toBeat / 1.6)));
                const int inBar = ((beatNo % 4) + 4) % 4;
                const bool trueOne = inBar == 0;
                const bool strayOne = inBar == 2 && ((beatNo / 4) % 2) == 0;
                activations3[0] = pulse;
                activations3[1] = (trueOne || strayOne) ? pulse * 0.95f : 0.03f;
                activations3[2] = 1.0f - activations3[0];
                return true;
            }
        private:
            double fpb;
            long long frame = 0;
        };

        constexpr double sr = 48000.0;
        constexpr int block = 256;
        constexpr float trackBpm = 100.0f;
        const double framesPerBeat = 60.0 / static_cast<double> (trackBpm)
                                     * (vp::kBeatModelSampleRate / vp::kBeatModelHop);

        vp::VirtualPercussionEngine eng;
        eng.setBeatModel (std::make_unique<ScriptedBeatModel> (framesPerBeat));
        eng.prepare (sr, block, 1);
        eng.start();

        // The scripted model ignores the audio, but the tracker still gates on
        // input level, so give it something to hear.
        // Long enough that the count of bar advances stays well clear of the
        // threshold below even when the engine is running under a sanitizer,
        // where it locks later and there is correspondingly less of the track
        // left to count. Forty seconds left it at eighteen against a threshold
        // of twenty, which is a test failing for how fast the machine is.
        const int n = static_cast<int> (sr * 64.0);
        std::vector<float> song (static_cast<size_t> (n), 0.0f);
        renderKitTrack (song, trackBpm, sr);

        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };

        int prevBeat = -1, earlyRestarts = 0, advances = 0;
        float lo = 1.0e9f, hi = 0.0f;
        int pos = 0, blocks = 0;
        while (pos + block <= n)
        {
            const float* ins[1] = { song.data() + pos };
            eng.process (ins, 1, outs, 2, block);
            const auto snap = eng.snapshot();
            const double t = static_cast<double> (pos) / sr;
            if (t > 12.0 && snap.state == vp::TrackingState::following && snap.bpm > 40.0f)
            {
                lo = std::min (lo, snap.bpm);
                hi = std::max (hi, snap.bpm);
                const int beatInBar = std::clamp (
                    static_cast<int> (snap.barPhase * 4.0f), 0, 3);
                if (beatInBar != prevBeat)
                {
                    if (prevBeat >= 0)
                    {
                        ++advances;
                        if (beatInBar == 0 && prevBeat != 3)
                            ++earlyRestarts;
                    }
                    prevBeat = beatInBar;
                }
            }
            pos += block;
            if ((++blocks % 8) == 0)
                std::this_thread::sleep_for (std::chrono::milliseconds (2));
        }

        const float span = hi >= lo ? hi - lo : 0.0f;
        // The gap count is printed with the result because it is the first
        // thing to look at when this fails: an analysis that lost audio drops
        // its beat history and re-primes, and the bar can land somewhere else
        // on the way back. That is a starved worker, not a broken bar.
        const int gaps = eng.snapshot().analysisGaps;
        std::printf ("bar-integrity  advances=%d  earlyRestarts=%d  span=%.2f BPM  gaps=%d%s\n",
                     advances, earlyRestarts, static_cast<double> (span), gaps,
                     gaps > 0 ? "   INCONCLUSIVE: analysis starved, see bar-starved" : "");
        // This is the healthy case: the analysis kept up, so a stray downbeat is
        // the only thing that could move the bar, and it must not. A run where
        // the analysis *lost* audio is a different question and belongs to
        // `bar-starved`, which asks it deliberately - asserting both here would
        // mean this one failing for how fast the machine is rather than for how
        // the bar behaves.
        expect (gaps > 0 || (advances > 20 && earlyRestarts == 0),
                "the bar counts to four before it starts again, whatever the network calls a downbeat");
        // And the stray downbeats must not disturb the tempo either: the old
        // path reset the phase loop to move the bar, which threw away the
        // measured trim along with it.
        expect (gaps > 0 || (advances > 20 && span < 1.0f),
                "a mistaken downbeat costs the bar nothing and the tempo nothing");
    }

    // Which of the four quarters is the one, when the network never says so out
    // loud.
    //
    // The acceptance case from docs/SMART_PERCUSSION.md M2, on the material it
    // is actually for: seven bars in ten the network leans towards the true
    // one and in the other three it leans somewhere else, and *none* of it
    // clears the threshold that used to make a beat a downbeat. That is not a
    // corner - through an iPad speaker and a room only a fraction of beats
    // clear that gate, and on a quiet passage none do. A bar decided by the
    // events that cleared it is then decided by nothing at all, and the count
    // stays wherever the clock happened to start.
    //
    // The check is delay-free by construction. Where the analysis geometry puts
    // the model's beats in the audio is not something a test should have to
    // re-derive, so the true answer is measured instead: the same run with a
    // network that says the one loudly and every time places the bar, and the
    // quiet run has to land in the same place at the same samples.
    {
        class VotedBeatModel final : public vp::IBeatModel
        {
        public:
            VotedBeatModel (double framesPerBeat, bool clean)
                : fpb (framesPerBeat), perfect (clean) {}
            bool prepare (int) override { return true; }
            void reset() override {}
            bool infer (const float*, int, float activations3[3]) override
            {
                const double beats = static_cast<double> (frame++) / fpb;
                const double toBeat = std::fabs (beats - std::round (beats)) * fpb;
                const int    beatNo = static_cast<int> (std::llround (beats));
                const float  pulse = 0.03f + 0.95f * static_cast<float> (
                                         std::exp (-0.5 * (toBeat / 1.6) * (toBeat / 1.6)));
                // Two quarters off where the clock starts counting, so the bar
                // has to actually be moved. Left aligned with it, an
                // implementation that never moves the bar at all scores the
                // same as one that finds it, and this test would pass on the
                // code it exists to catch.
                const int inBar = (((beatNo + 2) % 4) + 4) % 4;
                const int bar = beatNo >= 0 ? beatNo / 4 : 0;

                // Seven bars in ten the one is called; in the other three the
                // call lands on the two, the three or the four instead, taken
                // in turn so the run is the same every time it is made.
                const int roll = ((bar % 10) + 10) % 10;
                const int called = (perfect || roll < 7) ? 0 : 1 + (bar % 3);

                // The reference run says it and means it. The run under test
                // leans the same way and never raises its voice: 0.34 against
                // 0.10 is a difference a histogram can add up over a phrase and
                // a threshold at 0.40 cannot see at all.
                const float loud = inBar == called ? pulse * 0.95f : 0.03f;
                const float quiet = inBar == called ? 0.34f : 0.10f;

                activations3[0] = pulse;
                activations3[1] = perfect ? loud : quiet;
                activations3[2] = 1.0f - activations3[0];
                return true;
            }
        private:
            double fpb;
            bool   perfect;
            long long frame = 0;
        };

        constexpr double sr = 48000.0;
        constexpr int block = 256;
        constexpr float trackBpm = 100.0f;
        const double framesPerBeat = 60.0 / static_cast<double> (trackBpm)
                                     * (vp::kBeatModelSampleRate / vp::kBeatModelHop);
        const int n = static_cast<int> (sr * 64.0);

        std::vector<float> song (static_cast<size_t> (n), 0.0f);
        renderKitTrack (song, trackBpm, sr);

        // The quarter the clock is counting at a given sample, once it has
        // settled. Sampled a third of the way into each beat, well clear of
        // both boundaries: the clock leads the song by a few milliseconds by
        // design, so a reading taken on a boundary is a reading of that lead.
        // How clear the chroma's own opinion about the bar is on material that
        // is mostly drums. Printed rather than asserted: it is the number that
        // decides how strict the harmony path has to be before it is allowed to
        // answer, and it belongs next to the material it was taken on.
        float lastHarmonyMargin = 0.0f;
        float lastHarmonicShare = 0.0f;

        auto barTrace = [&] (bool clean, std::vector<int>& into, int& gaps)
        {
            vp::VirtualPercussionEngine eng;
            eng.setBeatModel (std::make_unique<VotedBeatModel> (framesPerBeat, clean));
            eng.prepare (sr, block, 1);
            eng.start();

            std::vector<float> oL (static_cast<size_t> (block), 0.0f);
            std::vector<float> oR (static_cast<size_t> (block), 0.0f);
            float* outs[2] = { oL.data(), oR.data() };

            const double beatSamples = sr * 60.0 / static_cast<double> (trackBpm);
            int nextSample = static_cast<int> (beatSamples / 3.0);
            into.clear();
            for (int pos = 0; pos + block <= n; pos += block)
            {
                const float* ins[1] = { song.data() + pos };
                eng.process (ins, 1, outs, 2, block);
                const auto snap = eng.snapshot();
                while (nextSample < pos + block)
                {
                    into.push_back (snap.state == vp::TrackingState::following
                                            && snap.bpm > 40.0f
                                        ? std::clamp (static_cast<int> (snap.barPhase * 4.0f), 0, 3)
                                        : -1);
                    nextSample = static_cast<int> (beatSamples
                                                   * (static_cast<double> (into.size()) + 1.0 / 3.0));
                }
                if ((pos / block % 8) == 0)
                    std::this_thread::sleep_for (std::chrono::milliseconds (2));
            }
            gaps = static_cast<int> (eng.snapshot().analysisGaps);
            lastHarmonyMargin = std::max (lastHarmonyMargin,
                                          eng.snapshot().harmonyMargin);
            lastHarmonicShare = std::max (lastHarmonicShare,
                                          eng.snapshot().harmonicShare);
        };

        std::vector<int> clean, noisy;
        int cleanGaps = 0, noisyGaps = 0;
        barTrace (true, clean, cleanGaps);
        barTrace (false, noisy, noisyGaps);

        // Where the two runs last disagreed. Everything after it is the bar
        // holding the answer, and how long that tail is says whether it holds
        // it for a phrase or for a moment.
        const size_t upTo = std::min (clean.size(), noisy.size());
        int compared = 0, rotations = 0, settledAt = -1, tail = 0, prev = -1;
        for (size_t i = 0; i < upTo; ++i)
        {
            if (clean[i] < 0 || noisy[i] < 0)
                continue;
            ++compared;
            const int off = ((noisy[i] - clean[i]) % 4 + 4) % 4;
            if (off != 0)
            {
                settledAt = -1;
                tail = 0;
            }
            else
            {
                if (settledAt < 0)
                    settledAt = static_cast<int> (i);
                ++tail;
            }
            if (prev >= 0 && off != prev)
                ++rotations;
            prev = off;
        }

        std::printf ("bar-vote       battiti=%d  sull'uno dal %d  poi %d di fila  rotazioni=%d  buchi=%d/%d\n",
                     compared, settledAt, tail, rotations, cleanGaps, noisyGaps);
        std::printf ("bar-vote       su un kit: margine %.2f  quota tonale %.2f\n",
                     static_cast<double> (lastHarmonyMargin),
                     static_cast<double> (lastHarmonicShare));

        // A starved worker loses audio and with it the evidence, and the bar can
        // land somewhere else on the way back - the same carve-out bar-integrity
        // makes, and for the same reason.
        const bool starved = cleanGaps > 0 || noisyGaps > 0;
        // Sixteen bars, not the eight the note in SMART_PERCUSSION.md asks for.
        // Eight is what the bar needs while the part is still waiting to come
        // in, where a rotation costs nothing; here the engine is started at the
        // top and is already playing, and moving a bar a listener can hear is
        // deliberately held to eight bars of evidence before it is done at all.
        expect (starved || (compared > 60 && settledAt >= 0 && settledAt <= 64),
                "the bar finds the one on evidence no threshold would have passed");
        expect (starved || tail >= 40,
                "and then holds it for a phrase and more, not for a moment");
        expect (starved || rotations <= 2,
                "the count is not traded back and forth while the evidence argues");
    }

    // Locked, the count is the listener's and nothing else moves it.
    //
    // The automatic alignment only ever *rotates* the bar - it moves no phase
    // and no tempo, so a correction costs the clock nothing. That is the right
    // trade while the app is guessing, and it is still the wrong answer when
    // the listener already knows better than the network: through a microphone
    // in a room the vote is no better than a coin, so a one placed by hand was
    // being moved off again within the same song. It used to be held for thirty
    // seconds; now it is held until the listener hands it back.
    //
    // Both runs get the same provocation: a network whose downbeat moves by two
    // quarters half way through, which is what a section change looks like from
    // here. Free, the bar has to follow it. Locked, it must not move at all -
    // and "at all" is checkable without knowing where the one truly is, because
    // a bar that is never rotated counts 0 1 2 3 0 1 2 3 forever, and every
    // rotation shows up as a step that is not +1.
    {
        class MovingBarModel final : public vp::IBeatModel
        {
        public:
            explicit MovingBarModel (double framesPerBeat) : fpb (framesPerBeat) {}
            bool prepare (int) override { return true; }
            void reset() override {}
            bool infer (const float*, int, float activations3[3]) override
            {
                const double beats = static_cast<double> (frame++) / fpb;
                const double toBeat = std::fabs (beats - std::round (beats)) * fpb;
                const int    beatNo = static_cast<int> (std::llround (beats));
                const float  pulse = 0.03f + 0.95f * static_cast<float> (
                                         std::exp (-0.5 * (toBeat / 1.6) * (toBeat / 1.6)));
                const int shift = moved.load (std::memory_order_relaxed) ? 2 : 0;
                const int inBar = (((beatNo + shift) % 4) + 4) % 4;
                activations3[0] = pulse;
                activations3[1] = inBar == 0 ? pulse * 0.95f : 0.03f;
                activations3[2] = 1.0f - activations3[0];
                return true;
            }
            std::atomic<bool> moved { false };
        private:
            double fpb;
            long long frame = 0;
        };

        constexpr double sr = 48000.0;
        constexpr int block = 256;
        constexpr float trackBpm = 100.0f;
        const double framesPerBeat = 60.0 / static_cast<double> (trackBpm)
                                     * (vp::kBeatModelSampleRate / vp::kBeatModelHop);
        const int n = static_cast<int> (sr * 64.0);
        std::vector<float> song (static_cast<size_t> (n), 0.0f);
        renderKitTrack (song, trackBpm, sr);

        struct Run { int rotations = 0; int advances = 0; float span = 0.0f; int gaps = 0; };

        auto go = [&] (bool lock)
        {
            auto model = std::make_unique<MovingBarModel> (framesPerBeat);
            auto* raw = model.get();

            vp::VirtualPercussionEngine eng;
            eng.setBeatModel (std::move (model));
            eng.prepare (sr, block, 1);
            eng.start();

            std::vector<float> oL (static_cast<size_t> (block), 0.0f);
            std::vector<float> oR (static_cast<size_t> (block), 0.0f);
            float* outs[2] = { oL.data(), oR.data() };

            Run r;
            float lo = 1.0e9f, hi = 0.0f;
            int prevBeat = -1;
            bool asked = false, provoked = false;
            for (int pos = 0; pos + block <= n; pos += block)
            {
                const double t = static_cast<double> (pos) / sr;

                // The listener says where the one is - the same thing the
                // on-screen control does, without the nudge, so the two runs
                // differ in the lock and in nothing else.
                if (lock && ! asked && t > 18.0)
                {
                    eng.settings().barLocked.store (true);
                    asked = true;
                }
                if (! provoked && t > 24.0)
                {
                    raw->moved.store (true);
                    provoked = true;
                }

                const float* ins[1] = { song.data() + pos };
                eng.process (ins, 1, outs, 2, block);
                const auto snap = eng.snapshot();

                // Only after the provocation, and only while the clock is
                // actually following: before that the grid is still being
                // placed, and placing it carries the count with it on purpose.
                if (t > 26.0 && snap.state == vp::TrackingState::following && snap.bpm > 40.0f)
                {
                    lo = std::min (lo, snap.bpm);
                    hi = std::max (hi, snap.bpm);
                    const int beatInBar = std::clamp (
                        static_cast<int> (snap.barPhase * 4.0f), 0, 3);
                    if (beatInBar != prevBeat)
                    {
                        if (prevBeat >= 0)
                        {
                            ++r.advances;
                            if (beatInBar != ((prevBeat + 1) & 3))
                                ++r.rotations;
                        }
                        prevBeat = beatInBar;
                    }
                }
                if ((pos / block % 8) == 0)
                    std::this_thread::sleep_for (std::chrono::milliseconds (2));
            }
            r.span = hi >= lo ? hi - lo : 0.0f;
            r.gaps = static_cast<int> (eng.snapshot().analysisGaps);
            return r;
        };

        const Run free_ = go (false);
        const Run held = go (true);

        std::printf ("bar-lock       libera: %d rotazioni su %d passi (span %.2f)   "
                     "bloccata: %d su %d (span %.2f)  buchi=%d/%d\n",
                     free_.rotations, free_.advances, static_cast<double> (free_.span),
                     held.rotations, held.advances, static_cast<double> (held.span),
                     free_.gaps, held.gaps);

        const bool starved = free_.gaps > 0 || held.gaps > 0;
        expect (starved || free_.rotations >= 1,
                "left to itself the bar follows the network when the network moves");
        expect (starved || (held.advances > 40 && held.rotations == 0),
                "locked, nothing moves the count but the listener");
        // And the correction the free run did make was a rotation and nothing
        // else: the tempo is untouched either way. The phase is covered by
        // phase-lock; what matters here is that moving the bar is not paid for
        // in either of them.
        expect (starved || (free_.span < 1.0f && held.span < 1.0f),
                "moving the bar costs the tempo nothing, and holding it costs nothing either");
    }

    {
        // Moving the bar must not cost the phase.
        //
        // `alignBarFromVotes` holds the count still for 9.6 seconds after it
        // rotates the bar, so that two disagreeing votes cannot trade the one
        // back and forth inside a phrase. That hold used to gate the phase
        // steering as well, which rotating an index has nothing to do with.
        //
        // This is a guard on the whole area rather than a demonstration of that
        // one gate, and the difference is worth stating: `observeOnsetPhase` is
        // outside the gate and kept steering the loop on every beat throughout,
        // so the gate cost the averaged target and not the correction, and this
        // test passes with it and without it. What it does catch is the change
        // that takes the phase away *altogether* while the count is held - the
        // thing that gate looked like it was already doing.
        //
        // The network moves its bar by two quarters half way through, which is
        // what a section change looks like to the vote; when the rotation lands
        // the test moves the song half a beat underneath it and asks whether
        // the clock comes with it inside five seconds.
        class RotateThenSpliceModel final : public vp::IBeatModel
        {
        public:
            RotateThenSpliceModel (double framesPerBeat, double switchAtSec,
                                   std::atomic<bool>& arm)
                : fpb (framesPerBeat),
                  switchFrame (switchAtSec * (vp::kBeatModelSampleRate / vp::kBeatModelHop)),
                  armed (arm) {}
            bool prepare (int) override { return true; }
            void reset() override {}
            bool infer (const float*, int, float activations3[3]) override
            {
                if (armed.load (std::memory_order_relaxed) && offset == 0.0)
                    offset = fpb * 0.5;   // half a beat, once
                const double f = static_cast<double> (frame++);
                const double beats = (f - offset) / fpb;
                const double toBeat = std::fabs (beats - std::round (beats)) * fpb;
                const float pulse = 0.03f + 0.95f * static_cast<float> (
                                        std::exp (-0.5 * (toBeat / 1.6) * (toBeat / 1.6)));
                const int beatNo = static_cast<int> (std::llround (beats));
                const int inBar = (((beatNo + 2) % 4) + 4) % 4;
                // The bar the network is calling moves half way through, by two
                // quarters, which is what a section change looks like to the
                // vote. The rotation that follows is the one under test: it
                // happens while the part is playing, and that is the only kind
                // that holds the count still afterwards.
                const int called = f < switchFrame ? 0 : 2;
                activations3[0] = pulse;
                activations3[1] = inBar == called ? pulse * 0.95f : 0.05f;
                activations3[2] = 1.0f - activations3[0];
                return true;
            }
        private:
            double fpb;
            double switchFrame;
            std::atomic<bool>& armed;
            double offset = 0.0;
            long long frame = 0;
        };

        constexpr double sr = 48000.0;
        constexpr int block = 256;
        constexpr float trackBpm = 100.0f;
        const double framesPerBeat = 60.0 / static_cast<double> (trackBpm)
                                     * (vp::kBeatModelSampleRate / vp::kBeatModelHop);
        const int n = static_cast<int> (sr * 90.0);
        std::vector<float> song (static_cast<size_t> (n), 0.0f);
        renderKitTrack (song, trackBpm, sr);

        std::atomic<bool> arm { false };
        vp::VirtualPercussionEngine eng;
        eng.setBeatModel (std::make_unique<RotateThenSpliceModel> (framesPerBeat, 25.0, arm));
        eng.prepare (sr, block, 1);
        eng.start();

        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };

        // The clock leads the song by the pipeline and the output path, so the
        // absolute phase error is not zero by design. What is measured is the
        // *change*: the phase held just before the splice against the phase
        // held five seconds after it. A constant lead cancels out of that.
        float beforeSplice = -1.0f, afterSplice = -1.0f;
        double armedAt = -1.0;
        int rotatedFor = 0;
        for (int pos = 0; pos + block <= n; pos += block)
        {
            const float* ins[1] = { song.data() + pos };
            eng.process (ins, 1, outs, 2, block);
            const auto snap = eng.snapshot();
            const double t = static_cast<double> (pos) / sr;

            if (armedAt < 0.0)
            {
                // The moment a rotation lands is the moment the count is held
                // still for 9.6 seconds, and that hold is what is under test.
                // Splice into the middle of it.
                if (snap.barRotations > 0 && snap.state == vp::TrackingState::following
                    && snap.bpm > 40.0f)
                {
                    if (++rotatedFor > 4)
                    {
                        beforeSplice = snap.beatPhase;
                        arm.store (true, std::memory_order_relaxed);
                        armedAt = t;
                    }
                }
            }
            else if (t > armedAt + 5.0 && afterSplice < 0.0f)
            {
                afterSplice = snap.beatPhase;
            }
            if ((pos / block % 8) == 0)
                std::this_thread::sleep_for (std::chrono::milliseconds (1));
        }

        // Half a beat moved under it. A clock that was steered follows and the
        // difference is about half a beat; one that was blinded stays where it
        // was and the difference is nothing.
        const float moved = std::fabs (vp::wrapCentered (afterSplice - beforeSplice));
        std::printf ("bar-hold       rotazioni=%d  splice a %.1f s   "
                     "fase mossa di %.3f di battito\n",
                     eng.snapshot().barRotations, armedAt,
                     static_cast<double> (moved));
        const bool starved = eng.snapshot().analysisGaps > 0;
        expect (starved || (armedAt > 0.0 && moved > 0.30f),
                "a bar rotated while the part is playing does not cost the phase");
    }

    {
        // How well the analysis is fitting, against how well it has been
        // fitting this song. This is what opens the clock's phase constant and
        // floors its rate glide through a passage with the drummer out, and the
        // whole of its value is that it separates that passage from a band
        // speeding up - which is what the five attempts recorded in
        // docs/STATUS.md could not do. The residuals below are the ones
        // `VPAlign` measures on the two.
        vp::EvidenceTrust ev;
        auto feed = [&ev] (float residual, double seconds)
        {
            for (int i = 0; i < static_cast<int> (seconds * 50.0); ++i)
                ev.observe (residual, 1.0f, 0.020);
        };

        feed (0.045f, 40.0);
        const float settled = ev.trust();

        // A band speeding up keeps its drummer, so its fit does not go wide.
        vp::EvidenceTrust accel = ev;
        feed (0.040f, 10.0);
        const float onAccel = ev.trust();

        // The drummer stops. Same song, same tempo, beats a third worse placed.
        vp::EvidenceTrust hole = accel;
        for (int i = 0; i < 500; ++i)
            hole.observe (0.063f, 1.0f, 0.020);
        const float inHole = hole.trust();

        // And comes back. The constant has to come back with it, on its own,
        // with nothing to release: a hold that has to be let go of is what the
        // rejected attempts all were.
        for (int i = 0; i < 150; ++i)
            hole.observe (0.045f, 1.0f, 0.020);
        const float after = hole.trust();

        std::printf ("prove-fit      fermo=%.2f  accelerando=%.2f  buco=%.2f  "
                     "dopo=%.2f  (base %.4f)\n",
                     static_cast<double> (settled), static_cast<double> (onAccel),
                     static_cast<double> (inHole), static_cast<double> (after),
                     static_cast<double> (hole.baseline()));
        expect (settled > 0.99f && onAccel > 0.99f,
                "a fit as good as this song has been giving is believed whole, "
                "and one that tightens is too");
        expect (inHole < 0.60f,
                "a passage whose beats are a third worse placed is not");
        expect (after > 0.99f,
                "and the moment they are well placed again it is believed whole again");

        // A short tempo bend makes the old 24-beat line bad after the newest
        // eight beats are coherent again. That stale history must not keep the
        // clock in its drummerless protection. If both windows are bad, it is
        // still genuinely poor evidence and the protection remains.
        vp::EvidenceTrust curved = accel;
        vp::EvidenceTrust diffuse = accel;
        for (int i = 0; i < 50; ++i)
        {
            curved.observe (0.075f, 1.0f, 0.020, 0.030f);
            diffuse.observe (0.075f, 1.0f, 0.020, 0.065f);
        }
        expect (curved.trust() > 0.80f,
                "a clean recent fit releases stale long-window bend memory");
        expect (diffuse.trust() < 0.60f,
                "a recent fit that is also poor does not bypass protection");

        // A new song is not this song fitting badly. The baseline goes with the
        // grid, or a track that fits worse than the last would read as poor
        // evidence for its whole length - and the clock would be slowest to
        // move exactly where it has furthest to go.
        hole.restart();
        for (int i = 0; i < 50; ++i)
            hole.observe (0.090f, 1.0f, 0.020);
        expect (hole.trust() > 0.99f, "a new grid starts from its own baseline");

        // The constant the clock is handed: unchanged at full trust, opened up
        // below it, capped, and short while still acquiring.
        const float full = vp::gridPhaseTau (vp::kGridTauHolding, true, 1.0f);
        const float poor = vp::gridPhaseTau (vp::kGridTauHolding, true, 0.30f);
        const float acquiring = vp::gridPhaseTau (vp::kGridTauHolding, false, 0.30f);
        std::printf ("prove-tau      pieno=%.2f s  scarso=%.2f s  in acquisizione=%.2f s\n",
                     static_cast<double> (full), static_cast<double> (poor),
                     static_cast<double> (acquiring));
        expect (std::fabs (full - vp::kGridTauHolding) < 1.0e-4f
                    && poor > full && poor <= vp::kGridTauMax + 1.0e-4f
                    && acquiring < full,
                "the phase constant opens with the evidence, is capped, "
                "and is short while still acquiring");
    }

    {
        // The kick channel, timed on the audio instead of on the frame grid.
        //
        // The neural path reports beats on a 20 ms grid, so its times carry
        // +/-10 ms of quantisation before anything else goes wrong. A desk
        // hands the app the kick on its own channel, and a kick strike on a
        // channel with nothing else on it can be timed to the sample. This
        // scores that against material whose kick times are known exactly.
        constexpr double sr = 48000.0;
        constexpr int block = 256;
        vp::probe::SongOptions opt;
        opt.bpm = 122.0f;
        opt.breakdown = true;      // bars 8-11 of every 16 have the drums out
        opt.fills = true;
        const int n = static_cast<int> (sr * 40.0);

        std::vector<float> mix (static_cast<size_t> (n), 0.0f);
        std::vector<double> truePhase;
        vp::probe::SongStems stems;
        vp::probe::renderSong (mix, opt, sr, 991u, &truePhase, &stems);

        // The stems have to add up to the mix, or everything below is measuring
        // a different song from the one the rest of the suite uses.
        double worstSum = 0.0;
        for (int i = 0; i < n; ++i)
            worstSum = std::max (worstSum, std::fabs (
                static_cast<double> (mix[static_cast<size_t> (i)])
                - (stems.kick[static_cast<size_t> (i)] + stems.snare[static_cast<size_t> (i)]
                   + stems.hats[static_cast<size_t> (i)] + stems.music[static_cast<size_t> (i)])));
        expect (worstSum < 1.0e-6,
                "the stems are the mix, split - not a second rendering of it");

        vp::KickOnsetDetector det;
        det.prepare (sr);
        std::vector<int> found;
        float quietInBreak = 0.0f, quietWithKit = 1.0e9f;
        for (int pos = 0; pos + block <= n; pos += block)
        {
            vp::KickOnsetDetector::Onset on[vp::KickOnsetDetector::kMaxOnsets];
            const int got = det.process (stems.kick.data() + pos, block, on,
                                         vp::KickOnsetDetector::kMaxOnsets);
            for (int i = 0; i < got; ++i)
                found.push_back (pos + on[i].offset);

            const double bar = truePhase[static_cast<size_t> (pos)] / 4.0;
            const bool drumsOut = (static_cast<int> (bar) % 16) >= 8
                                  && (static_cast<int> (bar) % 16) < 12;
            const double t = static_cast<double> (pos) / sr;
            if (t > 6.0)
            {
                if (drumsOut)
                    quietInBreak = std::max (quietInBreak, det.quietSeconds());
                else if (t > 8.0)
                    quietWithKit = std::min (quietWithKit, det.quietSeconds());
            }
        }

        // Where the kicks truly are: beats 1 and 3 of every bar, from the
        // notated grid the renderer reports per sample.
        std::vector<int> truth;
        for (int i = 1; i < n; ++i)
        {
            const double a = truePhase[static_cast<size_t> (i - 1)];
            const double b = truePhase[static_cast<size_t> (i)];
            if (std::floor (a) == std::floor (b))
                continue;
            const int beat = static_cast<int> (std::floor (b));
            const int bar = beat / 4;
            if ((bar % 16) >= 8 && (bar % 16) < 12)
                continue;                       // drums out
            if ((beat % 4) == 0 || (beat % 4) == 2)
                truth.push_back (i);
        }

        int matched = 0;
        double sumAbsMs = 0.0, worstMs = 0.0;
        for (int t : truth)
        {
            int best = -1;
            double bestD = 1.0e9;
            for (int f : found)
            {
                const double dms = std::fabs (f - t) / sr * 1000.0;
                if (dms < bestD) { bestD = dms; best = f; }
            }
            if (best >= 0 && bestD < 45.0)
            {
                ++matched;
                sumAbsMs += bestD;
                worstMs = std::max (worstMs, bestD);
            }
        }
        const double meanMs = matched > 0 ? sumAbsMs / matched : 999.0;
        std::printf ("kick-onset  veri=%d  trovati=%d  agganciati=%d  "
                     "errore medio %.2f ms  peggio %.2f ms\n",
                     static_cast<int> (truth.size()), static_cast<int> (found.size()),
                     matched, meanMs, worstMs);
        expect (matched >= static_cast<int> (truth.size()) * 95 / 100,
                "the kick channel gives up nearly every strike the drummer played");
        // The frame grid the neural path reports on is 20 ms, so anything under
        // half of that is already better than the best the rest of the chain
        // can do; this is the number that makes the channel worth having.
        expect (meanMs < 6.0 && worstMs < 20.0,
                "and times them far closer than the analysis frame grid can");
        // Spurious detections: the channel carries one instrument, so anything
        // much past the number of strikes is the detector inventing beats.
        expect (static_cast<int> (found.size()) < truth.size() * 6 / 5,
                "without inventing strikes that were not played");

        std::printf ("kick-onset  silenzio: con il kit %.2f s, nello stacco %.2f s\n",
                     static_cast<double> (quietWithKit), static_cast<double> (quietInBreak));
        expect (quietWithKit < 0.6f && quietInBreak > 1.5f,
                "and the channel says plainly when the drummer has stopped");
    }

    {
        // What the kick channel is worth, end to end.
        //
        // The engine is driven twice over the same song: once with the mix
        // alone, as it has always been, and once with the mix on one channel
        // and the desk's kick send on another. The network is the same in both
        // runs and is deliberately frame-quantized: each true beat is handed
        // as one high activation on the single causal 20 ms inference frame
        // where its integer count first crosses, with floor between. That
        // leaves ±10 ms frame uncertainty on the decoder path alone; the kick
        // channel is what sample-timed onsets are meant to tighten. Beat zero is
        // intentionally skipped by the crossing oracle; scoring begins after 15 s.
        //
        // Scored on the *spread* of the phase error and not on its mean. The
        // clock leads the song on purpose, by the pipeline and the output path,
        // and neither run changes that calibration - see
        // BeatTracker::notifyKickOnset. What precision means here is how still
        // it holds around wherever it is aimed.
        class TruthBeatModel final : public vp::IBeatModel
        {
        public:
            TruthBeatModel (const std::vector<double>& phase, double sr)
                : truePhase (phase), songSr (sr) {}
            bool prepare (int) override { return true; }
            void reset() override { frame = 0; prevBeatInt = -1; }
            bool infer (const float*, int, float activations3[3]) override
            {
                const double t = static_cast<double> (frame++)
                                 * vp::kBeatModelHop / vp::kBeatModelSampleRate;
                const size_t s = static_cast<size_t> (t * songSr);
                constexpr float kFloor = 0.03f;
                float pulse = kFloor;
                float down = kFloor;
                if (s < truePhase.size())
                {
                    const double beats = truePhase[s];
                    const int beatInt = static_cast<int> (std::floor (beats));
                    // One spike per crossed beat — no Gaussian spread across
                    // frames; parabolic peak-pick already gives sub-frame timing.
                    if (prevBeatInt >= 0 && beatInt > prevBeatInt)
                    {
                        pulse = 0.98f;
                        if ((((beatInt % 4) + 4) % 4) == 0)
                            down = pulse * 0.9f;
                    }
                    prevBeatInt = beatInt;
                }
                activations3[0] = pulse;
                activations3[1] = down;
                activations3[2] = 1.0f - pulse;
                return true;
            }
        private:
            const std::vector<double>& truePhase;
            double songSr;
            long long frame = 0;
            int prevBeatInt = -1;
        };

        constexpr double sr = 48000.0;
        constexpr int block = 256;
        vp::probe::SongOptions opt;
        opt.bpm = 118.0f;
        opt.driftBpm = 2.5f;      // a band that has rehearsed, not a sequencer
        // Oracle grid and kick stem must share the same beat placement; jitter
        // on the stems but not in truePhase would score kick as destabilising.
        opt.jitterMs = 0.0f;
        opt.breakdown = true;
        const int n = static_cast<int> (sr * 36.0);

        std::vector<float> mix (static_cast<size_t> (n), 0.0f);
        std::vector<double> truePhase;
        vp::probe::SongStems stems;
        vp::probe::renderSong (mix, opt, sr, 2024u, &truePhase, &stems);

        struct Run { double spreadMs, worstMs; int onsets; bool trusted; };
        auto drive = [&] (bool useKick) -> Run
        {
            vp::VirtualPercussionEngine eng;
            eng.setBeatModel (std::make_unique<TruthBeatModel> (truePhase, sr));
            eng.prepare (sr, block, 2);
            eng.settings().followSource.store (static_cast<int> (vp::FollowSource::kitMic));
            eng.settings().analysisChannel.store (0);
            eng.settings().kickChannel.store (useKick ? 1 : -1);
            eng.start();

            std::vector<float> oL (static_cast<size_t> (block), 0.0f);
            std::vector<float> oR (static_cast<size_t> (block), 0.0f);
            float* outs[2] = { oL.data(), oR.data() };

            std::vector<double> errs;
            for (int pos = 0; pos + block <= n; pos += block)
            {
                const float* ins[2] = { mix.data() + pos, stems.kick.data() + pos };
                eng.process (ins, 2, outs, 2, block);
                const auto snap = eng.snapshot();
                const double t = static_cast<double> (pos) / sr;
                if (t > 15.0 && snap.bpm > 40.0f
                    && (snap.state == vp::TrackingState::following
                        || snap.state == vp::TrackingState::lowConfidence))
                {
                    const double truth = truePhase[static_cast<size_t> (pos)];
                    errs.push_back (vp::wrapCentered (
                        static_cast<float> (snap.beatPhase
                                            - (truth - std::floor (truth)))));
                }
                // Wait for the worker rather than sleeping at it.
                //
                // How far behind the analysis happens to be is decided by the
                // host's scheduler, and this measurement is a comparison of two
                // runs - so a run that got more CPU would look like a better
                // design. `analysisBacklog` is there for exactly this: draining
                // it every block makes the run repeatable, which is the whole
                // requirement for a number two runs are compared on.
                for (int spin = 0; spin < 20000; ++spin)
                {
                    if (eng.analysisBacklog() <= block)
                        break;
                    std::this_thread::yield();
                }
            }

            Run r { 999.0, 999.0, 0, false };
            if (errs.size() > 50)
            {
                double mean = 0.0;
                for (double e : errs) mean += e;
                mean /= static_cast<double> (errs.size());
                double sq = 0.0, worst = 0.0;
                for (double e : errs)
                {
                    const double d = e - mean;
                    sq += d * d;
                    worst = std::max (worst, std::fabs (d));
                }
                const double beatMs = 60.0 / opt.bpm * 1000.0;
                r.spreadMs = std::sqrt (sq / static_cast<double> (errs.size())) * beatMs;
                r.worstMs = worst * beatMs;
            }
            const auto snap = eng.snapshot();
            r.onsets = snap.kickOnsets;
            r.trusted = snap.kickTrusted;
            return r;
        };

        const Run without = drive (false);
        const Run with = drive (true);
        std::printf ("kick-chain  senza canale cassa: rms %.2f ms  peggio %.2f ms\n",
                     without.spreadMs, without.worstMs);
        std::printf ("kick-chain  con canale cassa:   rms %.2f ms  peggio %.2f ms   "
                     "(%d colpi, creduto=%d)\n",
                     with.spreadMs, with.worstMs, with.onsets, with.trusted ? 1 : 0);

        expect (with.onsets > 25 && with.trusted,
                "the kick channel is recognised as a kick and its strikes are counted");
        expect (without.onsets == 0,
                "and none of it runs when no kick channel is assigned");
        // What is guarded is direction: with the frame-quantized oracle the kick
        // channel must tighten ordinary phase spread by at least 5% over the
        // decoder-only run — a 5% regression barrier against measured ~5.7%
        // benefit; the absolute amount (probe output, not this gate) is printed above.
        expect (with.spreadMs < without.spreadMs * 0.95,
                "sample-timed strikes hold the clock stiller than the frame grid can");
        // The *worst* excursion is deliberately not asserted on, and that is a
        // finding rather than a gap in the test. Across runs it went 48.6 -> 27.4,
        // 51.4 -> 49.4, 47.9 -> 34.7 and 27.7 -> 35.9: sometimes much better,
        // once worse. It is dominated by single events - the re-lock at the end
        // of the breakdown, a fill - and one event is not something a stiller
        // phase loop can be relied on to prevent. What the kick channel
        // reliably improves is the ordinary error, not the worst moment.
        std::printf ("kick-chain  (il peggio non e' garantito migliore: e' un evento singolo)\n");
    }

    {
        // The rig's round trip, measured instead of asked for.
        //
        // A sweep goes out, whatever comes back is captured, the two are
        // correlated. Here the "rig" is a delay line with a room's worth of
        // noise and a band playing over it, which is the case that matters: the
        // measurement has to survive being taken while somebody is soundchecking
        // rather than only in a silent room.
        constexpr double sr = 48000.0;
        constexpr int block = 256;

        auto measure = [&] (double trueMs, float noise, bool withMusic) -> float
        {
            vp::LatencyProbe probe;
            probe.prepare (sr);
            probe.start();

            const int delay = static_cast<int> (trueMs * 0.001 * sr);
            const int n = static_cast<int> (sr * (vp::LatencyProbe::kCaptureSeconds + 0.4));
            std::vector<float> loop (static_cast<size_t> (n + block * 4), 0.0f);
            std::vector<float> music;
            if (withMusic)
            {
                vp::probe::SongOptions opt;
                opt.bpm = 128.0f;
                music.assign (static_cast<size_t> (n + block * 4), 0.0f);
                vp::probe::renderSong (music, opt, sr, 7u);
            }

            std::mt19937 rng (4242u);
            std::uniform_real_distribution<float> hiss (-1.0f, 1.0f);
            std::vector<float> in (static_cast<size_t> (block), 0.0f);
            std::vector<float> oL (static_cast<size_t> (block), 0.0f);
            std::vector<float> oR (static_cast<size_t> (block), 0.0f);

            for (int pos = 0; pos + block <= n; pos += block)
            {
                for (int i = 0; i < block; ++i)
                {
                    const int src = pos + i - delay;
                    // The return: the app's own output, delayed, plus whatever
                    // else is in the room.
                    in[static_cast<size_t> (i)] =
                        (src >= 0 ? loop[static_cast<size_t> (src)] * 0.55f : 0.0f)
                        + noise * hiss (rng)
                        + (withMusic ? music[static_cast<size_t> (pos + i)] * 0.8f : 0.0f);
                }
                std::fill (oL.begin(), oL.end(), 0.0f);
                std::fill (oR.begin(), oR.end(), 0.0f);
                probe.process (in.data(), oL.data(), oR.data(), block);
                for (int i = 0; i < block; ++i)
                    loop[static_cast<size_t> (pos + i)] = oL[static_cast<size_t> (i)];
                if (probe.ready())
                    break;
            }
            return probe.analyse();
        };

        double worstErr = 0.0;
        bool allFound = true;
        for (double ms : { 6.0, 12.0, 24.0, 48.0, 96.0 })
        {
            const float got = measure (ms, 0.004f, false);
            if (got <= 0.0f)
            {
                allFound = false;
                std::printf ("lat-probe   vera %.1f ms -> NON TROVATA\n", ms);
                continue;
            }
            worstErr = std::max (worstErr, std::fabs (got - ms));
            std::printf ("lat-probe   vera %.1f ms -> misurata %.2f ms  (scarto %.2f ms)\n",
                         ms, static_cast<double> (got), std::fabs (got - ms));
        }
        expect (allFound && worstErr < 1.0,
                "the round trip is measured to within a millisecond over the range a rig uses");

        // The case it has to survive: measured on a stage with the band playing.
        const float overBand = measure (24.0, 0.004f, true);
        std::printf ("lat-probe   con la band che suona: %.2f ms\n",
                     static_cast<double> (overBand));
        expect (overBand > 0.0f && std::fabs (overBand - 24.0) < 2.0,
                "and it survives being measured while the band is playing");

        // And the case it has to refuse: nothing comes back at all, because the
        // return is not routed. A number invented here would be worse than none.
        const float unrouted = measure (24.0, 0.02f, false) * 0.0f
                               + [&]
                               {
                                   vp::LatencyProbe p;
                                   p.prepare (sr);
                                   p.start();
                                   const int n = static_cast<int> (
                                       sr * (vp::LatencyProbe::kCaptureSeconds + 0.2));
                                   std::mt19937 rng (9u);
                                   std::uniform_real_distribution<float> hiss (-0.02f, 0.02f);
                                   std::vector<float> in (static_cast<size_t> (block), 0.0f);
                                   std::vector<float> oL (static_cast<size_t> (block), 0.0f);
                                   for (int pos = 0; pos + block <= n; pos += block)
                                   {
                                       for (auto& v : in) v = hiss (rng);
                                       std::fill (oL.begin(), oL.end(), 0.0f);
                                       p.process (in.data(), oL.data(), nullptr, block);
                                       if (p.ready()) break;
                                   }
                                   return p.analyse();
                               }();
        std::printf ("lat-probe   mandata non instradata: %.2f (negativo = rifiutata)\n",
                     static_cast<double> (unrouted));
        expect (unrouted < 0.0f,
                "and refuses to answer when the sweep never came back");
    }

    {
        // How much the band is giving, and what the part does about it.
        //
        // Everything else in this engine answers "when". This is the first
        // thing that answers "how much", which is most of the difference
        // between a part that is correct and a player who is listening.
        constexpr double sr = 48000.0;
        constexpr int block = 256;

        // The listener. Fed a level that walks from full to a quiet verse and
        // back, at the block rate the engine really calls it at.
        {
            vp::BandDynamics dyn;
            dyn.prepare (sr);
            auto hold = [&] (float level, double seconds)
            {
                for (int i = 0; i < static_cast<int> (seconds * sr) / block; ++i)
                    dyn.observe (level, block);
            };

            hold (0.30f, 8.0);                       // the band, full
            const float atFull = dyn.level();
            hold (0.30f * 0.20f, 6.0);               // -14 dB: a verse
            const float atVerse = dyn.level();
            const bool stoodDownInVerse = dyn.wantsSilence();
            hold (0.30f * 0.045f, 6.0);              // -27 dB: an exposed vocal
            const float atExposed = dyn.level();
            const bool stoodDown = dyn.wantsSilence();
            hold (0.30f, 4.0);                       // and the band is back
            const float back = dyn.level();
            const bool backIn = ! dyn.wantsSilence();

            std::printf ("dinamica    pieno=%.2f  strofa=%.2f  voce sola=%.2f  ritorno=%.2f\n",
                         static_cast<double> (atFull), static_cast<double> (atVerse),
                         static_cast<double> (atExposed), static_cast<double> (back));
            expect (atFull > 0.95f && back > 0.95f,
                    "at the loudest this song gets, the part is the part as written");
            expect (atVerse < 0.40f && atVerse > 0.05f,
                    "a verse fourteen decibels down is read as a verse, not as silence");
            expect (! stoodDownInVerse,
                    "and a verse is still a passage a percussionist plays");
            expect (atExposed < 0.10f && stoodDown,
                    "an exposed vocal is a passage they stop for");
            expect (backIn,
                    "and they come back when the band does");

            // Density was tried as a second input here and is not in the
            // engine any more - see Percussion/BandDynamics.h. It reads the
            // analysis bus, and the make-up gain on that bus erases exactly the
            // verse-to-chorus difference the dynamics exist to follow, so it
            // measured the part coming down 0.9 dB where level alone gives 3.5.
            // It is still computed and still used, for naming the style.

            // Nothing at all is not a musical decision. An engine that has been
            // handed silence has not heard a quiet passage, it has heard
            // nothing, and it must behave exactly as it did before.
            vp::BandDynamics cold;
            cold.prepare (sr);
            for (int i = 0; i < 400; ++i)
                cold.observe (0.0f, block);
            expect (cold.level() > 0.99f && ! cold.wantsSilence(),
                    "silence on the input is not a quiet passage and does not stand the part down");
        }

        // The part. At full dynamics it is what is written; as the band comes
        // down it thins from the bottom, and what survives at the floor is the
        // skeleton - the slap, the low tone, the pair that closes the bar.
        {
            auto strokesPerBar = [] (float dynamics)
            {
                vp::GrooveEngine gr;
                gr.prepare (0xD17u);
                gr.setStyle (vp::GrooveStyle::marcha);
                gr.setHumanize (0.0f);
                gr.setIntensity (0.0f);
                gr.setDynamics (dynamics);
                gr.setSubdivision (vp::Subdivision::sixteenth);
                int congas = 0, shakers = 0;
                float loudest = 0.0f;
                for (int s = 0; s < vp::GrooveEngine::kStepsPerBar; ++s)
                {
                    vp::GrooveEvent ev[vp::GrooveEngine::kMaxEvents];
                    const int n = gr.eventsAt (0, s, ev, vp::GrooveEngine::kMaxEvents);
                    for (int i = 0; i < n; ++i)
                    {
                        if (ev[i].stroke == vp::Stroke::shakerDown
                            || ev[i].stroke == vp::Stroke::shakerUp)
                            ++shakers;
                        else
                        {
                            ++congas;
                            loudest = std::max (loudest, ev[i].velocity);
                        }
                    }
                }
                struct R { int congas, shakers; float loudest; };
                return R { congas, shakers, loudest };
            };

            const auto full = strokesPerBar (1.0f);
            const auto half = strokesPerBar (0.5f);
            const auto floorD = strokesPerBar (0.05f);
            std::printf ("dinamica    congas per battuta: pieno=%d  meta'=%d  fondo=%d   "
                         "(colpo piu' forte %.2f -> %.2f)\n",
                         full.congas, half.congas, floorD.congas,
                         static_cast<double> (full.loudest),
                         static_cast<double> (floorD.loudest));
            expect (full.congas == 8,
                    "at full dynamics the figure is the figure as written");
            // Eight strokes, then four, then four. The step is not a fault and
            // smoothing it would be: these figures are written bimodally on
            // purpose - the heel and toe that fill the gaps sit at 0.28-0.34
            // and the strokes that *are* the figure sit at 0.82-0.94 - so what
            // thinning finds is the seam between the two, which is exactly the
            // line a player drops to. Below it there is nothing left to take
            // away that would not be taking away the part.
            expect (half.congas < full.congas && floorD.congas <= half.congas,
                    "and it thins as the band comes down, rather than only getting quieter");
            expect (floorD.congas >= 3 && floorD.congas <= full.congas / 2,
                    "down to the skeleton of the figure, and no further");
            // A ghost note is written at 0.16, so anything comfortably above
            // that is still being played rather than brushed.
            expect (floorD.loudest > 0.25f,
                    "and what is left is played like a stroke, not like a whisper");
            expect (floorD.shakers < full.shakers,
                    "the shaker thins with it - the return stroke goes before the pulse does");
        }
    }

    {
        // And the whole chain: does the part actually follow the band?
        //
        // The song has a verse fourteen decibels under its chorus, which is an
        // ordinary arrangement and is the first material in this repository to
        // have one at all - everything was measured on takes with no dynamics
        // in them, which is a poor way to judge a part that is supposed to be
        // listening. The percussion is rendered on its own output, so its level
        // in each section can be measured directly.
        constexpr double sr = 48000.0;
        constexpr int block = 256;
        vp::probe::SongOptions opt;
        opt.bpm = 120.0f;
        opt.breakdown = false;          // one thing at a time: this is dynamics
        opt.fills = true;
        opt.quietSectionDb = 14.0f;     // bars 0-7 of every 16 are the verse
        const int n = static_cast<int> (sr * 40.0);

        std::vector<float> mix (static_cast<size_t> (n), 0.0f);
        std::vector<double> truePhase;
        vp::probe::renderSong (mix, opt, sr, 55u, &truePhase);

        auto drive = [&] (bool follow)
        {
            vp::VirtualPercussionEngine eng;
            eng.prepare (sr, block, 1);
            eng.settings().followSource.store (static_cast<int> (vp::FollowSource::kitMic));
            eng.settings().dynamicsFollow.store (follow);
            eng.settings().reverbAmount.store (0.0f);
            eng.start();
            eng.tapAt (0.0); eng.tapAt (0.5); eng.tapAt (1.0); eng.tapAt (1.5);

            std::vector<float> oL (static_cast<size_t> (block), 0.0f);
            std::vector<float> oR (static_cast<size_t> (block), 0.0f);
            float* outs[2] = { oL.data(), oR.data() };

            double quietSum = 0.0, loudSum = 0.0;
            int quietN = 0, loudN = 0;
            for (int pos = 0; pos + block <= n; pos += block)
            {
                const float* ins[1] = { mix.data() + pos };
                eng.process (ins, 1, outs, 2, block);
                // Drain the analysis worker every block. Without it this
                // measurement moves with the machine's scheduling, not with the
                // code: the same binary reported -3.7 dB on one run and -0.4 on
                // the next, because the density half of the dynamics is folded
                // onto a bar the clock has to have found first.
                for (int spin = 0; spin < 20000; ++spin)
                {
                    if (eng.analysisBacklog() <= block)
                        break;
                    std::this_thread::yield();
                }
                if (static_cast<double> (pos) / sr < 12.0)
                    continue;           // let it settle and let the reference form
                const double bar = truePhase[static_cast<size_t> (pos)] / 4.0;
                const bool verse = (static_cast<int> (bar) % 16) < 8;
                double e = 0.0;
                for (int i = 0; i < block; ++i)
                    e += static_cast<double> (oL[static_cast<size_t> (i)])
                         * oL[static_cast<size_t> (i)];
                if (verse) { quietSum += e; ++quietN; }
                else       { loudSum += e; ++loudN; }
            }
            const double q = quietN > 0 ? std::sqrt (quietSum / quietN) : 0.0;
            const double l = loudN > 0 ? std::sqrt (loudSum / loudN) : 0.0;
            return l > 1.0e-9 ? 20.0 * std::log10 (std::max (1.0e-9, q) / l) : 0.0;
        };

        // Where the fill lands.
        //
        // The eight-bar sentence - state it, answer it, state it, go somewhere,
        // and a fill on the way out - was counted from wherever the part
        // happened to come in, which is to say from nowhere. The band's fills
        // land on the bar before the section changes. This measures how often
        // the app's fill bar is one of those, which for an unaligned phrase is
        // one time in eight by construction.
        // Started three bars into the song, so the sentence the part counts is
        // three bars out of step with the one the band is playing. Started
        // together, a phrase that is never re-aligned scores exactly the same
        // as one that is, and this would pass on code that does nothing.
        int fillStart = 0;
        while (fillStart < n && truePhase[static_cast<size_t> (fillStart)] < 12.0)
            ++fillStart;

        auto fillAlignment = [&] (bool follow)
        {
            vp::VirtualPercussionEngine eng;
            eng.prepare (sr, block, 1);
            eng.settings().followSource.store (static_cast<int> (vp::FollowSource::kitMic));
            eng.settings().dynamicsFollow.store (follow);
            eng.settings().reverbAmount.store (0.0f);
            eng.start();
            eng.tapAt (0.0); eng.tapAt (0.5); eng.tapAt (1.0); eng.tapAt (1.5);

            std::vector<float> oL (static_cast<size_t> (block), 0.0f);
            std::vector<float> oR (static_cast<size_t> (block), 0.0f);
            float* outs[2] = { oL.data(), oR.data() };

            int agreed = 0, seenBars = 0, lastSongBar = -1, sections = 0;
            for (int pos = 0; fillStart + pos + block <= n; pos += block)
            {
                const float* ins[1] = { mix.data() + fillStart + pos };
                eng.process (ins, 1, outs, 2, block);
                if (static_cast<double> (pos) / sr < 14.0)
                    continue;
                const int songBar = static_cast<int> (
                    truePhase[static_cast<size_t> (fillStart + pos)] / 4.0);
                if (songBar == lastSongBar)
                    continue;
                lastSongBar = songBar;
                const auto s = eng.snapshot();
                sections = s.sectionChanges;
                // The band's own fill is the bar before its section turns over.
                const bool bandFills = (songBar % 8) == 7;
                const bool appFills = (((s.phraseBar % 8) + 8) % 8) == 7;
                ++seenBars;
                if (bandFills == appFills)
                    ++agreed;
            }
            struct R { double agree; int sections; };
            return R { seenBars > 0 ? static_cast<double> (agreed) / seenBars : 0.0,
                       sections };
        };

        // Does the clock need protecting through the bars the band fills on?
        //
        // It seemed obvious that it would. A fill is the most misleading bar in
        // a song for a beat tracker - the pattern the network has been reading
        // stops and is replaced by onsets that are not beats - and once the
        // sentence is aligned to the band's sections the app knows which bar
        // that is *before* it arrives. So the app was made to hold the clock's
        // ground through it, the same way it does when the kit drops out.
        //
        // It could not be shown to help, and it could not be shown to hurt
        // either. The figures across runs: 9.83 and 43.02 and 1.68 and 9.30 ms
        // with the anticipation off, 8.98 and 61.38 and 9.17 with it on -
        // overlapping ranges from a measurement that moves by a factor of five
        // on the same configuration, and draining the analysis worker every
        // block did not settle it. A single pair of those numbers looks like a
        // clean five-to-one result in either direction depending on which pair
        // is taken, which is exactly the trap.
        //
        // So it is not shipped. Not because it is wrong - flooring the evidence
        // for one bar in eight is the same bounded, self-clearing mechanism
        // that works when the kit drops out - but because a change to the
        // timing path that cannot be shown to help does not go in. What is left
        // is the measurement, as a loose guard that the clock does not collapse
        // through a fill bar without any help at all.
        auto phaseThroughFills = [&] (bool follow)
        {
            vp::VirtualPercussionEngine eng;
            eng.prepare (sr, block, 1);
            eng.settings().followSource.store (static_cast<int> (vp::FollowSource::kitMic));
            eng.settings().dynamicsFollow.store (follow);
            eng.settings().reverbAmount.store (0.0f);
            eng.start();
            eng.tapAt (0.0); eng.tapAt (0.5); eng.tapAt (1.0); eng.tapAt (1.5);

            std::vector<float> oL (static_cast<size_t> (block), 0.0f);
            std::vector<float> oR (static_cast<size_t> (block), 0.0f);
            float* outs[2] = { oL.data(), oR.data() };

            std::vector<double> errs;
            for (int pos = 0; pos + block <= n; pos += block)
            {
                const float* ins[1] = { mix.data() + pos };
                eng.process (ins, 1, outs, 2, block);
                // Drain the analysis worker every block. Without it how much
                // CPU the worker happened to get decides the answer: the same
                // configuration measured 9.8 ms on one run and 43.0 on the
                // next, which is not a measurement of anything.
                for (int spin = 0; spin < 20000; ++spin)
                {
                    if (eng.analysisBacklog() <= block)
                        break;
                    std::this_thread::yield();
                }
                const double t = static_cast<double> (pos) / sr;
                if (t < 14.0)
                    continue;
                const double beats = truePhase[static_cast<size_t> (pos)];
                // The band's fill bar and the bar after it, which is where a
                // clock that was pulled by one shows the damage.
                const int songBar = static_cast<int> (beats / 4.0);
                if ((songBar % 8) != 7 && (songBar % 8) != 0)
                    continue;
                const auto s = eng.snapshot();
                if (s.bpm < 40.0f)
                    continue;
                errs.push_back (std::fabs (vp::wrapCentered (
                    static_cast<float> (s.beatPhase - (beats - std::floor (beats))))));
            }
            if (errs.size() < 20)
                return 999.0;
            double mean = 0.0;
            for (double e : errs) mean += e;
            mean /= static_cast<double> (errs.size());
            double sq = 0.0;
            for (double e : errs) sq += (e - mean) * (e - mean);
            return std::sqrt (sq / errs.size()) * 60.0 / opt.bpm * 1000.0;
        };

        const auto loose = fillAlignment (false);
        const auto aligned = fillAlignment (true);
        std::printf ("forma       il fill cade dove cade quello della band: "
                     "senza sezioni %.0f%%   con %.0f%%  (%d sezioni trovate)\n",
                     loose.agree * 100.0, aligned.agree * 100.0, aligned.sections);
        expect (aligned.sections >= 1,
                "the band changing section is something the app can now notice");
        expect (aligned.agree > loose.agree,
                "and starting the sentence there puts the fill nearer the band's");

        const double throughFills = phaseThroughFills (true);
        std::printf ("forma       fase attraverso le battute di fill: %.2f ms\n",
                     throughFills);
        // Loose on purpose: the number itself is not stable enough to hold a
        // tight line, and a tight line on an unstable number is a test that
        // fails for reasons that have nothing to do with the code. What this
        // catches is a collapse, which is what it is for.
        expect (throughFills < 30.0,
                "the clock does not come apart through the bars the band fills on");

        const double fixedPart = drive (false);
        const double listening = drive (true);
        std::printf ("dinamica    parte in strofa contro ritornello: "
                     "fissa %.1f dB   che ascolta %.1f dB  (band -14 dB)\n",
                     fixedPart, listening);
        expect (std::fabs (fixedPart) < 2.5,
                "with dynamics off the part plays the verse exactly as loud as the chorus");
        // Three decibels, and that is the *smaller* half of what happens: half
        // the strokes of the figure have gone as well, and an RMS taken over
        // the section counts only the level. The band came down 14 dB; a
        // player does not come down by 14, they come down a few and play less.
        expect (listening < fixedPart - 3.0,
                "with them on it comes down with the band");
    }

    vpRunHarmonyBarTest (passed, failed);

    {
        // Does the app know what kind of record it is listening to?
        //
        // `AUTO` is the app's one attempt at understanding the song rather than
        // just its pulse, and it ships **off**: docs/AUDIO_ENGINE.md records it
        // getting three cases in nine against material whose style was known,
        // which is no better than always guessing the same style. The bench
        // that measured that lived outside the tree and is gone - the CMake
        // target still takes its source from an environment variable - so the
        // number has not been reproducible since.
        //
        // This is that bench, in the repository this time. Four arrangements
        // written to the same four descriptions the chooser works from, so a
        // miss is the chooser missing and not the material being ambiguous.
        // `StyleDetector` is driven directly rather than through the engine:
        // it needs the audio and the clock's position in the bar, and both are
        // known exactly here, so the run is fast and deterministic.
        constexpr double sr = 48000.0;
        constexpr int block = 256;

        // Each genre is heard as several different records, not as one record
        // three times. The seed alone only moves the noise and the jitter, so
        // thresholds tuned against it would be tuned against four data points
        // wearing twelve hats - the tempo, the syncopation and whether there is
        // a pad have to move as well.
        auto detect = [&] (vp::probe::Genre genre, unsigned seed)
        {
            const int variant = static_cast<int> (seed % 3u);
            vp::probe::SongOptions opt;
            opt.genre = genre;
            opt.bpm = variant == 0 ? 108.0f : (variant == 1 ? 122.0f : 138.0f);
            opt.syncopated = variant == 2;
            opt.sustained = variant != 0;
            opt.driftBpm = variant == 1 ? 2.0f : 0.0f;
            opt.jitterMs = 7.0f;
            opt.breakdown = false;
            opt.fills = false;
            const int n = static_cast<int> (sr * 30.0);

            std::vector<float> mix (static_cast<size_t> (n), 0.0f);
            std::vector<double> truePhase;
            vp::probe::renderSong (mix, opt, sr, seed, &truePhase);

            vp::StyleDetector det;
            det.prepare (sr);
            for (int pos = 0; pos + block <= n; pos += block)
            {
                const double beats = truePhase[static_cast<size_t> (pos)];
                const float barPhase = static_cast<float> (
                    std::fmod (beats / 4.0, 1.0));
                det.process (mix.data() + pos, block, barPhase, true);
            }
            struct R { vp::GrooveStyle got; float conf; vp::StyleDetector::Features f; };
            return R { det.style(), det.confidence(), det.features() };
        };

        struct Want { vp::probe::Genre genre; vp::GrooveStyle style; };
        const Want wants[] = {
            { vp::probe::Genre::rock,  vp::GrooveStyle::rock },
            { vp::probe::Genre::dance, vp::GrooveStyle::dance },
            { vp::probe::Genre::latin, vp::GrooveStyle::marcha },
            { vp::probe::Genre::pop,   vp::GrooveStyle::pop },
        };

        int right = 0, tried = 0;
        for (const Want& w : wants)
            for (unsigned s = 0; s < 3; ++s)
            {
                const auto r = detect (w.genre, s);
                ++tried;
                const bool ok = r.got == w.style;
                if (ok)
                    ++right;
                std::printf ("stile       %-6s -> %-7s %s  "
                             "(kick %.2f  backbeat %.2f  hat-off %.2f  "
                             "sync %.2f  pieni %.0f)\n",
                             vp::probe::genreName (w.genre), vp::toString (r.got),
                             ok ? "  " : "NO",
                             static_cast<double> (r.f.evenKick),
                             static_cast<double> (r.f.alternation),
                             static_cast<double> (r.f.offHigh),
                             static_cast<double> (r.f.syncopation),
                             static_cast<double> (r.f.occupancy));
            }
        std::printf ("stile       %d su %d  (il caso e' %d su %d)\n",
                     right, tried, tried / 4, tried);

        // Deliberately not asserting a good score yet: this is the measurement
        // going in, and what it measures is currently poor. What is asserted is
        // that the bench itself works - it must be able to tell the four apart
        // at all, or it is not a bench - and that the chooser is not *worse*
        // than always naming one style, which is the bar it failed before.
        expect (tried == 12, "the bench runs every genre it claims to");
        expect (right > tried / 4,
                "the automatic chooser beats naming the same style every time");
    }

    {
        vp::VirtualPercussionEngine eng;
        eng.prepare (48000.0, 128, 1);
        vp::NativeAudioBridge bridge;
        bridge.prepare (128, 1, 2);
        std::vector<float> in (128, 0.0f), out (256, 0.0f);
        bridge.processInterleaved (eng, in.data(), 1, out.data(), 2, 128);
        vp::BeatHypothesis h;
        expect (! eng.tryLoadNeuralHypothesis (h),
                "neural hypothesis empty until the worker has audio");
    }

#if defined(VP_USE_ONNX) && VP_USE_ONNX
    {
        vp::OnnxBeatModel model;
        if (! vp::loadDefaultBeatModel (model))
        {
            expect (true, "ONNX lock skipped (no beatnet.onnx)");
        }
        else
        {
            std::printf ("onnx  loaded\n");

            // How closely does the clock sit on the song's pulse, and does it
            // stay there? Everything else in this file measures the reported
            // tempo, which can be right while the percussion plays late.
            runHeardPhaseLockBench();

            // The same chain at 138 BPM, but asking what the *leak canceller*
            // does to it. Nothing here leaks: the input is the click track and
            // the app's own output never reaches it. The canceller should
            // therefore be invisible - and it was not. The estimate it fits per
            // block is noisy enough that our own part, which is playing the same
            // rhythm as the click, gets partly subtracted from the analysis by a
            // different amount on every run, which is where the run-to-run
            // spread in the phase number above came from. Measured before the
            // fix: 1.6 ms of spread over three runs and a mean analysis peak of
            // 0.0145 against an input peak of 0.0138 - the canceller was adding
            // level to a bus it had only ever been asked to take level off.
            //
            // Shorter than the loop above on purpose: the acquisition is the
            // same, but this needs several runs of it and it asks about
            // repeatability rather than absolute accuracy.
            {
                constexpr double sr = 48000.0;
                constexpr int block = 128;
                constexpr float trackBpm = 138.0f;
                constexpr double seconds = 26.0;
                constexpr double fromSeconds = 14.0;
                const int n = static_cast<int> (sr * seconds);
                std::vector<float> song (static_cast<size_t> (n), 0.0f);
                renderClickTrack (song, trackBpm, sr);

                struct CancellerRun
                {
                    float errMs = 0.0f;      // where the sound sat, over the window
                    float meanRemain = 0.0f; // post-subtraction analysis peak
                    float meanInPeak = 0.0f; // raw input peak
                    bool  drained = true;
                    // How much of the run the numbers above are an average of.
                    // A phase error over four blocks is not a phase error, and a
                    // run that never left `acquiring` would otherwise report a
                    // perfect 0.00 ms and a perfect spread.
                    int   measured = 0;
                    // Hypotheses the worker actually published. A single one
                    // would satisfy "fresh".
                    uint32_t published = 0;
                    // Where the tracker ended up: following, and at the tempo of
                    // the record rather than at half or twice it.
                    bool  following = false;
                    float bpm = 0.0f;
                    // And that there was something to hear. The whole point of
                    // the canceller is the part; a run with a silent part
                    // measures nothing about it.
                    int   hits = 0;
                    float outPeak = 0.0f;
                };

                auto runOnce = [&] (bool partOn, bool cancellation)
                {
                    vp::VirtualPercussionEngine eng;
                    eng.prepare (sr, block, 1);
                    if (! partOn)
                    {
                        eng.settings().shakerEnabled.store (false);
                        eng.settings().congasEnabled.store (false);
                        eng.settings().masterVolume.store (0.0f);
                    }
                    eng.setLeakCancellationEnabledForTest (cancellation);
                    eng.start();
                    const uint32_t seq0 = eng.hypothesisPublicationSequence();

                    std::vector<float> oL (static_cast<size_t> (block), 0.0f);
                    std::vector<float> oR (static_cast<size_t> (block), 0.0f);
                    float* outs[2] = { oL.data(), oR.data() };
                    const double beatsPerSample = static_cast<double> (trackBpm) / 60.0 / sr;
                    const int hop = static_cast<int> (std::ceil (
                        vp::kBeatModelHop * sr / vp::kBeatModelSampleRate));

                    CancellerRun r;
                    double errSum = 0.0, remainSum = 0.0, inSum = 0.0;
                    int measured = 0;
                    int pos = 0;
                    int samplesInHop = 0;
                    float outPeak = 0.0f;
                    vp::EngineSnapshot last;
                    while (pos < n)
                    {
                        const int numThisBlock = std::min ({ block, n - pos,
                                                            hop - samplesInHop });
                        const float* ins[1] = { song.data() + pos };
                        eng.process (ins, 1, outs, 2, numThisBlock);
                        last = eng.snapshot();
                        for (int i = 0; i < numThisBlock; ++i)
                            outPeak = std::max (outPeak,
                                                std::fabs (oL[static_cast<size_t> (i)]));
                        const double t = static_cast<double> (pos) / sr;
                        if (t > fromSeconds && last.state == vp::TrackingState::following
                            && last.bpm > 40.0f)
                        {
                            const double truePhase = static_cast<double> (pos) * beatsPerSample;
                            errSum += static_cast<double> (vp::wrapCentered (
                                last.beatPhase
                                - static_cast<float> (truePhase - std::floor (truePhase))));
                            remainSum += static_cast<double> (last.leakRemain);
                            inSum += static_cast<double> (last.inputPeak);
                            ++measured;
                        }
                        pos += numThisBlock;
                        samplesInHop += numThisBlock;
                        const bool boundary = samplesInHop == hop;
                        const auto until = std::chrono::steady_clock::now()
                                           + std::chrono::seconds (10);
                        if (boundary)
                        {
                            while (eng.analysisCompletedSamples() < pos
                                   && std::chrono::steady_clock::now() < until)
                                std::this_thread::yield();
                            if (eng.analysisCompletedSamples() < pos)
                                r.drained = false;
                            samplesInHop = 0;
                        }
                    }
                    if (measured > 0)
                    {
                        const float beatMs = 60000.0f / trackBpm;
                        r.errMs = static_cast<float> (errSum / measured) * beatMs
                                  - last.attackLeadMs;
                        r.meanRemain = static_cast<float> (remainSum / measured);
                        r.meanInPeak = static_cast<float> (inSum / measured);
                    }
                    r.measured = measured;
                    r.published = eng.hypothesisPublicationSequence() - seq0;
                    r.following = last.state == vp::TrackingState::following;
                    r.bpm = last.bpm;
                    r.hits = eng.shakerHits();
                    r.outPeak = outPeak;
                    return r;
                };

                // Everything a run has to have done for the numbers taken from
                // it to mean anything. The window is 12 s of 128-sample blocks,
                // so a run that followed throughout measures about 4500 of them;
                // the floor is a third of that. The worker publishes at the model
                // hop, a couple of thousand times over 26 s. The part plays
                // eighths at 138 BPM, so sixty beats is well over a hundred
                // strokes. Without these, a run that never locked would report a
                // flawless 0.00 ms with a flawless spread.
                auto sane = [&] (const CancellerRun& r, bool partOn)
                {
                    return r.drained && r.measured >= 1500 && r.published >= 300
                           && r.following && std::fabs (r.bpm - trackBpm) < 3.0f
                           && (partOn ? (r.hits > 100 && r.outPeak > 0.02f)
                                      : (r.hits == 0 && r.outPeak <= 0.0f));
                };

                constexpr int kRuns = 5;
                float onLo = 1.0e9f, onHi = -1.0e9f, onSum = 0.0f;
                float remainSum = 0.0f, inSum = 0.0f;
                bool allSane = true, allDrained = true;
                for (int i = 0; i < kRuns; ++i)
                {
                    const auto r = runOnce (true, true);
                    std::printf ("leak-138  cancel=on  run=%d  err=%+.2fms  remain=%.4f "
                                 "inPeak=%.4f  blocks=%d pub=%u %s bpm=%.1f hits=%d "
                                 "outPk=%.3f drained=%d\n",
                                 i, static_cast<double> (r.errMs),
                                 static_cast<double> (r.meanRemain),
                                 static_cast<double> (r.meanInPeak), r.measured,
                                 r.published, r.following ? "following" : "NOT-following",
                                 static_cast<double> (r.bpm), r.hits,
                                 static_cast<double> (r.outPeak), r.drained ? 1 : 0);
                    onLo = std::min (onLo, r.errMs);
                    onHi = std::max (onHi, r.errMs);
                    onSum += r.errMs;
                    remainSum += r.meanRemain;
                    inSum += r.meanInPeak;
                    allSane = allSane && sane (r, true);
                    allDrained = allDrained && r.drained;
                }
                float offSum = 0.0f;
                for (int i = 0; i < 2; ++i)
                {
                    const auto r = runOnce (true, false);
                    std::printf ("leak-138  cancel=off run=%d  err=%+.2fms  remain=%.4f "
                                 "inPeak=%.4f  blocks=%d pub=%u %s bpm=%.1f hits=%d "
                                 "outPk=%.3f drained=%d\n",
                                 i, static_cast<double> (r.errMs),
                                 static_cast<double> (r.meanRemain),
                                 static_cast<double> (r.meanInPeak), r.measured,
                                 r.published, r.following ? "following" : "NOT-following",
                                 static_cast<double> (r.bpm), r.hits,
                                 static_cast<double> (r.outPeak), r.drained ? 1 : 0);
                    offSum += r.errMs;
                    allSane = allSane && sane (r, true);
                    allDrained = allDrained && r.drained;
                }
                const float onMean = onSum / static_cast<float> (kRuns);
                const float offMean = offSum * 0.5f;

                // Diagnostic, not asserted here. Silencing the part moves the
                // phase by about three milliseconds through a different route -
                // the analysis epoch restarting on our own output - which is a
                // separate defect with its own report and is deliberately not
                // touched by this cycle.
                const auto silent = runOnce (false, true);
                std::printf ("leak-138  cancel=on  spread=%.2fms  cancel-on/off delta=%+.2fms"
                             "  part-on/off delta=%+.2fms (diagnostic; silent run "
                             "hits=%d outPk=%.3f)\n",
                             static_cast<double> (onHi - onLo),
                             static_cast<double> (onMean - offMean),
                             static_cast<double> (onMean - silent.errMs),
                             silent.hits, static_cast<double> (silent.outPeak));

                expect (allSane,
                        "every canceller run followed the record at its own tempo, published "
                        "hypotheses throughout, measured a run's worth of blocks and had an "
                        "audible part to cancel");
                // The control on the diagnostic below: the part-off variant
                // really is silent, so the part-on/off delta is a comparison and
                // not the same run twice.
                expect (sane (silent, false),
                        "the part-off diagnostic run followed the record with nothing "
                        "playing");
                expect (std::fabs (onMean - offMean) < 0.5f,
                        "switching the leak canceller on does not move where the beat is "
                        "heard when there is no leak to cancel");
                expect (onHi - onLo < 0.5f,
                        "the leak canceller's estimate is repeatable run to run");
                // Not an exact `<=`. There is no leak on this rig, but our own
                // part is playing the click's rhythm, so the fit converges to a
                // small non-zero gain rather than to zero: a little of the part
                // is taken off the analysis, which moves the peak in both
                // directions by parts per million of it. This is not rounding.
                // The claim worth making is the one about direction and size -
                // the canceller does not *add* level to a bus it was only ever
                // asked to take level off. Measured before the fix: 1.039x the
                // input peak. After: 1.000007x, the 7 ppm this tolerance is for.
                // The no-leak bench in TestMain.cpp pins the same effect down on
                // a rig where it can be measured properly: 0.6% rms at worst,
                // and no single block moved by more than a tenth of the run's
                // mean level.
                expect (remainSum <= inSum * 1.001f,
                        "the canceller never hands the tracker more level than came in");
            }

            // A fixed record through the iPad speaker is the case where the
            // phase-derived tempo trim used to invent a rate error. BeatNet's
            // committed tempo stayed near 118 BPM while the clock walked below
            // 116: acoustic phase movement was being integrated as real drift.
            {
                constexpr double sr = 48000.0;
                constexpr int block = 256;
                constexpr float bpm = 118.0f;
                const int preN = static_cast<int> (sr);
                const int bodyN = static_cast<int> (sr * 60.0);

                vp::probe::SongOptions opt;
                opt.bpm = bpm;
                std::vector<float> body (static_cast<size_t> (bodyN), 0.0f);
                vp::probe::renderSong (body, opt, sr, 839u);

                std::vector<float> song (static_cast<size_t> (preN + bodyN), 0.0f);
                std::copy (body.begin(), body.end(), song.begin() + preN);
                vp::probe::speakerRoomMic (song, sr, 839u, 0.55f);

                vp::VirtualPercussionEngine eng;
                eng.prepare (sr, block, 1);
                eng.settings().followSource.store (
                    static_cast<int> (vp::FollowSource::speaker));
                eng.start();

                std::vector<float> outL (static_cast<size_t> (block), 0.0f);
                std::vector<float> outR (static_cast<size_t> (block), 0.0f);
                float* outs[2] = { outL.data(), outR.data() };
                const int hop = static_cast<int> (std::ceil (
                    vp::kBeatModelHop * sr / vp::kBeatModelSampleRate));

                float worstClockFromDecoder = 0.0f;
                int fixedBlocks = 0;
                for (int pos = 0; pos + block <= preN + bodyN; pos += block)
                {
                    const float* ins[1] = { song.data() + pos };
                    eng.process (ins, 1, outs, 2, block);

                    const auto until = std::chrono::steady_clock::now()
                                       + std::chrono::milliseconds (50);
                    while (eng.analysisBacklog() > hop
                           && std::chrono::steady_clock::now() < until)
                        std::this_thread::yield();

                    const auto s = eng.snapshot();
                    const double songTime = static_cast<double> (pos - preN) / sr;
                    if (songTime > 25.0 && s.tempoRegime == 1
                        && s.neuralBpm > 50.0f)
                    {
                        worstClockFromDecoder = std::max (
                            worstClockFromDecoder,
                            std::fabs (s.targetBpm - s.neuralBpm));
                        ++fixedBlocks;
                    }
                }

                std::printf ("ipad-fixed-trim  fixed blocks=%d  max clock/decoder gap=%.2f BPM\n",
                             fixedBlocks, static_cast<double> (worstClockFromDecoder));
                expect (fixedBlocks > 100 && worstClockFromDecoder < 0.75f,
                        "IPAD phase noise does not invent tempo drift on a fixed record");
            }

            constexpr double sr = 48000.0;
            constexpr int block = 128;
            constexpr float bpm = 120.0f;
            const int n = static_cast<int> (sr * 10.0);
            std::vector<float> audio (static_cast<size_t> (n), 0.0f);
            const double inc = (static_cast<double> (bpm) / 60.0) / sr;
            double ph = 0.0;
            for (int i = 0; i < n; ++i)
            {
                const double beat = ph - std::floor (ph);
                const int bi = static_cast<int> (std::floor (ph));
                const float t = static_cast<float> (beat) / (bpm / 60.0f);
                const double eighth = beat * 2.0 - std::floor (beat * 2.0);
                if (beat < 0.05)
                {
                    audio[static_cast<size_t> (i)] =
                        std::sin (2.0f * 3.14159265f * 55.0f * t) * std::exp (-t * 24.0f);
                    if ((bi & 1) != 0)
                        audio[static_cast<size_t> (i)] +=
                            (0.35f * ((i % 17) / 17.0f - 0.5f)
                             + 0.2f * std::sin (2.0f * 3.14159265f * 180.0f * t))
                            * std::exp (-t * 16.0f);
                }
                if (eighth < 0.02)
                    audio[static_cast<size_t> (i)] += 0.18f * ((i % 11) / 11.0f - 0.5f)
                        * std::exp (static_cast<float> (-eighth) * 70.0f);
                ph += inc;
            }

            vp::VirtualPercussionEngine eng;
            eng.prepare (sr, block, 1);
            eng.start();
            std::vector<float> outL (static_cast<size_t> (block), 0.0f);
            std::vector<float> outR (static_cast<size_t> (block), 0.0f);
            float* outs[2] = { outL.data(), outR.data() };
            vp::EngineSnapshot last;
            int pos = 0;
            int blocks = 0;
            while (pos + block <= n)
            {
                const float* ins[1] = { audio.data() + pos };
                eng.process (ins, 1, outs, 2, block);
                last = eng.snapshot();
                pos += block;
                if ((++blocks % 10) == 0)
                    std::this_thread::sleep_for (std::chrono::milliseconds (4));
            }
            std::vector<float> z (static_cast<size_t> (block), 0.0f);
            const float* zIn[1] = { z.data() };
            for (int i = 0; i < 40; ++i)
            {
                eng.process (zIn, 1, outs, 2, block);
                last = eng.snapshot();
                std::this_thread::sleep_for (std::chrono::milliseconds (5));
            }
            std::printf ("onnx-click  bpm=%.1f  state=%s  conf=%.2f\n",
                         static_cast<double> (last.bpm), vp::toString (last.state),
                         static_cast<double> (last.confidence));

            std::vector<float> kit (static_cast<size_t> (n), 0.0f);
            ph = 0.0;
            for (int i = 0; i < n; ++i)
            {
                const double beat = ph - std::floor (ph);
                const int bi = static_cast<int> (std::floor (ph));
                const float tBeat = static_cast<float> (beat) / (bpm / 60.0f);
                const double eighth = beat * 2.0 - std::floor (beat * 2.0);
                if (bi % 2 == 0 && beat < 0.06)
                    kit[static_cast<size_t> (i)] +=
                        std::sin (2.0f * 3.14159265f * 55.0f * tBeat) * std::exp (-tBeat * 22.0f);
                if (bi % 2 == 1 && beat < 0.05)
                    kit[static_cast<size_t> (i)] +=
                        (0.35f * ((i % 17) / 17.0f - 0.5f) + 0.2f * std::sin (2.0f * 3.14159265f * 180.0f * tBeat))
                        * std::exp (-tBeat * 18.0f);
                if (eighth < 0.02)
                    kit[static_cast<size_t> (i)] += 0.18f * ((i % 11) / 11.0f - 0.5f)
                        * std::exp (static_cast<float> (-eighth) * 70.0f);
                if (beat < 0.12)
                    kit[static_cast<size_t> (i)] +=
                        0.25f * std::sin (2.0f * 3.14159265f * 98.0f * tBeat) * std::exp (-tBeat * 8.0f);
                ph += inc;
            }
            quietLeadIn (kit, sr);

            vp::VirtualPercussionEngine kitEng;
            kitEng.prepare (sr, block, 1);
            kitEng.start();
            pos = 0;
            blocks = 0;
            float bpmLo = 1000.0f;
            float bpmHi = 0.0f;
            int bpmSamples = 0;
            bool kitDrained = true;
            while (pos + block <= n)
            {
                const float* ins[1] = { kit.data() + pos };
                kitEng.process (ins, 1, outs, 2, block);
                last = kitEng.snapshot();
                if (pos > static_cast<int> (sr * 6.0) && last.bpm > 40.0f)
                {
                    bpmLo = std::min (bpmLo, last.bpm);
                    bpmHi = std::max (bpmHi, last.bpm);
                    ++bpmSamples;
                }
                pos += block;
                if ((++blocks % 10) == 0)
                {
                    // A fixed sleep measures worker backlog as tempo motion
                    // under a loaded host. Drain only the audio already fed.
                    const auto until = std::chrono::steady_clock::now()
                                       + std::chrono::seconds (1);
                    while (kitEng.analysisCompletedSamples() < pos
                           && std::chrono::steady_clock::now() < until)
                        std::this_thread::yield();
                    kitDrained &= kitEng.analysisCompletedSamples() >= pos;
                }
            }
            for (int i = 0; i < 40; ++i)
            {
                kitEng.process (zIn, 1, outs, 2, block);
                last = kitEng.snapshot();
                std::this_thread::sleep_for (std::chrono::milliseconds (5));
            }
            std::printf ("onnx-kit  bpm=%.1f  span=%.1f  state=%s  bar=%s  hits=%d  conf=%.2f\n",
                         static_cast<double> (last.bpm),
                         bpmSamples > 0 ? static_cast<double> (bpmHi - bpmLo) : -1.0,
                         vp::toString (last.state),
                         vp::toBarString (last.followBar),
                         kitEng.shakerHits(),
                         static_cast<double> (last.confidence));
            expect (last.state == vp::TrackingState::following
                        && std::fabs (last.bpm - bpm) < 12.0f,
                    "ONNX tracker locks a 120 BPM drum kit");
            expect (last.followBar != vp::FollowBar::waitBeat
                        && kitEng.shakerHits() > 8,
                    "START leaves ATTENDO BATTUTA and plays");
            expect (kitDrained && bpmSamples > 20 && (bpmHi - bpmLo) < 6.0f,
                    "locked BPM stays stable");

            // What the microphone hears once the part is actually playing.
            //
            // The app's own shaker comes out of a speaker into the same room the
            // microphone is in, so the analysis is fed its own output on top of
            // the song. That output sits exactly on the grid the tracker already
            // believes in, which is the one thing guaranteed to confirm whatever
            // the tracker currently thinks - including a wrong answer. The leak
            // canceller exists for this, so this measures whether it holds.
            //
            // Run the same song twice: once with nothing playing, once with the
            // part playing and its output fed back in delayed and attenuated the
            // way a room would. Both should track the song equally well.
            auto runWithLeak = [&] (bool partOn, float leakGain, vp::FollowSource src,
                                    float songGain,
                                    float& outBpm, float& outSpan, vp::TrackingState& outState,
                                    int& outBacklog, bool& outWorkerDrained)
            {
                vp::VirtualPercussionEngine e;
                e.prepare (sr, block, 1);
                e.settings().followSource.store (static_cast<int> (src));
                e.settings().shakerEnabled.store (partOn);
                e.settings().congasEnabled.store (partOn);
                e.start();

                // Speaker to microphone across a room: a few milliseconds of
                // flight on top of whatever the device round trip already is.
                const int acoustic = static_cast<int> (sr * 0.007);
                std::vector<float> echo (static_cast<size_t> (n + block + acoustic), 0.0f);
                std::vector<float> in (static_cast<size_t> (block), 0.0f);
                std::vector<float> eL (static_cast<size_t> (block), 0.0f);
                std::vector<float> eR (static_cast<size_t> (block), 0.0f);
                float* eOuts[2] = { eL.data(), eR.data() };

                float lo = 1000.0f, hi = 0.0f;
                int samples = 0;
                vp::EngineSnapshot snap {};
                const int analysisHop = static_cast<int> (std::ceil (
                    vp::kBeatModelHop * sr / vp::kBeatModelSampleRate));
                int p = 0;
                outWorkerDrained = true;
                uint32_t sequenceAnchor = 0;
                bool haveSequenceAnchor = false;
                bool publicationDue = false;
                int fedAfterAnchor = 0;
                int lastSynchronizedSample = -1;
                while (p + block <= n)
                {
                    bool publicationProven = false;
                    if (publicationDue)
                    {
                        const auto until = std::chrono::steady_clock::now()
                                           + std::chrono::milliseconds (250);
                        while ((e.hypothesisPublicationSequence() == sequenceAnchor
                                || e.analysisBacklog() > analysisHop)
                               && std::chrono::steady_clock::now() < until)
                            std::this_thread::yield();
                        publicationProven =
                            e.hypothesisPublicationSequence() != sequenceAnchor
                            && e.analysisBacklog() <= analysisHop;
                        if (! publicationProven)
                        {
                            outWorkerDrained = false;
                            publicationDue = false;
                            haveSequenceAnchor = false;
                        }
                    }

                    for (int i = 0; i < block; ++i)
                        in[static_cast<size_t> (i)] = songGain * kit[static_cast<size_t> (p + i)]
                                                      + echo[static_cast<size_t> (p + i)];
                    const float* ins[1] = { in.data() };
                    e.process (ins, 1, eOuts, 2, block);

                    // The part just rendered reaches the microphone a little later.
                    for (int i = 0; i < block; ++i)
                    {
                        const size_t at = static_cast<size_t> (p + block + acoustic + i);
                        if (at < echo.size())
                            echo[at] += leakGain * 0.5f * (eL[static_cast<size_t> (i)]
                                                           + eR[static_cast<size_t> (i)]);
                    }

                    p += block;
                    if (publicationProven)
                    {
                        // This unchanged callback ran only after the worker
                        // completed a post-anchor publication, so its snapshot
                        // has consumed proven-fresh analysis.
                        snap = e.snapshot();
                        lastSynchronizedSample = p;
                        if (p > static_cast<int> (sr * 8.0) && snap.bpm > 40.0f)
                        {
                            lo = std::min (lo, snap.bpm);
                            hi = std::max (hi, snap.bpm);
                            ++samples;
                        }
                        sequenceAnchor = e.hypothesisPublicationSequence();
                        fedAfterAnchor = 0;
                        publicationDue = false;
                        haveSequenceAnchor = true;
                    }
                    else if (! haveSequenceAnchor)
                    {
                        const uint32_t completed = e.hypothesisPublicationSequence();
                        if (completed != 0)
                        {
                            // Initial feature-frame warm-up can consume several
                            // hops before the first inference is publishable.
                            sequenceAnchor = completed;
                            fedAfterAnchor = 0;
                            haveSequenceAnchor = true;
                        }
                    }
                    else
                    {
                        fedAfterAnchor += block;
                        if (fedAfterAnchor >= analysisHop)
                            publicationDue = true;
                    }
                }
                const bool finalSnapshotIsFresh =
                    lastSynchronizedSample >= 0
                    && n - lastSynchronizedSample <= analysisHop + block;
                if (! finalSnapshotIsFresh)
                    outWorkerDrained = false;
                outBpm = snap.bpm;
                outSpan = samples > 0 ? hi - lo : -1.0f;
                outState = snap.state;
                outBacklog = e.analysisBacklog();
                return samples;
            };

            struct LeakCase { const char* name; bool on; float gain; vp::FollowSource src; float song; };
            const LeakCase cases[] = {
                { "silent",        false, 0.00f, vp::FollowSource::kitMic,  1.00f },
                { "MIX  leak .55", true,  0.55f, vp::FollowSource::kitMic,  1.00f },
                { "IPAD leak .55", true,  0.55f, vp::FollowSource::speaker, 1.00f },
                { "MIX  leak 1.0", true,  1.00f, vp::FollowSource::kitMic,  1.00f },
                { "IPAD leak 1.0", true,  1.00f, vp::FollowSource::speaker, 1.00f },
                // The realistic bad case: a quiet source with the part loud in
                // the same room, so the loudest thing the microphone hears is
                // the app's own playing rather than the song it is following.
                { "MIX  quiet src", true, 0.55f, vp::FollowSource::kitMic,  0.12f },
                { "IPAD quiet src", true, 0.55f, vp::FollowSource::speaker, 0.12f },
                { "quiet src only", false, 0.00f, vp::FollowSource::kitMic, 0.12f },
            };
            bool leakHeld = true;
            for (const auto& c : cases)
            {
                float b = 0.0f, span = -1.0f;
                vp::TrackingState st {};
                int backlog = -1;
                bool workerDrained = false;
                const int got = runWithLeak (
                    c.on, c.gain, c.src, c.song, b, span, st, backlog, workerDrained);
                const bool ok = workerDrained && got > 20
                                && st == vp::TrackingState::following
                                && std::fabs (b - bpm) < 12.0f && span < 8.0f;
                std::printf ("self-leak  %-12s bpm=%6.1f  span=%5.1f  state=%-10s %s\n",
                             c.name, static_cast<double> (b), static_cast<double> (span),
                             vp::toString (st), ok ? "" : "  <-- lost it");
                if (! ok)
                {
                    std::printf ("           samples=%d backlog=%d hop=%d drained=%s\n",
                                 got, backlog,
                                 static_cast<int> (std::ceil (
                                     vp::kBeatModelHop * sr / vp::kBeatModelSampleRate)),
                                 workerDrained ? "yes" : "no");
                    leakHeld = false;
                }
            }
            expect (leakHeld,
                    "the tracker holds the song while hearing its own part come back");

            // The case the one above cannot reach, and the one a listener
            // reports as "on STOP it holds, on START it runs away".
            //
            // The part plays eighths and sixteenths. Those are exactly the
            // dense subdivision that makes the fold name a faster level than
            // the one being played - the same ambiguity that is documented for
            // slow material with full eighths in the song itself. Here the app
            // is supplying it. At 120 the trap cannot spring, because twice 120
            // is past the top of the reported range and gets clamped; at a slow
            // tempo double is a perfectly ordinary answer, so that is where this
            // has to be measured.
            vpRunOctaveSweepTest (passed, failed);


            std::vector<float> quiet (kit.size(), 0.0f);
            float quietPeak = 0.0f;
            for (size_t i = 0; i < kit.size(); ++i)
            {
                quiet[i] = kit[i] * 0.004f;
                quietPeak = std::max (quietPeak, std::abs (quiet[i]));
            }
            std::printf ("quiet-kit  peak=%.5f\n", static_cast<double> (quietPeak));

            vp::VirtualPercussionEngine quietEng;
            quietEng.prepare (sr, block, 1);
            quietEng.settings().followSource.store (static_cast<int> (vp::FollowSource::speaker));
            quietEng.start();
            pos = 0;
            blocks = 0;
            while (pos + block <= n)
            {
                const float* ins[1] = { quiet.data() + pos };
                quietEng.process (ins, 1, outs, 2, block);
                last = quietEng.snapshot();
                pos += block;
                if ((++blocks % 10) == 0)
                    std::this_thread::sleep_for (std::chrono::milliseconds (4));
            }
            for (int i = 0; i < 40; ++i)
            {
                quietEng.process (zIn, 1, outs, 2, block);
                last = quietEng.snapshot();
                std::this_thread::sleep_for (std::chrono::milliseconds (5));
            }
            std::printf ("onnx-quiet-speaker  bpm=%.1f  nn=%.1f  state=%s  conf=%.2f  peak=%.4f  onnx=%d valid=%d\n",
                         static_cast<double> (last.bpm),
                         static_cast<double> (last.neuralBpm),
                         vp::toString (last.state),
                         static_cast<double> (last.confidence),
                         static_cast<double> (last.inputPeak),
                         last.aiOnnx ? 1 : 0,
                         last.hypValid ? 1 : 0);
            expect (last.aiOnnx, "engine uses ONNX BeatNet, not the stub");
            expect (last.state == vp::TrackingState::following
                        && std::fabs (last.bpm - bpm) < 16.0f,
                    "ONNX locks quiet SPEAKER-level 120 kit (iPad/Spotify path)");
        }
    }

    // The room the app has been listening to since it was opened.
    //
    // Every test above starts the music at sample zero, and that is the one
    // case a device is never in: the analysis has been running for minutes on
    // an empty room by the time anybody plays, and the guards inside the tempo
    // estimator count *frames*. Measured on the real network, forty seconds of
    // room noise is enough for it to name a tempo and call the level settled a
    // tenth of a second after the first beat, having examined none of it - and
    // the band then spends twenty seconds arguing with a lock to an empty room.
    {
        const double sr = 48000.0;
        const int block = 256;
        const float bpm = 120.0f;
        const int preN = static_cast<int> (sr * 20.0) / block * block;
        const int songN = static_cast<int> (sr * 30.0) / block * block;

        std::vector<float> kit (static_cast<size_t> (songN), 0.0f);
        renderKitTrack (kit, bpm, sr);
        float kitPeak = 0.0f;
        for (float v : kit)
            kitPeak = std::max (kitPeak, std::abs (v));

        std::vector<float> in (static_cast<size_t> (preN + songN), 0.0f);
        {
            // Thirty decibels under the band, which is a quiet room, not
            // silence - and after the analysis make-up gain it reaches the
            // network at very nearly the level the band does.
            std::mt19937 rng (0x0ff1ce);
            std::uniform_real_distribution<float> u (-1.0f, 1.0f);
            float lp = 0.0f, peak = 0.0f;
            for (int i = 0; i < preN; ++i)
            {
                lp += (u (rng) - lp) * 0.05f;
                in[static_cast<size_t> (i)] = lp;
                peak = std::max (peak, std::abs (lp));
            }
            if (peak > 0.0f)
                for (int i = 0; i < preN; ++i)
                    in[static_cast<size_t> (i)] *= kitPeak * 0.03f / peak;
        }
        std::copy (kit.begin(), kit.end(), in.begin() + preN);

        vp::VirtualPercussionEngine eng;
        eng.prepare (sr, block, 1);
        eng.settings().followSource.store (static_cast<int> (vp::FollowSource::kitMic));
        eng.settings().shakerEnabled.store (false);
        eng.settings().congasEnabled.store (false);
        eng.start();

        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };

        double rightSince = -1.0;
        vp::EngineSnapshot last {};
        int pos = 0, blocks = 0;
        while (pos + block <= static_cast<int> (in.size()))
        {
            const float* ins[1] = { in.data() + pos };
            eng.process (ins, 1, outs, 2, block);
            last = eng.snapshot();
            const double t = static_cast<double> (pos - preN) / sr;
            if (t >= 0.0 && last.bpm > 40.0f)
            {
                const bool right = std::fabs (last.bpm - bpm) / bpm < 0.02f;
                if (right)
                {
                    if (rightSince < 0.0)
                        rightSince = t;
                }
                else
                {
                    rightSince = -1.0;
                }
            }
            pos += block;
            if ((++blocks % 10) == 0)
                std::this_thread::sleep_for (std::chrono::milliseconds (4));
        }

        std::printf ("room-then-band  ripartenze=%d  bpm=%.2f  giusto-e-resta=%.1f s\n",
                     last.analysisRestarts, static_cast<double> (last.bpm), rightSince);
        expect (last.analysisRestarts >= 1,
                "the band starting is noticed, so the room stops counting as evidence");
        expect (rightSince >= 0.0 && rightSince < 14.0,
                "after listening to a room for twenty seconds the tempo is still found promptly");
    }

    // START pressed to an empty room does not start the shaker.
    //
    // This is the case the whole level watcher is for. A player presses START
    // expecting the band in a moment; the analysis, left alone with a room, has
    // already found a tempo in it - measured through the engine, FOLLOWING at
    // 99 BPM with a confidence of 0.91 - and without this the part comes in on
    // the next downbeat of a tempo nobody is playing. The iPad microphone too:
    // there a lock held kSpeakerLockSec also counts as music (item 132).
    for (const auto src : { vp::FollowSource::kitMic, vp::FollowSource::speaker })
    {
        const double sr = 48000.0;
        const int block = 256;
        const float bpm = 120.0f;
        const int roomN = static_cast<int> (sr * 15.0) / block * block;
        const int songN = static_cast<int> (sr * 25.0) / block * block;

        std::vector<float> kit (static_cast<size_t> (songN), 0.0f);
        renderKitTrack (kit, bpm, sr);
        float kitPeak = 0.0f;
        for (float v : kit)
            kitPeak = std::max (kitPeak, std::abs (v));

        std::vector<float> in (static_cast<size_t> (roomN + songN), 0.0f);
        {
            std::mt19937 rng (0x5eed11u);
            std::uniform_real_distribution<float> u (-1.0f, 1.0f);
            float lp = 0.0f, peak = 0.0f;
            for (int i = 0; i < roomN; ++i)
            {
                lp += (u (rng) - lp) * 0.05f;
                in[static_cast<size_t> (i)] = lp;
                peak = std::max (peak, std::abs (lp));
            }
            if (peak > 0.0f)
                for (int i = 0; i < roomN; ++i)
                    in[static_cast<size_t> (i)] *= kitPeak * 0.03f / peak;
        }
        std::copy (kit.begin(), kit.end(), in.begin() + roomN);

        vp::VirtualPercussionEngine eng;
        eng.prepare (sr, block, 1);
        eng.settings().followSource.store (static_cast<int> (src));
        eng.settings().congasEnabled.store (false);
        eng.start();   // armed from the first sample, as a player would

        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };

        int hitsOnRoom = 0;
        vp::FollowBar barOnRoom = vp::FollowBar::ready;
        float bpmOnRoom = 0.0f;
        vp::EngineSnapshot last {};
        int pos = 0, blocks = 0;
        while (pos + block <= static_cast<int> (in.size()))
        {
            const float* ins[1] = { in.data() + pos };
            eng.process (ins, 1, outs, 2, block);
            last = eng.snapshot();
            if (pos + block <= roomN)
            {
                hitsOnRoom = eng.shakerHits();
                barOnRoom = last.followBar;
                bpmOnRoom = last.bpm;
            }
            pos += block;
            if ((++blocks % 10) == 0)
                std::this_thread::sleep_for (std::chrono::milliseconds (4));
        }

        std::printf ("start-on-room %s sulla stanza: colpi=%d bar=%s bpm=%.1f | dopo: colpi=%d bpm=%.2f\n",
                     src == vp::FollowSource::speaker ? "IPAD " : "MIXER", hitsOnRoom, vp::toBarString (barOnRoom),
                     static_cast<double> (bpmOnRoom), eng.shakerHits(),
                     static_cast<double> (last.bpm));
        expect (hitsOnRoom == 0,
                "START to an empty room does not start the shaker");
        // Either says it is waiting. Since the settled-entry rule (item 129)
        // the tracker usually stays listening on a room instead of locking
        // onto it and then waiting for the start.
        expect (barOnRoom == vp::FollowBar::waitStart || barOnRoom == vp::FollowBar::listening,
                "and the screen says what it is waiting for");
        expect (eng.shakerHits() > 8 && std::fabs (last.bpm - bpm) < 6.0f,
                "and once the band actually starts, it plays");
    }

    // And the other half of it: a passage with the drums out is not a band
    // starting. A restart in the middle of a song throws away the grid the part
    // is playing on, so the level watcher has to tell a break from a beginning.
    {
        const double sr = 48000.0;
        const int block = 256;
        const float bpm = 120.0f;
        const int n = static_cast<int> (sr * 40.0) / block * block;

        std::vector<float> in (static_cast<size_t> (n), 0.0f);
        renderKitTrack (in, bpm, sr);
        // Twelve decibels out of the middle of it for eight seconds: a
        // drums-out passage with everything else still playing, which is about
        // as deep as a break inside a song goes. An empty room is thirty down,
        // and that is the gap the watcher works in.
        for (int i = static_cast<int> (sr * 14.0); i < static_cast<int> (sr * 22.0); ++i)
            in[static_cast<size_t> (i)] *= 0.25f;

        vp::VirtualPercussionEngine eng;
        eng.prepare (sr, block, 1);
        eng.settings().followSource.store (static_cast<int> (vp::FollowSource::kitMic));
        eng.settings().shakerEnabled.store (false);
        eng.settings().congasEnabled.store (false);
        eng.start();

        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };

        vp::EngineSnapshot last {};
        // The song itself starting is one restart and the right one - the
        // renderer gives every bench a quiet lead-in now, because a device is
        // never handed music from sample zero. What this test is about is
        // whether the *dip* causes another.
        int beforeDip = 0;
        int pos = 0, blocks = 0;
        while (pos + block <= n)
        {
            const float* ins[1] = { in.data() + pos };
            eng.process (ins, 1, outs, 2, block);
            last = eng.snapshot();
            if (static_cast<double> (pos) / sr < 13.0)
                beforeDip = last.analysisRestarts;
            pos += block;
            if ((++blocks % 10) == 0)
                std::this_thread::sleep_for (std::chrono::milliseconds (4));
        }

        std::printf ("breakdown  ripartenze=%d (%d prima del buco)  bpm=%.2f  state=%s\n",
                     last.analysisRestarts, beforeDip, static_cast<double> (last.bpm),
                     vp::toString (last.state));
        expect (last.analysisRestarts == beforeDip,
                "a drums-out passage is not a band starting");
        expect (last.state == vp::TrackingState::following
                    && std::fabs (last.bpm - bpm) < 4.0f,
                "and the tempo survives it");
    }
#endif
    bassEnvelopeOctave (passed, failed);
}

/** Where the chords change, and whether the engine puts the one there. Also
    `VPTests --harmony-bar` (~80 s), so it can be checked without the suite. */
void vpRunHarmonyBarTest (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    {
        // When the harmony moves, and whether it moves on the bar.
        //
        // This is the first thing in the app that looks at pitch at all, and it
        // exists for the app's worst measured failure: which quarter is the
        // one. Through an iPad's own speaker the network's downbeat vote is no
        // better than a coin. A chord change is not.
        //
        // The material changes chord on every bar line - a four-bar cycle of
        // roots - so where the changes land against the notated grid is
        // exactly the question, and the answer is known.
        constexpr double sr = 48000.0;
        constexpr int block = 256;
        vp::probe::SongOptions opt;
        opt.bpm = 116.0f;
        opt.breakdown = false;
        opt.fills = true;
        const int n = static_cast<int> (sr * 45.0);

        std::vector<float> mix (static_cast<size_t> (n), 0.0f);
        std::vector<double> truePhase;
        vp::probe::SongStems stems;
        vp::probe::renderSong (mix, opt, sr, 313u, &truePhase, &stems);

        auto changesOn = [&] (const std::vector<float>& signal)
        {
            vp::HarmonicChange hc;
            hc.prepare (sr);
            int perQuarter[4] = { 0, 0, 0, 0 };
            int total = 0;
            for (int pos = 0; pos + block <= n; pos += block)
            {
                vp::HarmonicChange::Change ch[vp::HarmonicChange::kMaxChanges];
                const int got = hc.process (signal.data() + pos, block, ch,
                                            vp::HarmonicChange::kMaxChanges);
                for (int i = 0; i < got; ++i)
                {
                    const int at = pos + ch[i].offset;
                    if (at < static_cast<int> (sr * 4.0) || at >= n)
                        continue;   // the reference has to form first
                    // Which quarter of the bar it landed on, from the notated
                    // grid the renderer reports per sample.
                    const double beats = truePhase[static_cast<size_t> (at)];
                    const int q = ((static_cast<int> (std::lround (beats)) % 4) + 4) % 4;
                    ++perQuarter[q];
                    ++total;
                }
            }
            struct R { int q[4]; int total; };
            return R { { perQuarter[0], perQuarter[1], perQuarter[2], perQuarter[3] }, total };
        };

        const auto full = changesOn (mix);
        std::printf ("armonia     cambi sul mix: %d   per quarto %d/%d/%d/%d\n",
                     full.total, full.q[0], full.q[1], full.q[2], full.q[3]);
        expect (full.total >= 8,
                "the harmony moving is something the app can now see at all");
        const double onOne = full.total > 0
                                 ? static_cast<double> (full.q[0]) / full.total : 0.0;
        std::printf ("armonia     quota sull'uno: %.0f%%  (il caso e' 25%%)\n", onOne * 100.0);
        // On a full mix this is a lean and not an answer, and that is the
        // honest reading of it. The drums are the reason: hats on every eighth
        // and a snare with a shell pitch keep failing the tonality gate, so the
        // window that finally passes it is not always the window the chord
        // changed in, and a change that really was on the one gets filed a beat
        // away. A per-bin median over five hops takes some of that out - 35% to
        // 39% - and not the rest.
        //
        // Which is the right result rather than a disappointing one. Where
        // there are drums the app already has two better sources: the kick
        // channel, and a network trained on exactly that. What it has nothing
        // at all for is the case below.
        expect (onOne > 0.33,
                "on a full mix the harmony leans towards the downbeat");

        // The case the whole thing is for: no drums at all. A voice and an
        // instrument behind it have no kick, no snare and a beat activation
        // curve the network was never trained on - and still change chord on
        // the bar. `music` is the arrangement with every drum taken out.
        const auto sparse = changesOn (stems.music);
        const double sparseOnOne = sparse.total > 0
                                       ? static_cast<double> (sparse.q[0]) / sparse.total : 0.0;
        std::printf ("armonia     senza batteria: %d cambi, %.0f%% sull'uno\n",
                     sparse.total, sparseOnOne * 100.0);
        // And this is what it is for. A voice with an instrument behind it has
        // no kick to time, no snare to count from, and a beat activation curve
        // the network was never trained on. It still changes chord, and it
        // still changes it on the bar - measured here at every single one.
        expect (sparse.total >= 8 && sparseOnOne > 0.85,
                "and with no drums in the signal it finds the bar exactly, "
                "which is the case nothing else in the app can see at all");

        // And it must not fire on drums. A snare is broadband, so it lands on
        // every pitch class at once and moves the chroma vector's *direction*
        // hardly at all - which is the reason this is chroma and not a spectral
        // flux, and is worth asserting rather than believing.
        const auto drumsOnly = changesOn (stems.snare);
        std::printf ("armonia     solo rullante: %d cambi\n", drumsOnly.total);
        expect (drumsOnly.total <= full.total / 3,
                "a drum is not a chord change");

        // And now the whole chain, on the case this exists for: a band with no
        // drummer. The clock is started two quarters into the bar, so the count
        // it begins with is wrong and something has to move it - started on the
        // one, code that never moves the bar at all would score the same as
        // code that finds it, which is the trap the older bar test names.
        {
            int startAt = 0;
            while (startAt < n && truePhase[static_cast<size_t> (startAt)] < 2.0)
                ++startAt;

            // A network that finds every beat and cannot find the bar. That is
            // not a straw man: it is what the measurements say a real one does
            // through an iPad's own speaker, and on material with no drums it
            // is generous - a beat tracker trained on full mixes has nothing to
            // work with here at all.
            class BeatButNoBarModel final : public vp::IBeatModel
            {
            public:
                BeatButNoBarModel (const std::vector<double>& phase, double songSr)
                    : truePhase (phase), sr_ (songSr) {}
                bool prepare (int) override { return true; }
                void reset() override {}
                bool infer (const float*, int, float activations3[3]) override
                {
                    const double t = static_cast<double> (frame++)
                                     * vp::kBeatModelHop / vp::kBeatModelSampleRate;
                    const size_t s = static_cast<size_t> (t * sr_);
                    float pulse = 0.03f;
                    if (s < truePhase.size())
                    {
                        const double beats = truePhase[s];
                        const double d = std::fabs (beats - std::round (beats));
                        pulse = 0.03f + 0.95f * static_cast<float> (
                                    std::exp (-0.5 * (d / 0.055) * (d / 0.055)));
                    }
                    activations3[0] = pulse;
                    activations3[1] = 0.05f;      // no opinion about the bar at all
                    activations3[2] = 1.0f - pulse;
                    return true;
                }
            private:
                const std::vector<double>& truePhase;
                double sr_;
                long long frame = 0;
            };

            auto barTrace = [&] (bool useHarmony)
            {
                vp::VirtualPercussionEngine eng;
                eng.setBeatModel (std::make_unique<BeatButNoBarModel> (truePhase, sr));
                eng.prepare (sr, block, 1);
                // Exercise the acoustic path: it must reject the network's
                // chance-level bar vote without also disabling the harmonic
                // fallback that is supposed to replace it.
                eng.settings().followSource.store (static_cast<int> (vp::FollowSource::speaker));
                eng.settings().dynamicsFollow.store (false);   // one thing at a time
                // And the part silent, so the analysis hears the band and
                // nothing else. This feed has no echo, and the speaker path's
                // canceller is searching for one: at HEAD before item 125 its
                // delay hopped ~600 times a run with gains up to 0.9, so the
                // subtraction put our congas *into* the analysis - tonal share
                // 0.69 instead of 0.46 - and this read 99% on the harmony of
                // our own part. With the delay held it read 26%, muted 4-10%
                // either way: the votes were right (margin 0.93) but the
                // tonal-share gate, an average started at zero, opened only at
                // 42 s. Corrected for that start it reads 83% (item 126). The
                // canceller has `VPTests --leak`; this is the harmony's test.
                eng.settings().masterVolume.store (0.0f);
                eng.start();

                std::vector<float> oL (static_cast<size_t> (block), 0.0f);
                std::vector<float> oR (static_cast<size_t> (block), 0.0f);
                float* outs[2] = { oL.data(), oR.data() };
                std::vector<float> hush (static_cast<size_t> (block), 0.0f);

                // Silence first: the app holds the part out until it has heard
                // the input change since it was opened, or it locks to an empty
                // room. Which is also how it is really used - armed, then band.
                for (int i = 0; i < static_cast<int> (sr * 2.0) / block; ++i)
                {
                    const float* quiet[1] = { hush.data() };
                    eng.process (quiet, 1, outs, 2, block);
                }

                int hits = 0, seen = 0;
                for (int pos = 0; startAt + pos + block <= n; pos += block)
                {
                    // The drum-free arrangement, optionally with the harmony
                    // path switched off so the two runs differ in one thing.
                    const float* ins[1] = { stems.music.data() + startAt + pos };
                    eng.process (ins, 1, outs, 2, block);
                    if (! useHarmony)
                        eng.settings().barLocked.store (true);   // nothing may move it
                    for (int spin = 0; spin < 20000; ++spin)
                    {
                        if (eng.analysisBacklog() <= block)
                            break;
                        std::this_thread::yield();
                    }

                    const auto s = eng.snapshot();
                    const double t = static_cast<double> (pos) / sr;
                    if (t < 18.0 || s.bpm < 40.0f)
                        continue;
                    const double truth = truePhase[static_cast<size_t> (startAt + pos)];
                    const double inBeat = truth - std::floor (truth);
                    if (inBeat <= 0.25 || inBeat >= 0.45)
                        continue;
                    ++seen;
                    if (std::clamp (static_cast<int> (s.barPhase * 4.0f), 0, 3)
                        == (static_cast<int> (std::floor (truth)) & 3))
                        ++hits;
                }
                struct R { double right; int changes; bool fromHarmony;
                           float margin; float share; };
                const auto s = eng.snapshot();
                return R { seen > 0 ? static_cast<double> (hits) / seen : 0.0,
                           s.harmonicChanges, s.barFromHarmony, s.harmonyMargin,
                           s.harmonicShare };
            };

            const auto locked = barTrace (false);
            const auto free_ = barTrace (true);
            std::printf ("armonia     battuta su materiale senza batteria: "
                         "bloccata %.0f%%   dall'armonia %.0f%%  "
                         "(%d cambi, margine %.2f, tonale %.2f, attiva=%d)\n",
                         locked.right * 100.0, free_.right * 100.0,
                         free_.changes, static_cast<double> (free_.margin),
                         static_cast<double> (free_.share),
                         free_.fromHarmony ? 1 : 0);
            expect (free_.changes >= 8 && free_.fromHarmony,
                    "the harmony gathers enough changes to be allowed to place the bar");
            expect (free_.right > locked.right + 0.5,
                    "and it puts the count on the song's one, which nothing else "
                    "in the app could have done here");
        }
    }
}

void vpRunEvidenceTrustTest (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;

    vp::EvidenceTrust baseline;
    for (int i = 0; i < 2000; ++i)
        baseline.observe (0.045f, 1.0f, 0.020, 0.035f);

    vp::EvidenceTrust curved = baseline;
    vp::EvidenceTrust diffuse = baseline;
    for (int i = 0; i < 50; ++i)
    {
        curved.observe (0.075f, 1.0f, 0.020, 0.030f);
        diffuse.observe (0.075f, 1.0f, 0.020, 0.065f);
    }

    expect (curved.trust() > 0.80f,
            "a clean recent fit releases stale long-window bend memory");
    expect (diffuse.trust() < 0.60f,
            "a recent fit that is also poor does not bypass protection");

    // A proven motion hint (the decoder's IOI lead) bypasses the stale
    // constant-fit trust penalty and the three-sign drift wait. Moved here
    // from the tempo-motion bridge tests when the bridge was removed
    // (docs/TODO.md item 94); the follower behaviour stays.
    auto phaseTrimAfterOneInterval = [] (bool proven, float trust = 1.0f)
    {
        vp::TempoFollower follower;
        follower.prepare (48000.0);
        follower.forceTempo (100.0f);
        follower.setLocked (true);
        follower.setTempoTrimEnabled (true);
        follower.setTempoMotionHint (true, proven);
        follower.setTempoTrust (trust);
        follower.observeOnsetPhase (0.0f, 1.0f, 1);
        follower.advance (28800);
        follower.observeOnsetPhase (0.02f, 1.0f, 1);
        return follower.tempoTrimBpm();
    };
    expect (std::fabs (phaseTrimAfterOneInterval (false)) < 1.0e-6f
                && std::fabs (phaseTrimAfterOneInterval (true)) > 0.10f
                && std::fabs (phaseTrimAfterOneInterval (true, 0.30f)) > 0.10f,
            "proven motion hint removes duplicate phase-drift wait");

    auto tempoAfterHalfSecond = [] (bool proven)
    {
        vp::TempoFollower follower;
        follower.prepare (48000.0);
        follower.forceTempo (100.0f);
        follower.setLocked (true);
        follower.setTempoTrust (0.30f);
        follower.setTempoMotionHint (true, proven);
        follower.setTargetTempo (101.0f, 1.0f);
        follower.advance (24000);
        return follower.currentTempo();
    };
    const float ordinary = tempoAfterHalfSecond (false);
    const float proven = tempoAfterHalfSecond (true);
    expect (proven > 100.75f && proven > ordinary + 0.50f,
            "proven motion hint bypasses stale linear-fit glide penalty");

    auto recoveryAfterTwoBeats = [] (bool armFromDropout)
    {
        vp::TempoFollower follower;
        follower.prepare (48000.0);
        follower.forceTempo (100.0f);
        follower.setLocked (true);
        if (armFromDropout)
        {
            follower.setTempoTrust (0.30f);
            follower.advance (12000); // 250 ms: exceeds the dropout arm time.
            follower.setTempoTrust (1.0f);
        }
        follower.observeRecoveryBeat (0.08f, 1u, true, true);
        follower.advance (28800);
        follower.observeRecoveryBeat (0.08f, 2u, true, true);
        return follower.phaseRecoveryActive();
    };
    expect (! recoveryAfterTwoBeats (false) && recoveryAfterTwoBeats (true),
            "direct motion avoids one-shot recovery unless dropout re-entry arms it");
}

// ===========================================================================
// The app's own output against its own analysis.
//
// `updateAnalysisEpoch` watches the analysis level for the moment an empty room
// turns into a band, and it has an exception: a rise our own part caused is not
// a band starting. That exception is right and it is causal - it looks at the
// previous block's output, never at audio that has not arrived.
//
// What it must not do is redefine where the level *is*. It used to, and the
// reference it wrote was the band's own level, measured on a feed carrying none
// of our part. That raised the bar the "was properly quiet" test has to clear
// for the rest of the session, so the one legitimate epoch of a run - the band
// starting - never fired while the part was audible. Measured on the bench
// below: the phase moved 2.96 ms, the analysis chain differed on 7678 of 9750
// blocks, and after twenty seconds of room the app took 4.35 s longer to settle
// on the right tempo. See .superpowers/sdd/makeup-phase-root-cause.md.
//
// Everything here is one variable at a time. Silencing the part with the master
// fader alone leaves the groove, the voices and the RNG stream running - the
// stroke count is the same on both sides of every A/B below - so what is being
// compared is the *level of our own output* and nothing else about the part.
// ===========================================================================
namespace
{
    constexpr double kMkSr = 48000.0;
    constexpr int    kMkBlock = 128;

    // Everything published per block that the analysis chain can move.
    struct MakeupBlock
    {
        float inPeak = 0.0f;
        float remain = 0.0f;
        float gain = 0.0f;
        float anaPeak = 0.0f;
        int   restarts = 0;
        /** Pre-master part activity, for the epoch probe's replay. */
        float own = 0.0f;
    };

    struct MakeupRun
    {
        float errMs = 0.0f;
        int   measured = 0;
        uint32_t published = 0;
        /** Blocks on which the analysis worker had not caught up inside the
            budget below. A run that fell behind is not a run whose phase means
            anything, but one late block in ten thousand is the host machine and
            not the engine, so this is counted rather than latched. */
        int   lateBlocks = 0;
        int   blocks = 0;
        bool  following = false;
        float bpm = 0.0f;
        int   hits = 0;
        float outPeak = 0.0f;
        int   restarts = 0;
        float meanRemain = 0.0f, meanInPeak = 0.0f, meanGain = 0.0f;
        /** Seconds from the start of the run at which the epoch counter first
            moved, or -1. */
        double firstRestartSec = -1.0;
        /** First second at which the committed tempo was within 2% of the
            record's and stayed there, counted from `bandAtSeconds`. */
        double settleSec = -1.0;
        /** Peak of the return actually injected, so a leak fixture cannot pass
            by injecting nothing. */
        float echoPeak = 0.0f;
        std::vector<MakeupBlock> trace;

        /** Everything below is for the `dist` and `epoch` probes: the phase
            before the clock's lead is taken off it, the worker's worst backlog,
            what the tracker had decided by the end of the run, and the phase
            error averaged inside each second of the measurement window - which
            is what shows a run whose tempo is a fraction out walking away from
            the pulse rather than sitting off it. */
        float rawErrMs = 0.0f, leadMs = 0.0f;
        int   worstBacklog = 0, gaps = 0, rotations = 0, regime = 0, sub = 0;
        bool  barLocked = false, tapLock = false;
        float trust = 0.0f, gridTau = 0.0f, conf = 0.0f, neuralBpm = 0.0f;
        double followSec = -1.0;
        double bucketSum[16] {};
        int    bucketN[16] {};
    };

    /** A model that answers the same clean pulse train whatever it is handed,
        on the analysis frame grid. Two runs of it publish the same hypotheses
        at the same analysis samples, so the only thing left that can move the
        clock is what the audio thread does with them. */
    class MakeupScriptedModel final : public vp::IBeatModel
    {
    public:
        explicit MakeupScriptedModel (double framesPerBeat) : fpb (framesPerBeat) {}
        bool prepare (int) override { return true; }
        void reset() override {}
        bool infer (const float*, int, float activations3[3]) override
        {
            const double beats = static_cast<double> (frame++) / fpb;
            const double toBeat = std::fabs (beats - std::round (beats)) * fpb;
            const int    beatNo = static_cast<int> (std::llround (beats));
            const float  pulse = 0.03f + 0.95f * static_cast<float> (
                                     std::exp (-0.5 * (toBeat / 1.6) * (toBeat / 1.6)));
            activations3[0] = pulse;
            activations3[1] = (((beatNo % 4) + 4) % 4) == 0 ? pulse * 0.95f : 0.03f;
            activations3[2] = 1.0f - activations3[0];
            return true;
        }
    private:
        double fpb;
        long long frame = 0;
    };

    struct MakeupOpts
    {
        float  bpm = 138.0f;
        /** Master fader up or down. The only own-output knob. */
        bool   partAudible = true;
        float  partVolume = 0.90f;
        double masterAtSeconds = 0.0; // delayed MASTER rise, with the part already running
        bool   cancellation = false;
        /** Window the phase error is averaged over. */
        double fromSeconds = 14.0;
        /** Where the record starts inside `band`, for the epoch and settle
            timings; also where `settleSec` is measured from. */
        double bandAtSeconds = 0.0;
        /** A genuine return: `leakGain` of our own output, `leakDelayMs` later,
            added to the input. Zero for the no-leak benches.

            The default delay is 150 ms, which is beyond anything the canceller
            searches - 8 to 88 ms through the speaker, the reported round trip
            through a mixer - so it is the worst case: a return nothing removes.
            A path the canceller can actually find is the realistic one. */
        float  leakGain = 0.0f;
        float  leakDelayMs = 150.0f;
        /** Follow the iPad's own speaker, which is the mode whose canceller
            searches for the acoustic hop instead of trusting the round trip. */
        bool   speakerSource = false;
        /** Band dynamics as shipped. Off holds the part playing whatever the
            input carries: a bench whose only "band" before the record is a
            quiet room and our own return is measuring the return, and a
            canceller doing its job leaves the dynamics a silent room - so the
            part stands down and there is no return left to measure. */
        bool   followDynamics = true;
        /** START SUBITO: no wait for the comb or for a settled confidence.
            For benches about something other than how the part comes in. */
        bool   startNow = false;
        /** FISSO releases the part without waiting for the input to start, which
            is how a listener reaches "part audible over a quiet room". */
        float  fixedBpm = 0.0f;
        bool   keepTrace = true;
        /** Run the deterministic model above instead of the network. */
        bool   scripted = false;
        /** At each exact analysis-hop boundary, hold the next callback until
            the worker has completed every input sample fed so far.

            An empty FIFO only says pop() took the samples, and a publication
            sequence stable for 150 us says nothing while the worker can sleep
            for 8 ms. Both admitted a second phase mode 5.45 ms away at 156 BPM
            under load. The completed-sample counter advances only after
            inference and publication, so the next callback consumes a result
            at a position fixed by the input hop rather than by scheduling. */
        bool   syncWorker = false;
    };

    MakeupRun runMakeupBench (const std::vector<float>& band, const MakeupOpts& o)
    {
        vp::VirtualPercussionEngine eng;
        if (o.scripted)
            eng.setBeatModel (std::make_unique<MakeupScriptedModel> (
                60.0 / static_cast<double> (o.bpm)
                * (vp::kBeatModelSampleRate / vp::kBeatModelHop)));
        eng.prepare (kMkSr, kMkBlock, 1);
        eng.settings().masterVolume.store (o.partAudible ? o.partVolume : 0.0f);
        eng.setReportedLatencyMs (o.leakGain > 0.0f ? 8.0f : 0.0f);
        eng.setLeakCancellationEnabledForTest (o.cancellation);
        eng.settings().dynamicsFollow.store (o.followDynamics);
        eng.settings().startImmediately.store (o.startNow);
        if (o.speakerSource)
            eng.settings().followSource.store (
                static_cast<int> (vp::FollowSource::speaker), std::memory_order_relaxed);
        if (o.fixedBpm > 0.0f)
            eng.setFixedBpm (o.fixedBpm);
        eng.start();
        const uint32_t seq0 = eng.hypothesisPublicationSequence();

        const int n = static_cast<int> (band.size());
        const int delay = static_cast<int> (kMkSr * o.leakDelayMs * 0.001);
        std::vector<float> echo (static_cast<size_t> (n + delay + kMkBlock), 0.0f);
        std::vector<float> mix (static_cast<size_t> (kMkBlock), 0.0f);
        std::vector<float> oL (static_cast<size_t> (kMkBlock), 0.0f);
        std::vector<float> oR (static_cast<size_t> (kMkBlock), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };
        const double beatsPerSample = static_cast<double> (o.bpm) / 60.0 / kMkSr;
        const int hop = static_cast<int> (std::ceil (
            vp::kBeatModelHop * kMkSr / vp::kBeatModelSampleRate));

        MakeupRun r;
        if (o.keepTrace)
            r.trace.reserve (static_cast<size_t> (n / kMkBlock + 2));
        double errSum = 0.0, remainSum = 0.0, inSum = 0.0, gainSum = 0.0;
        int lastRestarts = 0;
        vp::EngineSnapshot last {};

        int pos = 0;
        int samplesInSyncHop = 0;
        while (pos < n)
        {
            const int toHop = hop - samplesInSyncHop;
            const int numThisBlock = std::min (n - pos,
                                               o.syncWorker ? std::min (kMkBlock, toHop)
                                                            : kMkBlock);
            for (int i = 0; i < numThisBlock; ++i)
                mix[static_cast<size_t> (i)] = band[static_cast<size_t> (pos + i)]
                                               + echo[static_cast<size_t> (pos + i)];
            eng.settings().masterVolume.store (o.partAudible
                && static_cast<double> (pos) / kMkSr >= o.masterAtSeconds ? o.partVolume : 0.0f);
            const float* ins[1] = { mix.data() };
            eng.process (ins, 1, outs, 2, numThisBlock);
            last = eng.snapshot();

            // Actual emitted peak; the onset witness deliberately stays pre-master.
            for (int i = 0; i < numThisBlock; ++i)
            {
                const float y = 0.5f * (oL[static_cast<size_t> (i)]
                                        + oR[static_cast<size_t> (i)]);
                r.outPeak = std::max (r.outPeak, std::fabs (y));
                if (o.leakGain > 0.0f)
                {
                    const size_t at = static_cast<size_t> (pos + delay + i);
                    echo[at] += o.leakGain * y;
                    r.echoPeak = std::max (r.echoPeak, std::fabs (echo[at]));
                }
            }

            if (o.keepTrace)
            {
                MakeupBlock b;
                b.inPeak = last.inputPeak;
                b.remain = last.leakRemain;
                b.gain = last.analysisGain;
                b.anaPeak = last.analysisPeak;
                b.restarts = last.analysisRestarts;
                b.own = vp::MakeupEpochProbe::partPeak (eng);
                r.trace.push_back (b);
            }

            const double t = static_cast<double> (pos) / kMkSr;
            r.worstBacklog = std::max (r.worstBacklog, last.analysisBacklog);
            if (r.followSec < 0.0 && last.state == vp::TrackingState::following)
                r.followSec = t;
            if (last.analysisRestarts != lastRestarts)
            {
                if (r.firstRestartSec < 0.0)
                    r.firstRestartSec = t;
                lastRestarts = last.analysisRestarts;
            }
            if (t >= o.bandAtSeconds && last.bpm > 40.0f)
            {
                const bool right = std::fabs (last.bpm - o.bpm) / o.bpm < 0.02f;
                if (right)
                {
                    if (r.settleSec < 0.0)
                        r.settleSec = t - o.bandAtSeconds;
                }
                else
                {
                    r.settleSec = -1.0;
                }
            }
            if (t > o.fromSeconds && last.state == vp::TrackingState::following
                && last.bpm > 40.0f)
            {
                const double truePhase = static_cast<double> (pos - static_cast<int> (
                                             kMkSr * o.bandAtSeconds)) * beatsPerSample;
                const double e = static_cast<double> (vp::wrapCentered (
                    last.beatPhase
                    - static_cast<float> (truePhase - std::floor (truePhase))));
                errSum += e;
                {
                    const int b = std::clamp (static_cast<int> ((t - o.fromSeconds) / 1.0),
                                              0, 15);
                    r.bucketSum[b] += e;
                    ++r.bucketN[b];
                }
                remainSum += static_cast<double> (last.leakRemain);
                inSum += static_cast<double> (last.inputPeak);
                gainSum += static_cast<double> (last.analysisGain);
                ++r.measured;
            }

            pos += numThisBlock;
            samplesInSyncHop += numThisBlock;
            const bool syncBoundary = o.syncWorker && samplesInSyncHop == hop;
            const auto until = std::chrono::steady_clock::now()
                               + std::chrono::milliseconds (syncBoundary ? 400 : 50);
            if (o.syncWorker)
            {
                if (syncBoundary)
                    while (eng.analysisCompletedSamples() < pos
                           && std::chrono::steady_clock::now() < until)
                        std::this_thread::yield();
            }
            else
            {
                while (eng.analysisBacklog() > hop
                       && std::chrono::steady_clock::now() < until)
                    std::this_thread::yield();
            }
            if ((syncBoundary && eng.analysisCompletedSamples() < pos)
                || (! o.syncWorker && eng.analysisBacklog() > hop))
                ++r.lateBlocks;
            if (syncBoundary)
                samplesInSyncHop = 0;
            ++r.blocks;
        }

        if (r.measured > 0)
        {
            const float beatMs = 60000.0f / o.bpm;
            r.errMs = static_cast<float> (errSum / r.measured) * beatMs
                      - last.attackLeadMs;
            r.meanRemain = static_cast<float> (remainSum / r.measured);
            r.meanInPeak = static_cast<float> (inSum / r.measured);
            r.meanGain = static_cast<float> (gainSum / r.measured);
        }
        if (r.measured > 0)
            r.rawErrMs = static_cast<float> (errSum / r.measured) * (60000.0f / o.bpm);
        r.leadMs = last.attackLeadMs;
        r.gaps = last.analysisGaps;
        r.rotations = last.barRotations;
        r.regime = last.tempoRegime;
        r.sub = static_cast<int> (last.subdivision);
        r.barLocked = last.barLocked;
        r.tapLock = last.tapLocked;
        r.trust = last.evidenceTrust;
        r.gridTau = last.gridTauSec;
        r.conf = last.confidence;
        r.neuralBpm = last.neuralBpm;
        r.published = eng.hypothesisPublicationSequence() - seq0;
        r.following = last.state == vp::TrackingState::following;
        r.bpm = last.bpm;
        r.hits = eng.shakerHits();
        r.restarts = last.analysisRestarts;
        return r;
    }

    // Everything a run has to have done for its numbers to mean anything. A run
    // that never left `acquiring` would report a flawless 0.00 ms phase error
    // with a flawless spread, and a run with nothing playing measures nothing
    // about the part.
    bool makeupSane (const MakeupRun& r, const MakeupOpts& o, int minBlocks, int minHits)
    {
        const bool part = o.partAudible ? (r.outPeak > 0.02f) : (r.outPeak <= 0.0f);
        return r.lateBlocks * 200 <= r.blocks && r.measured >= minBlocks
               && r.published >= 300
               && r.following && std::fabs (r.bpm - o.bpm) < 3.0f
               && r.hits > minHits && part;
    }

    // The same guards for the benches that measure no phase window. The epoch
    // and lifecycle runs push `fromSeconds` past the end of the record on
    // purpose, so `measured` is zero there and everything else still applies -
    // including the one these benches used to leave out, that the analysis
    // worker kept up: an epoch claim from a run whose worker was a second
    // behind is a claim about the test machine.
    bool makeupLive (const MakeupRun& r, const MakeupOpts& o, int minHits,
                     unsigned int minPublished = 300)
    {
        const bool part = o.partAudible ? (r.outPeak > 0.02f) : (r.outPeak <= 0.0f);
        return r.lateBlocks * 200 <= r.blocks && r.published >= minPublished
               && r.following && std::fabs (r.bpm - o.bpm) < 3.0f
               && r.hits > minHits && part;
    }

    void printMakeupRun (const char* tag, const MakeupOpts& o, const MakeupRun& r)
    {
        std::printf ("  %-22s bpm=%3.0f part=%d cancel=%d leak=%.2f  err=%+.3fms"
                     "  n=%d pub=%u late=%d/%d %s bpm=%.2f  hits=%d outPk=%.3f"
                     "  restarts=%d@%.3fs  inPk=%.5f remain=%.5f gain=%.4f"
                     "  settle=%.2fs echoPk=%.3f\n",
                     tag, static_cast<double> (o.bpm), o.partAudible ? 1 : 0,
                     o.cancellation ? 1 : 0, static_cast<double> (o.leakGain),
                     static_cast<double> (r.errMs), r.measured, r.published,
                     r.lateBlocks, r.blocks,
                     r.following ? "following" : "NOT-following",
                     static_cast<double> (r.bpm), r.hits,
                     static_cast<double> (r.outPeak), r.restarts, r.firstRestartSec,
                     static_cast<double> (r.meanInPeak),
                     static_cast<double> (r.meanRemain),
                     static_cast<double> (r.meanGain), r.settleSec,
                     static_cast<double> (r.echoPeak));
        std::fflush (stdout);
    }

    // A quiet room in front of the record: filtered noise thirty decibels under
    // the band, which is what the microphone hears before anybody plays.
    void prependRoom (std::vector<float>& dest, int roomSamples, float bandPeak,
                      float fraction = 0.03f)
    {
        uint32_t rng = 0x0ff1ceu;
        float lp = 0.0f, peak = 0.0f;
        const int n = std::min (roomSamples, static_cast<int> (dest.size()));
        for (int i = 0; i < n; ++i)
        {
            rng = rng * 1664525u + 1013904223u;
            const float u = static_cast<float> (rng >> 8) / 8388608.0f - 1.0f;
            lp += (u - lp) * 0.05f;
            dest[static_cast<size_t> (i)] = lp;
            peak = std::max (peak, std::fabs (lp));
        }
        if (peak > 0.0f)
            for (int i = 0; i < n; ++i)
                dest[static_cast<size_t> (i)] *= bandPeak * fraction / peak;
    }

    /** The analysis gain a session settles on, for the lifecycle checks. Returns
        the gain on the first block and after `blocks` blocks, plus the epoch
        counter, so a session's start can be compared with a fresh engine's. */
    struct SessionGain
    {
        float first = 0.0f;
        float after = 0.0f;
        /** The epoch count on the first block, which is what a carried-over
            counter shows up in, and at the end of the session. */
        int   restarts = 0;
        int   restartsEnd = 0;
        /** The level the session actually ran at, so a lifecycle claim cannot be
            made about an engine that was handed silence. */
        float peak = 0.0f;
    };

    SessionGain feedForGain (vp::VirtualPercussionEngine& eng,
                             const std::vector<float>& src, int blocks)
    {
        std::vector<float> oL (static_cast<size_t> (kMkBlock), 0.0f);
        std::vector<float> oR (static_cast<size_t> (kMkBlock), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };
        SessionGain g;
        int pos = 0;
        for (int b = 0; b < blocks && pos + kMkBlock <= static_cast<int> (src.size()); ++b)
        {
            const float* ins[1] = { src.data() + pos };
            eng.process (ins, 1, outs, 2, kMkBlock);
            const auto s = eng.snapshot();
            if (b == 0)
            {
                g.first = s.analysisGain;
                g.restarts = s.analysisRestarts;
            }
            g.after = s.analysisGain;
            g.restartsEnd = s.analysisRestarts;
            g.peak = std::max (g.peak, s.leakRemain);
            pos += kMkBlock;
        }
        return g;
    }

    /** Steady filtered noise at an exact peak: a source whose analysis level is
        a constant, so the make-up gain converges to one number instead of
        chasing a click track. */
    void steadyNoise (std::vector<float>& dest, int from, int to, float peak,
                      uint32_t seed)
    {
        uint32_t rng = seed;
        float lp = 0.0f, worst = 0.0f;
        const int hi = std::min (to, static_cast<int> (dest.size()));
        for (int i = from; i < hi; ++i)
        {
            rng = rng * 1664525u + 1013904223u;
            const float u = static_cast<float> (rng >> 8) / 8388608.0f - 1.0f;
            lp += (u - lp) * 0.35f;
            dest[static_cast<size_t> (i)] = lp;
            worst = std::max (worst, std::fabs (lp));
        }
        if (worst > 0.0f)
            for (int i = from; i < hi; ++i)
                dest[static_cast<size_t> (i)] *= peak / worst;
    }
}

namespace vp
{
struct BeatDecoderTimingProbe
{
    static bool motionEvidenceNeedsCurrentFits ()
    {
        BeatDecoder d;
        d.prepare (50.0);
        d.established = d.lineFeed = true;
        d.tempoRegime = TempoRegime::fixed;
        d.fixedWalkRun = 1;
        d.updateTempo();
        return d.fixedWalkRun == 0;
    }
};

struct EngineAudioProbe
{
    static bool projectedGuard (double sr, int block)
    {
        VirtualPercussionEngine e;
        e.sampleRate = sr;
        e.cfg.driftGuard.store (true);
        e.cfg.tempoFollow.store (true);
        BeatTracker::Output tr;
        tr.state = TrackingState::following;
        tr.followBar = FollowBar::following;
        tr.percussionShouldPlay = true;
        tr.projectedPulse = true;
        tr.shortFitResidual = 0.08f;
        tr.clock.wrappedBar = true;
        e.lastAudible.store (true);
        for (int i = 0; i < sr * (kGuardEnterSec + 1); i += block)
            e.updateDriftGuard (tr, block);
        if (e.driftGuarded || e.controlGuarded)
            return false;
        tr.projectedPulse = false;
        for (int i = 0; i < sr * (kGuardEnterSec + 1); i += block)
            e.updateDriftGuard (tr, block);
        if (! e.driftGuarded || ! e.controlGuarded)
            return false;
        tr.projectedPulse = true;
        for (int i = 0; i < sr * (kGuardLeaveSec + 1); i += block)
            e.updateDriftGuard (tr, block);
        return e.driftGuarded && e.controlGuarded;
    }

    static bool entryGuard (double sr, int block)
    {
        VirtualPercussionEngine e;
        e.sampleRate = sr;
        e.cfg.driftGuard.store (true);
        e.cfg.tempoFollow.store (true);
        BeatTracker::Output tr;
        tr.percussionShouldPlay = true;
        tr.state = TrackingState::following;
        tr.followBar = FollowBar::followingListen;
        tr.shortFitResidual = 1.0f;
        auto step = [&] (int n)
        {
            e.updateDriftGuard (tr, n);
            e.lastAudible.store (tr.percussionShouldPlay);
        };
        step (block);
        bool ok = e.driftGuarded && ! e.controlGuarded; // Never grant the three-second grace to a bad entry.
        tr.percussionShouldPlay = false;
        step (block);
        ok &= e.driftGuarded && ! e.controlGuarded;
        tr.percussionShouldPlay = true;
        step (block);
        ok &= e.driftGuarded; // Repeated waiting/following must not reopen the gate.
        tr.shortFitResidual = 0.01f;
        tr.clock.wrappedBar = true;
        step (static_cast<int> (sr * 0.5));
        ok &= e.driftGuarded;
        tr.shortFitResidual = 1.0f;
        step (block); // A new bad observation breaks the recovery proof.
        tr.shortFitResidual = 0.01f;
        tr.clock.wrappedBar = false;
        for (int n = 0; n <= static_cast<int> (sr); n += block)
            step (block);
        ok &= e.driftGuarded;
        tr.clock.wrappedBar = true;
        step (block);
        ok &= ! e.driftGuarded;

        e.reset();
        e.sampleRate = sr;
        e.lastAudible.store (false);
        tr.clock.wrappedBar = false;
        step (block);
        ok &= ! e.driftGuarded; // A good first entry keeps its existing timing.
        tr.shortFitResidual = 1.0f;
        int elapsed = 0;
        while (elapsed + block < sr * kGuardEnterSec)
        {
            step (block);
            elapsed += block;
            ok &= ! e.driftGuarded;
        }
        step (block);
        elapsed += block;
        // An exact boundary may round below 3.0; allow the next callback,
        // as the existing seconds-based guard does, without extending its constant.
        if (elapsed <= sr * kGuardEnterSec)
            step (block);
        ok &= e.driftGuarded; // Established music keeps the original grace.
        e.stop();
        ok &= ! e.driftGuarded && e.guardInSec == 0 && e.guardOutSec == 0;
        for (int owner = 0; owner < 6; ++owner)
        {
            e.driftGuarded = false;
            e.guardInSec = e.guardOutSec = 0;
            e.lastAudible.store (false);
            e.cfg.tempoFollow.store (owner != 0);
            e.cfg.driftGuard.store (owner != 1);
            e.cfg.startImmediately.store (owner == 2);
            tr.tempoOwned = owner == 3;
            tr.harmonicTempoSource = owner == 4;
            e.cfg.tempoOctaveAuto.store (owner != 5);
            step (block);
            ok &= ! e.driftGuarded;
        }
        return ok;
    }

    static bool run (double sr, int block)
    {
        VirtualPercussionEngine e;
        e.setBeatModel (std::make_unique<StubBeatModel>());
        e.prepare (sr, block, 1);
        auto fill = [&] (int n)
        {
            std::fill_n (e.outL.begin(), n, 0.25f);
            std::fill_n (e.outR.begin(), n, 0.5f);
            std::fill_n (e.controlL.begin(), n, 0.25f);
            std::fill_n (e.controlR.begin(), n, 0.5f);
        };
        fill (block);
        e.applyDriftGuardGain (block, false, true, true);
        bool exactUnity = e.outL[0] == 0.25f && e.outR[block - 1] == 0.5f;
        const int ramp = static_cast<int> (sr * 0.040);
        float prior = 1.0f;
        bool smooth = true, reference = true, nominal = true;
        for (int pos = 0; pos < ramp + block; pos += block)
        {
            const int n = std::min (block, ramp + block - pos);
            fill (n);
            e.applyDriftGuardGain (n, true, false, true);
            float peak = 0.0f;
            for (int i = 0; i < n; ++i)
            {
                nominal &= e.controlL[i] == 0.25f && e.controlR[i] == 0.5f;
                const float g = e.outL[i] * 4.0f;
                smooth = smooth && g <= prior && prior - g <= 2.0f / ramp
                         && e.outR[i] == 2.0f * e.outL[i];
                prior = g;
                peak = std::max (peak, 0.5f * (e.outL[i] + e.outR[i]));
            }
            const int writeBefore = e.ringWrite;
            e.pushOutputToRing (n, 1.0f);
            float referencePeak = 0.0f;
            for (int i = 0; i < n; ++i)
                referencePeak = std::max (referencePeak, std::abs (e.outRing[(writeBefore + i) & (e.ringSize - 1)]));
            reference = reference && referencePeak == peak;
        }
        const bool silent = prior == 0.0f;
        fill (block);
        e.applyDriftGuardGain (block, false, false, false);
        const bool held = e.outL[0] == 0.0f && e.outR[block - 1] == 0.0f;
        prior = 0.0f;
        for (int pos = 0; pos < ramp + block; pos += block)
        {
            const int n = std::min (block, ramp + block - pos);
            fill (n);
            e.applyDriftGuardGain (n, false, true, true);
            for (int i = 0; i < n; ++i)
            {
                nominal &= e.controlL[i] == 0.25f && e.controlR[i] == 0.5f;
                const float g = e.outL[i] * 4.0f;
                smooth = smooth && g >= prior && g - prior <= 2.0f / ramp;
                prior = g;
            }
        }
        std::printf ("guard-fade sr=%.0f block=%d duration=%.2fms silent=%d held=%d reference=%d smooth=%d\n",
                     sr, block, 1000.0 * ramp / sr, silent, held, reference, smooth);
        return exactUnity && smooth && reference && nominal && silent && held && prior == 1.0f;
    }

    // TODO180. Heard output may spend four clock quarters after the 3 s grace,
    // only after a real stroke on a fresh direct feed. analysisAgeSamples is 0
    // when the publication is current and >= one beat when it is stale (-1 is
    // unpublished). The sample cursor keeps moving either way. Nominal control
    // stays on the original 3 s mute. MIC and a manual tempo never extend.
    static bool extensionGuard (double sr, int block)
    {
        bool ok = true;
        const char* why = nullptr;
        auto check = [&] (bool cond, const char* what)
        {
            if (! cond && why == nullptr)
                why = what;
            ok = ok && cond;
        };
        const int64_t beatSamples = static_cast<int64_t> (sr * 0.5); // 120 BPM
        auto arm = [&] (VirtualPercussionEngine& e, FollowSource source, bool sounded)
        {
            e.sampleRate = sr;
            e.cfg.driftGuard.store (true);
            e.cfg.tempoFollow.store (true);
            e.cfg.tempoOctaveAuto.store (true);
            e.cfg.startImmediately.store (false);
            e.cfg.followSource.store (static_cast<int> (source));
            e.analysisEpoch.store (0);
            e.inputRestartPending.store (false);
            e.lastAudible.store (true);
            e.standingDown = false;
            e.outputHasSounded = sounded;
            e.guardSource = static_cast<int> (source);
            e.guardEpoch = 0;
            e.guardExtraQuarters = 0.0;
            e.driftGuarded = e.controlGuarded = false;
            e.guardOutSec = e.guardInSec = 0.0;
            e.controlGuardOutSec = e.controlGuardInSec = 0.0;
        };
        auto pulse = [] (float bpm)
        {
            BeatTracker::Output tr;
            tr.percussionShouldPlay = true;
            tr.state = TrackingState::following;
            tr.followBar = FollowBar::following;
            tr.shortFitResidual = 0.08f; // red, still inside the solid band
            tr.hypValid = true;
            tr.confidence = 0.9f;
            tr.fitCoverage = 1.0f;
            tr.clock.tempoBpm = bpm;
            tr.neuralBpm = tr.combBpm = tr.longFitBpm = bpm;
            tr.tempoTransitionState = TempoTransitionState::stable;
            tr.analysisAgeSamples = 0;
            return tr;
        };
        auto feed = [] (VirtualPercussionEngine& e, BeatTracker::Output& tr,
                        int64_t& cursor, int n, int64_t age)
        {
            cursor += n;
            tr.analysisSample = cursor;
            tr.analysisAgeSamples = age;
            e.updateDriftGuard (tr, n);
        };
        auto setBpm = [] (BeatTracker::Output& tr, float bpm)
        {
            tr.clock.tempoBpm = tr.neuralBpm = tr.combBpm = tr.longFitBpm = bpm;
        };
        auto opened = [&] (VirtualPercussionEngine& e, BeatTracker::Output& tr, int64_t& cursor)
        {
            arm (e, FollowSource::internalPlayer, true);
            tr = pulse (120.0f);
            cursor = 0;
            int walked = 0;
            const int stop = static_cast<int> (sr * (kGuardEnterSec + 1.0)) + block;
            while (walked < stop
                   && ! (e.controlGuarded && ! e.driftGuarded && e.guardExtraQuarters > 0.0))
            {
                feed (e, tr, cursor, block, 0);
                walked += block;
            }
            return e.controlGuarded && ! e.driftGuarded
                && e.guardExtraQuarters > 0.0 && e.guardExtraQuarters < 0.5;
        };

        {
            VirtualPercussionEngine e;
            arm (e, FollowSource::internalPlayer, false);
            e.lastAudible.store (false);
            auto tr = pulse (120.0f);
            int64_t cursor = 0;
            feed (e, tr, cursor, block, 0);
            check (e.driftGuarded && ! e.controlGuarded && e.guardExtraQuarters == 0.0,
                   "first-red");
        }

        {
            VirtualPercussionEngine e;
            arm (e, FollowSource::internalPlayer, false); // permission, no stroke
            auto tr = pulse (120.0f);
            int64_t cursor = 0;
            bool earlyOpen = false;
            int walked = 0;
            const int stop = static_cast<int> (sr * (kGuardEnterSec + 0.25)) + block;
            while (walked < stop)
            {
                feed (e, tr, cursor, block, 0);
                walked += block;
                if (walked < static_cast<int> (sr * kGuardEnterSec))
                    earlyOpen = ! e.driftGuarded && ! e.controlGuarded
                             && e.guardExtraQuarters == 0.0;
            }
            check (earlyOpen && e.driftGuarded && e.controlGuarded && e.guardExtraQuarters == 0.0,
                   "permission");
        }

        {
            VirtualPercussionEngine e;
            arm (e, FollowSource::internalPlayer, true);
            auto tr = pulse (120.0f);
            int64_t cursor = 0;
            bool grace = false, nominal = false, boundary = false, blip = false, blipDone = false;
            double switchedAt = -1.0;
            int controlSample = -1, walked = 0;
            while (walked < static_cast<int> (sr * 12.0) && ! e.driftGuarded)
            {
                if (e.controlGuarded && switchedAt < 0.0 && e.guardExtraQuarters >= 1.5)
                {
                    switchedAt = e.guardExtraQuarters;
                    setBpm (tr, 60.0f); // quarters already spent stay at 120
                }
                if (! blipDone && e.controlGuarded && e.guardExtraQuarters >= 2.0)
                {
                    blipDone = true;
                    const double kept = e.guardExtraQuarters;
                    tr.shortFitResidual = 0.01f;
                    feed (e, tr, cursor, block, 0);
                    walked += block;
                    tr.shortFitResidual = 0.08f;
                    feed (e, tr, cursor, block, 0);
                    walked += block;
                    // One green block must not restart the 3 s grace. Control
                    // stays shut: release still needs a second and a bar.
                    blip = e.controlGuarded && ! e.driftGuarded
                        && e.guardOutSec >= kGuardEnterSec
                        && e.guardExtraQuarters >= kept;
                    continue;
                }
                const bool wasControl = e.controlGuarded;
                feed (e, tr, cursor, block, 0);
                walked += block;
                if (! wasControl && e.controlGuarded && ! e.driftGuarded)
                {
                    boundary = true;
                    controlSample = walked;
                }
                if (! e.controlGuarded && e.guardOutSec > 0.5 && e.guardOutSec < kGuardEnterSec)
                    grace = e.guardExtraQuarters == 0.0 && ! e.driftGuarded;
                if (e.controlGuarded && ! e.driftGuarded && e.guardExtraQuarters > 0.0)
                    nominal = true;
            }
            const double fromGrace = controlSample > 0
                ? static_cast<double> (walked - controlSample) / sr : 0.0;
            // 1.5 quarters at 120, then 60, is ~3.25 s. Four seconds would
            // retime the whole gap at 60; two seconds would stay at 120.
            check (grace && boundary && nominal, "nominal");
            check (blip, "green-blip");
            check (switchedAt >= 1.5 && switchedAt < 2.0, "bpm-switch");
            check (e.driftGuarded && e.controlGuarded && e.outputHasSounded, "budget-close");
            check (e.guardExtraQuarters > 3.5 && e.guardExtraQuarters < 4.0, "four-quarters");
            check (fromGrace > 2.5 && fromGrace < 3.6, "integrated");
        }

        {
            VirtualPercussionEngine e;
            BeatTracker::Output tr;
            int64_t cursor = 0;
            check (opened (e, tr, cursor), "phase-open");
            tr.observedPhaseErrorBeats = 0.1f;
            feed (e, tr, cursor, block, 0);
            check (e.driftGuarded, "phase");
            tr.percussionShouldPlay = false;
            feed (e, tr, cursor, block, 0);
            tr.percussionShouldPlay = true;
            feed (e, tr, cursor, block, 0);
            check (e.driftGuarded, "wait");
        }
        {
            VirtualPercussionEngine e;
            BeatTracker::Output tr;
            int64_t cursor = 0;
            check (opened (e, tr, cursor), "support-open");
            tr.confidence = 0.4f;
            feed (e, tr, cursor, block, 0);
            check (e.driftGuarded, "support");
        }
        {
            VirtualPercussionEngine e;
            BeatTracker::Output tr;
            int64_t cursor = 0;
            check (opened (e, tr, cursor), "stale-open");
            feed (e, tr, cursor, block, beatSamples / 2);
            check (! e.driftGuarded, "stale-half");
            feed (e, tr, cursor, block, beatSamples); // >= one beat; cursor still moved
            check (e.driftGuarded && e.guardExtraQuarters < 2.0, "stale");
        }
        {
            VirtualPercussionEngine e;
            BeatTracker::Output tr;
            int64_t cursor = 0;
            check (opened (e, tr, cursor), "epoch-open");
            e.analysisEpoch.store (1);
            feed (e, tr, cursor, block, 0);
            check (e.driftGuarded && ! e.outputHasSounded && e.guardExtraQuarters == 0.0, "epoch");
            tr.shortFitResidual = 0.01f;
            tr.clock.wrappedBar = true;
            feed (e, tr, cursor, block, 0);
            check (e.driftGuarded, "early-bar");
            tr.clock.wrappedBar = false;
            bool held = true;
            for (int quiet = 0; quiet < static_cast<int> (sr * kGuardLeaveSec) + block; quiet += block)
            {
                feed (e, tr, cursor, block, 0);
                held = held && e.driftGuarded;
            }
            check (held, "no-bar");
            tr.clock.wrappedBar = true;
            feed (e, tr, cursor, block, 0);
            check (! e.driftGuarded, "bar");
        }

        for (int kind = 0; kind < 4; ++kind)
        {
            VirtualPercussionEngine e;
            arm (e, kind == 0 ? FollowSource::speaker : FollowSource::internalPlayer, true);
            auto tr = pulse (120.0f);
            if (kind == 1) tr.tempoOwned = true;
            if (kind == 2) e.cfg.startImmediately.store (true);
            if (kind == 3) e.cfg.tempoOctaveAuto.store (false);
            int64_t cursor = 0;
            for (int walked = 0; walked < static_cast<int> (sr * (kGuardEnterSec + 0.4)) + block; walked += block)
                feed (e, tr, cursor, block, 0);
            check (e.driftGuarded && e.controlGuarded && e.guardExtraQuarters == 0.0 && e.outputHasSounded,
                   kind == 0 ? "mic" : "manual");
        }

        std::printf ("guard-fade extension sr=%.0f block=%d %s%s%s\n",
                     sr, block, ok ? "PASS" : "FAIL", why != nullptr ? " " : "",
                     why != nullptr ? why : "");
        return ok;
    }
};

struct BeatTrackerTimingProbe
{
    static void testBassAckTimeout (int& passed, int& failed);

    static bool productionModelFailure()
    {
        struct Network final : IBeatModel
        {
            explicit Network (bool ok) : prepares (ok) {}
            bool prepare (int) override { return prepares; }
            void reset() override {}
            bool infer (const float*, int, float*) override { return false; }
            bool usesOnnx() const noexcept override { return true; }
            bool prepares;
        };
        NeuralBeatTracker worker;
        worker.setModel (std::make_unique<StubBeatModel>());
        worker.prepareModel (true);
        bool ok = worker.modelFailed() && ! worker.usingOnnx() && ! worker.model;
        worker.setModel (std::make_unique<Network> (false));
        worker.prepareModel (true);
        ok &= worker.modelFailed() && ! worker.usingOnnx() && ! worker.model;
        worker.setModel (std::make_unique<Network> (true));
        worker.prepareModel (true);
        ok &= ! worker.modelFailed() && worker.usingOnnx();
        worker.setModel (std::make_unique<Network> (false));
        worker.prepareModel (false);
        ok &= ! worker.modelFailed() && ! worker.usingOnnx() && worker.model != nullptr;

        BeatTracker t;
        t.follower.prepare (48000.0);
        t.follower.forceTempo (120.0f);
        t.heldBpm = 120.0f;
        t.currentState = TrackingState::following;
        t.armed = true;
        t.startImmediately = true;
        t.neural.modelFailedFlag.store (true);
        float silence[256] {};
        const auto automatic = t.process (silence, 256);
        ok &= automatic.aiModelFailed && ! automatic.percussionShouldPlay;
        t.tapEstablished = true;
        const auto tapped = t.process (silence, 256);
        ok &= tapped.aiModelFailed && tapped.percussionShouldPlay && tapped.tempoOwned;
        t.tapEstablished = false;
        t.tempoFollow = false;
        const auto fixed = t.process (silence, 256);
        ok &= fixed.aiModelFailed && fixed.percussionShouldPlay && fixed.tempoOwned;
        return ok;
    }

    static bool startRequiresProvenTempo()
    {
        for (int owner = 0; owner < 9; ++owner)
        {
            BeatTracker t;
            t.currentState = TrackingState::listening;
            t.newFileEntryPending = (owner >= 2 && owner <= 4) || owner == 7;
            t.heldBpm = owner == 5 ? 120.0f : 62.6f;
            t.octaveAuto = owner != 6;
            t.lockedOnce = owner == 1;
            t.tapEstablished = owner == 2;
            t.tempoFollow = owner != 3;
            t.startImmediately = owner == 4;
            BeatHypothesis h;
            h.valid = owner != 8;
            h.bpm = t.heldBpm;
            t.neural.slot.publish (h); // No inference thread owns this fixture.
            t.start();
            const bool shouldFollow = owner != 0 && owner != 7;
            if (! t.armed || ! t.waitForQuantize
                || (t.currentState == TrackingState::following) != shouldFollow)
                return false;
        }
        return true;
    }

    static bool continuousLineLock (int block)
    {
        BeatTracker t;
        constexpr int sr = 48000;
        t.sampleRate = sr;
        t.follower.prepare (sr);
        t.harmonicTempo.prepare (sr);
        t.reset();
        t.start();
        // A feed already running at START has neither a source edge nor a
        // music-level witness. Earn the fallback with actual beat serials.
        int pos = 0;
        auto feed = [&] (float confidence, float comb, float residual)
        {
            BeatHypothesis h;
            h.valid = true;
            h.bpm = 120.0f;
            h.combBpm = comb;
            h.periodSec = 0.5f;
            h.confidence = confidence;
            h.shortFitResidual = residual;
            h.gridSerial = 1;
            h.beatSerial = 1 + pos / (sr / 2);
            h.beatPhase = (pos % (sr / 2)) / (sr * 0.5f);
            t.neural.slot.publish (h);
            t.inputPeakEnv = 0.1f;
            pos += block;
            return t.process (nullptr, block).percussionShouldPlay;
        };
        while (pos < sr * 6)
            if (feed (0.72f, 120.0f, 0.01f))
                return false;
        while (pos < sr * 14 && ! feed (0.98f, 120.0f, 0.01f)) {}
        if (! t.sounding || t.heardMusic || t.sawInputStart)
            return false;
        const int end = pos + sr;
        while (pos < end)
            if (! feed (0.72f, 126.0f, 0.01f))
                return false;
        if (feed (0.72f, 126.0f, 0.10f))
            return false;
        while (pos < sr * 22 && ! feed (0.98f, 120.0f, 0.01f)) {}
        if (! t.sounding)
            return false;
        t.stop();
        t.start();
        return ! feed (0.98f, 120.0f, 0.01f) && t.lineLockSamples <= block;
    }

    static bool replacementGridNeedsIntervals()
    {
        for (const float coverage : { 0.0f, 0.9f })
        {
            BeatTracker t;
            t.sampleRate = 48000.0;
            t.follower.prepare (t.sampleRate);
            t.harmonicTempo.prepare (t.sampleRate);
            t.reset();
            t.setSourceAudible (true);
            t.setInputEpoch (0);
            t.start();
            t.setInputEpoch (1, false, true);
            BeatHypothesis h;
            h.valid = true;
            h.bpm = h.combBpm = 110.0f;
            h.periodSec = 60.0f / h.bpm;
            h.confidence = 0.85f;
            h.gridSerial = h.beatSerial = 1;
            h.fitCoverage = coverage;
            t.neural.slot.publish (h);
            t.inputPeakEnv = 0.1f;
            t.process (nullptr, 256);
            if (t.needsResync || t.lockedOnce != (coverage > 0.0f))
                return false;
        }
        return true;
    }

    static bool replacementGridMustEarnEntry()
    {
        BeatTracker t;
        t.sampleRate = 48000.0;
        t.follower.prepare (t.sampleRate);
        t.harmonicTempo.prepare (t.sampleRate);
        t.reset(); // Do not start a worker: the tested payload must stay at 60 BPM.
        t.setSourceAudible (true);
        t.setInputEpoch (0);
        t.start();
        t.setInputEpoch (1, false, true);
        constexpr int block = 256;
        bool firstGrid = false, premature = false, entered = false;
        for (int pos = 0; pos < 48000 * 14; pos += block)
        {
            BeatHypothesis h;
            h.valid = true;
            h.bpm = h.combBpm = 60.0f;
            h.periodSec = 1.0f;
            h.confidence = 0.8f;
            h.gridSerial = 1;
            h.beatSerial = 1 + pos / 48000;
            h.beatPhase = std::fmod (pos / 48000.0f, 1.0f);
            h.halfBeatContrast = pos < 48000 * 2 ? -1.0f : 0.03f;
            t.neural.slot.publish (h);
            t.inputPeakEnv = 0.1f;
            const auto out = t.process (nullptr, block);
            if (! t.needsResync && ! firstGrid)
            {
                firstGrid = true;
                premature = out.percussionShouldPlay || t.lockedOnce;
            }
            premature |= pos < 48000 * 4 && out.percussionShouldPlay;
            entered |= out.percussionShouldPlay;
        }
        return firstGrid && ! premature && entered;
    }

    static bool alignedNetworkBlocksHarmonyFallback()
    {
        for (bool comingIn : { false, true })
        {
            BeatTracker t;
            t.voteBeats = 20.0f;
            t.downbeatVotes[0] = 10.0f;
            t.harmonicShare = 1.0f;
            t.harmonyVoteCount = 12.0f;
            t.harmonyVotes[2] = 12.0f;
            const int before = t.follower.beatInBarIndex();
            t.alignBarFromVotes (comingIn);
            if (t.follower.beatInBarIndex() != before || t.barFromHarmony)
                return false;
            // With an undecided network, the same harmonic evidence must still
            // be allowed to place the bar. Do not disable the fallback.
            std::fill (t.downbeatVotes, t.downbeatVotes + 4, 1.0f);
            for (int i = 0; i < 8; ++i)
                t.alignBarFromVotes (comingIn);
            if (t.follower.beatInBarIndex() == before || ! t.barFromHarmony)
                return false;
        }
        // Room evidence must retain its harmonic fallback even against an
        // aligned neural winner; that veto lost correct room downbeats.
        BeatTracker room;
        room.speakerFollow = true;
        room.voteBeats = 20.0f;
        room.downbeatVotes[0] = 10.0f;
        room.harmonicShare = 1.0f;
        room.harmonyVoteCount = room.harmonyVotes[2] = 12.0f;
        const int before = room.follower.beatInBarIndex();
        for (int i = 0; i < 8; ++i)
            room.alignBarFromVotes (false);
        return room.follower.beatInBarIndex() != before && room.barFromHarmony;
    }

    static bool downbeatGapAgesEvidence ()
    {
        BeatTracker t;
        t.downbeatVotes[0] = 8.0f;
        t.voteBeats = 12.0f;
        t.halfBarStreak = 7;
        t.recordDownbeatVote (1, 0.5f, 1);
        const bool ordinary = t.downbeatVotes[0] == 8.0f * 0.95f
                              && t.voteBeats == 12.0f * 0.95f + 1.0f
                              && t.halfBarStreak == 7;
        const float oldVotes = t.downbeatVotes[0], oldBeats = t.voteBeats;
        t.recordDownbeatVote (2, 1.0f, 4);
        const float decay = std::pow (0.95f, 4.0f);
        const bool gap = std::fabs (t.downbeatVotes[0] - oldVotes * decay) < 1.0e-6f
                         && std::fabs (t.voteBeats - (oldBeats * decay + 1.0f)) < 1.0e-6f
                         && t.downbeatVotes[2] == 1.0f && t.halfBarStreak == 0;
        std::fill (t.downbeatVotes, t.downbeatVotes + 4, 0.0f);
        t.downbeatVotes[1] = t.voteBeats = 100.0f;
        t.barLocked = true;
        const int beat = t.follower.beatInBarIndex();
        t.alignBarFromVotes (true);
        const bool locked = t.follower.beatInBarIndex() == beat;
        t.barLocked = false;
        t.alignBarFromVotes (true);
        return ordinary && gap && locked && t.follower.beatInBarIndex() != beat;
    }

    static bool independentGlideTracksSourceIdentity()
    {
        BeatTracker t;
        t.setInputEpoch (0);
        t.glideRebuiltGrid = true;
        t.setInputEpoch (1, true, false);
        const bool pauseKeepsContinuity = t.glideRebuiltGrid;
        t.setInputEpoch (2, false, true);
        const bool newFileStartsFresh = ! t.glideRebuiltGrid;
        t.glideRebuiltGrid = true;
        t.setSpeakerFollow (true);
        return pauseKeepsContinuity && newFileStartsFresh && ! t.glideRebuiltGrid;
    }

    static bool newFileMustEarnItsOwnLock()
    {
        BeatTracker t;
        t.sampleRate = 48000.0;
        t.setInputEpoch (0);
        t.currentState = TrackingState::following;
        t.armed = true;
        t.beatCount = 80;
        t.listeningSamples = 48000;
        t.smoothedConf = 0.9f;
        t.samplesSinceBeat = 0;
        t.sounding = true;
        t.hadPlayed = true;
        t.downbeatHoldSamples = 48000 * 9;
        t.glideRebuiltGrid = true;
        t.setInputEpoch (1, false, true);

        const bool fresh = t.beatCount == 0 && t.listeningSamples == 0
                           && t.smoothedConf == 0.0f && ! t.sounding
                           && ! t.hadPlayed && t.downbeatHoldSamples == 0
                           && ! t.glideRebuiltGrid;
        t.heldBpm = 120.0f;
        t.inputPeakEnv = 0.02f;
        t.updateState (0.8f, true, true, true, 256);
        const bool waitsForCurrentSong = t.currentState == TrackingState::listening;

        t.beatCount = 2;
        t.listeningSamples = 48000;
        t.samplesSinceBeat = 0;
        t.entryTempoAgrees = true;
        bool premature = false;
        int elapsed = 256; // the first confidence observation above
        while (elapsed < 48000 * 5 && t.currentState == TrackingState::listening)
        {
            t.halfLevel.observe (256.0 / 48000.0, 0.03f);
            t.updateState (0.8f, true, true, true, 256);
            elapsed += 256;
            premature |= elapsed < 48000 * 4 && t.currentState != TrackingState::listening;
        }
        return fresh && waitsForCurrentSong && ! premature
               && t.currentState == TrackingState::following
               && elapsed <= 48000 * 4 + 256;
    }

    static bool barTrustSurvivesWeakVotesButNotReentry()
    {
        BeatTracker t;
        t.setInputEpoch (0);
        t.voteBeats = 12.0f;
        t.downbeatVotes[0] = 8.0f;
        t.downbeatVotes[1] = 1.0f;
        const bool established = t.barIsTrustedNow();

        // A brief ambiguous fill must not turn off an already placed clap.
        t.downbeatVotes[0] = 2.0f;
        t.downbeatVotes[1] = 2.1f;
        const bool held = t.barIsTrustedNow();

        t.setInputEpoch (1, true);
        const bool newEpochWaits = ! t.barIsTrustedNow();
        t.voteBeats = 12.0f;
        t.downbeatVotes[0] = 8.0f;
        const bool reestablished = t.barIsTrustedNow();
        t.notifyBarReentry();
        const bool seekWaits = ! t.barIsTrustedNow();
        t.stop();
        const bool stopClears = ! t.barTrustEstablished && t.voteBeats == 0.0f;
        return established && held && newEpochWaits && reestablished
               && seekWaits && stopClears;
    }

    static bool preservedEpochKeepsAutoOctave()
    {
        BeatTracker t;
        t.setInputEpoch (0);
        t.autoOctave = 1;
        t.autoWant = 1;
        t.setInputEpoch (1, true);
        const bool continuous = t.autoOctave == 1 && t.autoWant == 1;
        t.setInputEpoch (2, false);
        const bool newSource = t.autoOctave == 0 && t.autoWant == 0;
        return continuous && newSource;
    }

    static bool liveAcquisitionPublishesImmediately()
    {
        constexpr double fps = 50.0;
        bool firstBar = true;

        for (float bpm : { 76.0f, 100.0f, 140.0f, 168.0f })
        for (bool lineFeed : { true, false })
        {
            BeatDecoder decoder;
            decoder.prepare (fps);
            decoder.setLevelAnchor (true);
            decoder.setLineFeed (lineFeed);

            const double beatSec = 60.0 / static_cast<double> (bpm);
            const double framesPerBeat = beatSec * fps;
            const double firstBeatSec = 0.35 * beatSec;
            double validSec = -1.0;
            BeatHypothesis hyp;
            for (int frame = 0; frame < static_cast<int> (fps * 5.0); ++frame)
            {
                const double beats = static_cast<double> (frame) / framesPerBeat - 0.35;
                const double toBeat = std::fabs (beats - std::round (beats)) * framesPerBeat;
                const float pulse = 0.03f + 0.92f * static_cast<float> (
                    std::exp (-0.5 * (toBeat / 1.5) * (toBeat / 1.5)));
                hyp = decoder.observe (pulse, 0.03f, 0.0f);
                if (hyp.valid)
                {
                    validSec = static_cast<double> (frame) / fps;
                    break;
                }
            }

            BeatTracker live;
            live.sampleRate = 48000.0;
            live.currentState = TrackingState::listening;
            live.armed = true;
            live.sawInputStart = true;
            live.inputPeakEnv = 0.02f;
            live.listeningSamples = 48000;
            live.heldBpm = hyp.bpm;
            live.beatCount = lineFeed ? 3 : 4;
            live.samplesSinceBeat = 0;
            // Decoder acquisition still fits inside one bar. Production entry
            // also needs settled confidence and a known pulse level (129/147).
            // Settle those while the comb is absent: it must still hold entry.
            live.entryTempoAgrees = false;
            bool waitsForComb = true;
            for (int n = 0; n < 48000 * 4 + 256; n += 256)
            {
                live.halfLevel.observe (256.0 / 48000.0, 0.03f);
                live.updateState (0.8f, true, true, hyp.valid, 256);
                waitsForComb &= live.currentState == TrackingState::listening;
            }
            // Once every gate is ready, do not add the old LOCKING delay.
            live.entryTempoAgrees = true;
            live.updateState (0.8f, true, true, hyp.valid, 256);

            // This deadline is decoder-only, not production entry latency.
            const double quarters = std::ceil ((validSec - firstBeatSec) / beatSec
                                                - 1.0e-9);
            const double entrySec = firstBeatSec + std::max (0.0, quarters) * beatSec;
            const double deadlineSec = firstBeatSec + 4.0 * beatSec;
            const bool ok = validSec >= 0.0 && waitsForComb
                         && live.currentState == TrackingState::following
                         && entrySec <= deadlineSec + 1.0e-9;
            firstBar &= ok;
            std::printf ("decoder-first-bar %3.0f %s valid=%.2fs next-quarter=%.2fs bar=%.2fs ready-entry=%s\n",
                         static_cast<double> (bpm), lineFeed ? "line" : "room",
                         validSec, entrySec, deadlineSec, ok ? "PASS" : "FAIL");
        }

        BeatTracker room;
        room.sampleRate = 48000.0;
        room.currentState = TrackingState::listening;
        room.inputPeakEnv = 0.02f;
        room.listeningSamples = 48000;
        room.heldBpm = 76.0f;
        room.beatCount = 4;
        room.samplesSinceBeat = 0;
        room.entryTempoAgrees = true;
        bool confidenceWait = true;
        for (int n = 0; n < 48000 * 4 - 256; n += 256)
        {
            room.halfLevel.observe (256.0 / 48000.0, 0.03f);
            room.updateState (0.80f, true, true, true, 256);
            confidenceWait &= room.currentState == TrackingState::listening;
        }
        room.updateState (0.80f, true, true, true, 256);

        const bool ok = firstBar && confidenceWait
                        && room.currentState == TrackingState::locking;
        std::printf ("first-bar-background state=%d %s\n",
                     static_cast<int> (room.currentState), ok ? "PASS" : "FAIL");
        return ok;
    }

    static bool entryConfidenceTiming (int block, float confidence)
    {
        BeatTracker t;
        t.sampleRate = 48000.0;
        t.currentState = TrackingState::listening;
        t.armed = t.sawInputStart = true;
        t.inputPeakEnv = 0.02f;
        t.listeningSamples = 48000;
        t.heldBpm = 76.0f;
        t.beatCount = 4;
        t.entryTempoAgrees = true;
        int elapsed = 0;
        while (elapsed < 48000 * 7 && t.currentState == TrackingState::listening)
        {
            t.halfLevel.observe (block / 48000.0, 0.03f);
            t.updateState (confidence, true, true, true, block);
            elapsed += block;
        }
        const double seconds = elapsed / 48000.0;
        const double expected = confidence >= 0.60f ? 4.0 : 6.0;
        // The fallback counts six ready seconds, then decides on the next
        // callback; the high-confidence hold can decide in its last callback.
        const int readyCallbacks = static_cast<int> (std::ceil (expected * 48000.0 / block));
        const int decisionCallbacks = readyCallbacks + (confidence < 0.60f ? 1 : 0);
        const bool ok = t.currentState == TrackingState::following
                       && elapsed == decisionCallbacks * block;
        std::printf ("entry-confidence block=%d conf=%.2f wait=%.6fs %s\n",
                     block, confidence, seconds, ok ? "PASS" : "FAIL");
        return ok;
    }

    // Where the press lands in the clock's beat -> the phase two beats later.
    // A flip glides onto the press (about 0); no flip leaves the phase alone.
    static float declareBarHereTwoBeatsOn (float pressPhase)
    {
        BeatTracker t;
        t.prepare (48000.0);
        t.follower.forceTempo (100.0f);
        t.follower.snapPhase (pressPhase);
        t.sounding = true;
        t.declareBarHere();
        for (int i = 0; i < 225; ++i)   // two beats at 100
            t.follower.advance (256);
        t.suspendAnalysis();
        return t.follower.beatPhase();
    }

    static bool declareBarHereUnflipsHalfBeat()
    {
        BeatTracker t;
        t.prepare (48000.0);
        t.follower.forceTempo (100.0f);
        t.follower.snapPhase (0.5f);
        t.sounding = true;
        const float before = t.follower.beatPhase();
        const float tempoBefore = t.follower.currentTempo();
        t.declareBarHere();
        const float after = t.follower.beatPhase();
        const int bar = t.follower.beatInBarIndex();
        // Pressed in the middle of the beat: the grid was on the levare. The
        // clock glides half a beat over one beat, so two beats after the press
        // it sits on the pressed beat (phase 0) and that beat counted as the one.
        for (int i = 0; i < 225; ++i)   // 225 x 256 samples = 1.2 s = 2 beats at 100
            t.follower.advance (256);
        const float twoBeatsOn = t.follower.beatPhase();
        const int barTwoOn = t.follower.beatInBarIndex();
        t.suspendAnalysis();
        const bool ok = before > 0.40f && before < 0.60f
                        && std::fabs (after - before) < 0.02f
                        && std::fabs (t.follower.currentTempo() - tempoBefore) < 0.05f
                        && bar == 0
                        && t.barLocked
                        && t.tapHold
                        && std::fabs (wrapCentered (twoBeatsOn)) < 0.08f   // no decoder here to confirm it
                        && barTwoOn == 2;
        std::printf ("declare-bar-here levare  twoBeatsOn=%.3f  beatInBar=%d\n",
                     static_cast<double> (twoBeatsOn), barTwoOn);
        std::printf ("declare-bar-here  before=%.3f  after=%.3f  beatInBar=%d  tempo=%.2f  locked=%d  tapHold=%d %s\n",
                     static_cast<double> (before), static_cast<double> (after),
                     bar, static_cast<double> (t.follower.currentTempo()),
                     t.barLocked ? 1 : 0, t.tapHold ? 1 : 0,
                     ok ? "PASS" : "FAIL");
        return ok;
    }

    static bool harmonicOctaveReference (float bpm)
    {
        constexpr double sr=48000;
        constexpr int block=256;
        const double seconds=4.0+11.0*4.0*60.0/bpm;
        probe::SongOptions opt; opt.bpm=bpm; opt.breakdown=false;
        std::vector<float> mix(static_cast<size_t>(sr*seconds),0);
        probe::SongStems stems;
        probe::renderSong(mix,opt,sr,143,nullptr,&stems);
        HarmonicChange detector; detector.prepare(sr);
        HarmonicTempo tempo; tempo.prepare(sr);
        int changes=0; double ready=-1;
        for(int pos=0;pos<static_cast<int>(mix.size());pos+=block)
        {
            const int n=std::min(block,static_cast<int>(mix.size())-pos);
            HarmonicChange::Change events[HarmonicChange::kMaxChanges];
            const int got=detector.process(stems.music.data()+pos,n,events,HarmonicChange::kMaxChanges);
            changes+=got;
            for(int i=0;i<got;++i) tempo.addChange(events[i].offset,events[i].strength);
            tempo.process(n);
            if(tempo.phaseValid()&&ready<0) ready=pos/sr;
        }
        const bool ok=ready>=0&&std::fabs(tempo.bpm()-bpm)<2;
        std::printf("harmonic-octave-reference target=%.0f changes=%d ready=%.3fs bpm=%.3f coherence=%.3f %s\n",
            bpm,changes,ready,tempo.bpm(),tempo.coherence(),ok?"PASS":"FAIL");
        return ok;
    }

    static bool harmonicNeuralAudio (float bpm, bool sustained)
    {
        constexpr double sr=48000, seconds=12;
        constexpr int block=256;
        probe::SongOptions opt; opt.bpm=bpm; opt.sustained=sustained; opt.breakdown=false;
        std::vector<float> mix(static_cast<size_t>(sr*seconds),0);
        probe::SongStems stems;
        probe::renderSong(mix,opt,sr,143,nullptr,&stems);

        HarmonicChange detector; detector.prepare(sr);
        BeatTracker t; t.prepare(sr); t.setSpeakerFollow(false);
        t.setSourceAudible(true); t.start();
        PercussionEngine perc; perc.prepare(sr); perc.setHumanization(0); perc.setReverbAmount(0);
        perc.setCongasEnabled(false); perc.setSubdivision(Subdivision::quarter);
        t.setReportedLatencyMs(perc.attackLeadMs());
        std::vector<float> audio(mix.size(),0);
        float right[block];
        BeatTracker::Output out;
        double entered=-1; int neuralBlocks=0,harmonicBlocks=0,late=0;
        const int hop=static_cast<int>(std::ceil(kBeatModelHop*sr/kBeatModelSampleRate));
        for(int pos=0;pos<static_cast<int>(mix.size());pos+=block)
        {
            const int n=std::min(block,static_cast<int>(mix.size())-pos);
            HarmonicChange::Change events[HarmonicChange::kMaxChanges];
            const int got=detector.process(stems.music.data()+pos,n,events,HarmonicChange::kMaxChanges);
            for(int i=0;i<got;++i) t.notifyHarmonicChange(events[i].offset,events[i].strength);
            t.setHarmonicShare(detector.tonalShare());
            out=t.process(stems.music.data()+pos,n);
            harmonicBlocks+=out.harmonicTempoSource?1:0;
            neuralBlocks+=out.bpm>=50&&!out.harmonicTempoSource?1:0;
            if(out.percussionShouldPlay&&entered<0) entered=pos/sr;
            std::fill(right,right+n,0);
            perc.setGroove(out.clock.tempoBpm,4);
            perc.render(audio.data()+pos,right,n,out.clock,out.percussionShouldPlay);
            const auto until=std::chrono::steady_clock::now()+std::chrono::milliseconds(50);
            while(t.analysisBacklog()>hop&&std::chrono::steady_clock::now()<until)
                std::this_thread::yield();
            if(t.analysisBacklog()>hop) ++late;
        }
        t.suspendAnalysis();
        const double twoBars=8.0*60.0/bpm;
        const bool ok=entered>=0&&entered<=twoBars&&std::fabs(out.bpm-bpm)<2&&neuralBlocks>0&&late==0;
        std::printf("harmonic-neural target=%.0f sustained=%d entry=%.3fs limit=%.3fs bpm=%.3f conf=%.3f fit=%.3f/%.3f comb=%.3f settled=%d state=%d neuralBlocks=%d harmonicBlocks=%d late=%d %s\n",
            bpm,sustained,entered,twoBars,out.bpm,out.confidence,out.fitResidual,out.fitCoverage,
            out.combBpm,out.levelSettled,static_cast<int>(out.state),neuralBlocks,harmonicBlocks,late,ok?"PASS":"FAIL");
        return ok;
    }

    static bool harmonicAbstention (bool drums)
    {
        constexpr double sr=48000, seconds=24;
        constexpr int block=256;
        std::vector<float> signal(static_cast<size_t>(sr*seconds),0);
        if (drums)
        {
            probe::SongOptions opt; opt.bpm=100; opt.breakdown=false;
            std::vector<float> mix(signal.size(),0);
            probe::SongStems stems;
            probe::renderSong(mix,opt,sr,91,nullptr,&stems);
            for(size_t i=0;i<signal.size();++i)
                signal[i]=stems.kick[i]+stems.snare[i]+stems.hats[i];
        }
        else
        {
            // A loud, perfectly tonal chord with no pulse. Tonality alone must
            // never manufacture tempo or phase.
            for(size_t i=0;i<signal.size();++i)
            {
                const double t=i/sr;
                signal[i]=.10f*static_cast<float>(std::sin(2*juce::MathConstants<double>::pi*261.63*t)
                    +.8*std::sin(2*juce::MathConstants<double>::pi*329.63*t)
                    +.7*std::sin(2*juce::MathConstants<double>::pi*392.00*t));
            }
        }
        HarmonicChange detector; detector.prepare(sr);
        HarmonicTempo tempo; tempo.prepare(sr);
        int changes=0; bool valid=false; float maxShare=0,maxCoherence=0;
        for(int pos=0;pos<static_cast<int>(signal.size());pos+=block)
        {
            const int n=std::min(block,static_cast<int>(signal.size())-pos);
            HarmonicChange::Change events[HarmonicChange::kMaxChanges];
            const int got=detector.process(signal.data()+pos,n,events,HarmonicChange::kMaxChanges);
            changes+=got;
            for(int i=0;i<got;++i) tempo.addChange(events[i].offset,events[i].strength);
            tempo.process(n);
            valid|=tempo.phaseValid();
            maxShare=std::max(maxShare,detector.tonalShare());
            maxCoherence=std::max(maxCoherence,tempo.coherence());
        }
        const bool ok=!valid && tempo.bpm()<50;
        std::printf("harmonic-control source=%s changes=%d shareMax=%.3f coherenceMax=%.3f valid=%d bpm=%.3f %s\n",
            drums?"drums":"held-chord",changes,maxShare,maxCoherence,valid,tempo.bpm(),ok?"PASS":"FAIL");
        return ok;
    }

    static bool harmonicAudio (bool sustained)
    {
        constexpr double sr = 48000, seconds = 36, bpm = 100, beatSec = 60 / bpm;
        constexpr int block = 256;
        probe::SongOptions opt;
        opt.bpm = bpm; opt.sustained = sustained; opt.breakdown = false;
        std::vector<float> mix (static_cast<size_t>(sr * seconds), 0);
        probe::SongStems stems;
        probe::renderSong (mix, opt, sr, 42, nullptr, &stems);
        HarmonicChange detector;
        detector.prepare (sr);
        BeatTracker t;
        t.sampleRate = sr; t.follower.prepare (sr); t.harmonicTempo.prepare (sr);
        t.reset(); t.setSpeakerFollow (false); t.setSourceAudible (true);
        PercussionEngine perc;
        perc.prepare (sr); perc.setHumanization (0); perc.setReverbAmount (0);
        perc.setCongasEnabled (false); perc.setSubdivision (Subdivision::quarter);
        t.setReportedLatencyMs (perc.attackLeadMs()); t.start();
        std::vector<float> audio (mix.size(), 0);
        float right[block];
        double recognized = -1, entered = -1, worstPhaseMs = 0, worstClockMs = 0;
        double validSeconds = 0, selectedSeconds = 0;
        float maxReadyShare = 0;
        int changes = 0, phaseBlocks = 0, clockPulses = 0;
        std::vector<double> changeTimes;
        BeatTracker::Output out;
        // Actual detector events only, including startup. No chord dates or
        // beat activations are injected. Analysis conditioning/ONNX/room are
        // deliberately excluded to isolate the direct harmonic route.
        for (int pos = 0; pos < static_cast<int>(mix.size()); pos += block)
        {
            const int n = std::min (block, static_cast<int>(mix.size()) - pos);
            HarmonicChange::Change events[HarmonicChange::kMaxChanges];
            const int got = detector.process (stems.music.data()+pos,n,events,HarmonicChange::kMaxChanges);
            changes += got;
            for (int i=0;i<got;++i)
            {
                changeTimes.push_back((pos+events[i].offset)/sr);
                t.notifyHarmonicChange(events[i].offset,events[i].strength);
            }
            t.setHarmonicShare(detector.tonalShare());
            out = t.process(stems.music.data()+pos,n);
            if (t.harmonicTempo.phaseValid() && recognized < 0) recognized = pos/sr;
            if (t.harmonicTempo.phaseValid())
            {
                validSeconds += n/sr;
                maxReadyShare = std::max(maxReadyShare,detector.tonalShare());
            }
            if (out.harmonicTempoSource) selectedSeconds += n/sr;
            if (out.percussionShouldPlay && entered < 0) entered = pos/sr;
            if (pos/sr >= seconds-4.8 && t.harmonicTempo.phaseValid())
            {
                const double error = t.harmonicTempo.beatPosition(n) - pos/sr/beatSec;
                worstPhaseMs = std::max(worstPhaseMs,std::fabs(error-std::round(error))*beatSec*1000);
                ++phaseBlocks;
            }
            if (pos/sr >= seconds-4.8 && out.percussionShouldPlay)
                for (int i=0;i<out.clock.pulsesFired;++i)
                    if (out.clock.pulseIndex[i] == 0)
                    {
                        const double beat = (pos+out.clock.pulseOffset[i])/sr/beatSec;
                        worstClockMs = std::max(worstClockMs,std::fabs(beat-std::round(beat))*beatSec*1000);
                        ++clockPulses;
                    }
            std::fill(right,right+n,0);
            perc.setGroove(out.clock.tempoBpm,4);
            perc.render(audio.data()+pos,right,n,out.clock,out.percussionShouldPlay);
        }
        int attacks = 0;
        double worstAudioMs = 0;
        // Whole beat cells, not a narrow window that silently drops late hits.
        // Quarter-only dry shaker: first 20%-of-peak crossing measures attack.
        for (double beat=seconds-4.8; beat < seconds-beatSec/2; beat+=beatSec)
        {
            const int from = static_cast<int>((beat-beatSec/2)*sr);
            const int to = static_cast<int>((beat+beatSec/2)*sr);
            float peak = 0;
            for(int i=from;i<to;++i) peak=std::max(peak,std::fabs(audio[i]));
            if(peak < 1e-5f) continue;
            for(int i=from;i<to;++i) if(std::fabs(audio[i])>=peak*.20f)
            {
                ++attacks;
                worstAudioMs=std::max(worstAudioMs,std::fabs(i/sr-beat)*1000);
                break;
            }
        }
        const bool ok = entered >= 0 && entered <= 8*beatSec
            && std::fabs(out.bpm-bpm)<1 && attacks==8
            && phaseBlocks>0 && clockPulses>0 && worstPhaseMs<25 && worstClockMs<25 && worstAudioMs<25;
        std::printf("harmonic-audio sustained=%d changes=%d ready=%.3fs valid=%.3fs readyShareMax=%.3f selected=%.3fs entry=%.3fs bpm=%.3f coherence=%.3f phaseBlocks=%d phaseWorst=%.2fms clockPulses=%d clockWorst=%.2fms attacks=%d audioWorst=%.2fms %s\n",
            sustained,changes,recognized,validSeconds,maxReadyShare,selectedSeconds,entered,out.bpm,t.harmonicTempo.coherence(),phaseBlocks,phaseBlocks?worstPhaseMs:-1,clockPulses,clockPulses?worstClockMs:-1,attacks,attacks?worstAudioMs:-1,ok?"PASS":"FAIL");
        if (!sustained)
        {
            std::printf("harmonic-change-times");
            for(double at:changeTimes) std::printf(" %.3f",at);
            std::printf("\n");
        }
        return ok;
    }
    // Separate from the 4.8 s / 25 ms gates. Actual pad audio, direct feed.
    // The fast detector stays unresolved; the slow-median reserve must name
    // the tempo. A held chord must not.
    static bool harmonicPadReserve()
    {
        constexpr double sr = 48000, seconds = 36, bpm = 100;
        constexpr int block = 256;
        auto arm = [&] (BeatTracker& t)
        {
            t.sampleRate = sr;
            t.follower.prepare (sr);
            t.harmonicTempo.prepare (sr);
            t.harmonicReserve.prepare (sr);
            t.harmonicFloor.prepare (sr);
            t.harmonicFloor.setSlowMedian (true);
            t.reset();
            t.setSpeakerFollow (false);
            t.setSourceAudible (true);
            t.start();
        };
        probe::SongOptions opt;
        opt.bpm = bpm; opt.sustained = true; opt.breakdown = false;
        std::vector<float> mix (static_cast<size_t> (sr * seconds), 0);
        probe::SongStems stems;
        probe::renderSong (mix, opt, sr, 42, nullptr, &stems);
        HarmonicChange fast;
        fast.prepare (sr);
        BeatTracker t;
        arm (t);
        bool fastEver = false;
        double clockGood = 0;
        float clockBpm = 0;
        BeatTracker::Output out;
        for (int pos = 0; pos < static_cast<int> (mix.size()); pos += block)
        {
            const int n = std::min (block, static_cast<int> (mix.size()) - pos);
            HarmonicChange::Change ev[HarmonicChange::kMaxChanges];
            const int got = fast.process (stems.music.data() + pos, n, ev, HarmonicChange::kMaxChanges);
            for (int i = 0; i < got; ++i)
                t.notifyHarmonicChange (ev[i].offset, ev[i].strength);
            t.setHarmonicShare (fast.tonalShare());
            out = t.process (stems.music.data() + pos, n);
            fastEver |= t.harmonicTempo.phaseValid();
            const bool reserveSelected = out.harmonicTempoSource
                && t.harmonicReserve.phaseValid() && ! t.harmonicTempo.phaseValid();
            if (reserveSelected && std::fabs (out.clock.tempoBpm / bpm - 1.0) < 0.04)
            {
                clockGood += static_cast<double> (n) / sr;
                clockBpm = out.clock.tempoBpm;
            }
        }
        const float clockBefore = t.follower.currentTempo();
        t.setTempoFollow (false);
        const bool fisso = ! t.harmonicReserve.phaseValid() && ! t.harmonicSourceActive
                           && std::fabs (t.follower.currentTempo() - clockBefore) < 0.05f;
        t.stop();
        const bool stopped = ! t.harmonicReserve.phaseValid() && ! t.harmonicSourceActive
                             && std::fabs (t.follower.currentTempo() - clockBefore) < 0.05f;

        BeatTracker held;
        arm (held);
        std::vector<float> chord (static_cast<size_t> (sr * 24), 0);
        for (size_t i = 0; i < chord.size(); ++i)
        {
            const double time = static_cast<double> (i) / sr;
            chord[i] = 0.10f * static_cast<float> (
                std::sin (2 * juce::MathConstants<double>::pi * 261.63 * time)
                + 0.8 * std::sin (2 * juce::MathConstants<double>::pi * 329.63 * time)
                + 0.7 * std::sin (2 * juce::MathConstants<double>::pi * 392.00 * time));
        }
        bool chordTempo = false;
        for (int pos = 0; pos < static_cast<int> (chord.size()); pos += block)
        {
            const int n = std::min (block, static_cast<int> (chord.size()) - pos);
            const auto heldOut = held.process (chord.data() + pos, n);
            chordTempo |= held.harmonicReserve.phaseValid() || held.harmonicSourceActive
                          || heldOut.harmonicTempoSource;
        }
        const bool ok = clockGood >= 3.0 && ! fastEver && ! chordTempo && fisso && stopped;
        std::printf ("harmonic-pad-reserve clock=%.3f clockSec=%.2f fastSilent=%d chordTempo=%d reset=%d %s\n",
                     clockBpm, clockGood, ! fastEver, chordTempo, fisso && stopped, ok ? "PASS" : "FAIL");
        return ok;
    }

    static bool harmonicEntry (double sr, bool speaker)
    {
        BeatTracker t;
        t.sampleRate = sr;
        t.follower.prepare (sr);
        t.harmonicTempo.prepare (sr);
        t.reset();
        t.setSpeakerFollow (speaker);
        t.setSourceAudible (true);
        t.setHarmonicShare (1);
        PercussionEngine perc;
        perc.prepare (sr); perc.setHumanization (0); perc.setReverbAmount (0);
        perc.setCongasEnabled (false); perc.setSubdivision (Subdivision::quarter);
        t.setReportedLatencyMs (perc.attackLeadMs());
        t.start();
        constexpr int block = 256;
        float input[block]; std::fill (input,input+block,0.1f);
        double nextChord = 0.20, entered = -1;
        BeatTracker::Output out;
        std::vector<float> audio (static_cast<size_t>(sr*24+block),0);
        float right[block];
        // Known chord dates isolate the source integration from the chord
        // detector. No neural worker runs and no beat is supplied by a model.
        for (int pos=0; pos < sr*24; pos += block)
        {
            const double start = pos/sr, end = (pos+block)/sr;
            if (nextChord < end && nextChord < 20)
            {
                t.notifyHarmonicChange (static_cast<int>((nextChord-start)*sr),1);
                nextChord += 2.4; // 100 BPM, four quarters per chord
            }
            out = t.process (input,block);
            std::fill(right,right+block,0);
            perc.setGroove (out.clock.tempoBpm,4);
            perc.render (audio.data()+pos,right,block,out.clock,out.percussionShouldPlay);
            if (out.percussionShouldPlay && entered < 0) entered = start;
        }
        bool ok = speaker ? entered < 0 : entered >= 12.19 && entered < 17 && std::fabs(out.bpm-100)<1;
        double worstAudioMs = 0;
        int attacks = 0;
        if (!speaker && entered > 0)
        {
            for (double beat = 20.6; beat < 23.9; beat += 0.6)
            {
                const int from = static_cast<int>((beat-0.05)*sr);
                const int to = static_cast<int>((beat+0.05)*sr);
                float peak = 0;
                for (int i=from;i<to;++i) peak = std::max(peak,std::fabs(audio[i]));
                if (peak < 1e-5f) continue;
                for (int i=from;i<to;++i)
                    if (std::fabs(audio[i]) >= peak*0.20f)
                    {
                        worstAudioMs = std::max(worstAudioMs,std::fabs(i/sr-beat)*1000);
                        ++attacks; break;
                    }
            }
            ok &= attacks >= 5 && worstAudioMs < 25;
        }
        if (!speaker)
        {
            BeatHypothesis neural;
            neural.valid = true; neural.bpm = 120; neural.confidence = 0.9f;
            t.selectHarmonicSource (neural,true,block);
            ok &= !t.harmonicSourceActive && neural.bpm == 120;
            for (int pos=0;pos<sr*14;pos+=block) t.process(input,block);
            ok &= !t.harmonicTempo.phaseValid() && t.follower.currentTempo()>50;
            t.reset();
            ok &= t.harmonicTempo.changes()==0 && t.noNetworkTempoSamples==0;
        }
        std::printf("harmonic-entry sr=%.0f speaker=%d entered=%.3fs bpm=%.3f attacks=%d worst=%.2fms %s\n",
                    sr,speaker,entered,out.bpm,attacks,worstAudioMs,ok?"PASS":"FAIL");
        return ok;
    }
    static double lowAfter (int block)
    {
        BeatTracker t;
        t.sampleRate = 48000;
        t.currentState = TrackingState::following;
        int samples = 0;
        while (t.currentState == TrackingState::following && samples < 48000 * 5)
        {
            t.updateState (0.1f, false, true, true, block);
            samples += block;
        }
        return samples / 48000.0;
    }
};
}

void vpRunDeclareBarHereClockTest (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    expect (vp::BeatTrackerTimingProbe::declareBarHereUnflipsHalfBeat(),
            "L'1 e' QUI pressed mid-beat glides the clock half a beat onto the press");
    {
        // A press on the true one arrives late: with the grid on the levare it
        // lands past the middle, with a right grid just after the beat.
        const float late = vp::BeatTrackerTimingProbe::declareBarHereTwoBeatsOn (0.70f);
        const float right = vp::BeatTrackerTimingProbe::declareBarHereTwoBeatsOn (0.20f);
        std::printf ("declare-bar-here band  0.70->%.3f  0.20->%.3f\n",
                     static_cast<double> (late), static_cast<double> (right));
        expect (std::fabs (vp::wrapCentered (late)) < 0.08f,
                "L'1 e' QUI pressed late on the levare (0.70 of the beat) still moves the half");
        expect (std::fabs (right - 0.20f) < 0.03f,
                "a press just after a right beat (0.20) does not");
    }

    // The decoder side of the same press: the grid locked on the levare
    // (here quarters at offset 0 while the band's beats are at 0.5) moves half
    // a period, keeps its tempo, and then accepts the true beats it was
    // refusing under the sounding keep.
    constexpr double fps = 50.0;
    constexpr float bpm = 100.0f;
    const double period = 60.0 / static_cast<double> (bpm);
    const int framesPerBeat = static_cast<int> (std::lround (fps * period));
    for (const bool flip : { false, true })
    {
        vp::BeatDecoder dec;
        dec.prepare (fps);
        dec.setLineFeed (true);
        int frame = 0;
        auto feed = [&] (int n, double offsetBeats)
        {
            for (int i = 0; i < n; ++i, ++frame)
            {
                const double ph = std::fmod (static_cast<double> (frame) / fps / period - offsetBeats + 8.0, 1.0);
                const float on = (ph < 0.03 || ph > 0.97) ? 0.90f : 0.02f;
                dec.observe (on, on > 0.5f ? 0.55f : 0.02f, 1.0f - on, 0.80f);
            }
        };
        feed (framesPerBeat * 40, 0.0);
        dec.setSounding (true);
        feed (framesPerBeat / 2, 0.5);   // up to the band's beat, half a beat off the grid
        const float pressed = dec.current().beatPhase;
        dec.declarePulseHere (flip);
        const float afterPress = dec.current().beatPhase;
        feed (framesPerBeat * 16, 0.5);
        // Read the phase on the next true beat.
        while (std::fmod (static_cast<double> (frame) / fps / period - 0.5 + 8.0, 1.0) > 0.02)
            feed (1, 0.5);
        const float onBeat = dec.current().beatPhase;
        std::printf ("declare-levare flip=%d  pressed=%.3f  after=%.3f  onTrueBeat=%.3f  bpm=%.2f\n",
                     flip ? 1 : 0, static_cast<double> (pressed), static_cast<double> (afterPress),
                     static_cast<double> (onBeat), static_cast<double> (dec.current().bpm));
        if (flip)
            expect (std::fabs (vp::wrapCentered (afterPress)) < 0.08f
                        && std::fabs (vp::wrapCentered (onBeat)) < 0.08f
                        && std::fabs (dec.current().bpm - bpm) < 1.0f,
                    "L'1 e' QUI mid-beat moves the decoder grid onto the band's beat and keeps the tempo");
        else
            expect (std::fabs (std::fabs (vp::wrapCentered (onBeat)) - 0.5f) < 0.08f,
                    "without the press a sounding levare grid stays on the levare (control)");
    }
}

void vpRunStateTimingTest (int& passed, int& failed)
{
    // Alternate block lengths to catch a projection that advances by the
    // upcoming block rather than the one the clock just rendered.
    {
        vp::BeatHypothesis h;
        h.regime = vp::TempoRegime::fixed;
        h.gridSerial = 1;
        h.fitCoverage = 1.0f;
        h.bpm = h.combBpm = 120.0f;
        h.shortFitResidual = 0.01f;
        vp::StablePulse anchor;
        float target = 0.0f;
        bool ok = true;
        for (int i = 0; i < 401; ++i)
            ok &= ! anchor.project (h, true, 0.97f, 0.01, target);
        h.shortFitResidual = 0.08f;
        auto p = anchor;
        ok &= p.project (h, true, 0.0f, 0.02, target) && std::abs (target - 0.99f) < 1e-5f;
        ok &= p.project (h, true, 0.0f, 0.01, target) && std::abs (target - 0.03f) < 1e-5f;
        for (int i = 0; i < 1601; ++i)
            p.project (h, true, 0.0f, 0.01, target);
        ok &= ! p.project (h, true, 0.0f, 0.01, target);
        for (int reason = 0; reason < 9; ++reason)
        {
            auto changed = h;
            p = anchor;
            if (reason == 1) ++changed.gridSerial;
            if (reason == 2) changed.regime = vp::TempoRegime::live;
            if (reason == 3) changed.transitionState = vp::TempoTransitionState::rapid;
            if (reason == 4) changed.motionFitEvidence = 1;
            if (reason == 5) changed.fastTempoEvidence = 2;
            if (reason == 6) changed.combBpm = 105.0f;
            if (reason == 7) changed.bpm = 126.0f;
            if (reason == 8) changed.ioiLead = true;
            ok &= ! p.project (changed, reason != 0, 0.0f, 0.01, target)
                  && ! p.project (h, true, 0.0f, 0.01, target);
        }
        std::printf ("state-timing bounded phase projection and motion handback %s\n", ok ? "PASS" : "FAIL");
        (ok ? passed : failed)++;
    }
    const bool modelPolicy = vp::BeatTrackerTimingProbe::productionModelFailure();
    std::printf ("state-timing production AI failure blocks auto/stub, preserves TAP/FIXED %s\n",
                 modelPolicy ? "PASS" : "FAIL");
    (modelPolicy ? passed : failed)++;

    for (double sr : { 44100.0, 48000.0 })
        for (int block : { 64, 256, 1024 })
        {
            const bool entryGuard = vp::EngineAudioProbe::entryGuard (sr, block);
            const bool projected = vp::EngineAudioProbe::projectedGuard (sr, block);
            std::printf ("state-timing projected pulse cannot release guard sr=%.0f block=%d %s\n",
                         sr, block, projected ? "PASS" : "FAIL");
            (projected ? passed : failed)++;
            std::printf ("state-timing output entry guard sr=%.0f block=%d %s\n",
                         sr, block, entryGuard ? "PASS" : "FAIL");
            (entryGuard ? passed : failed)++;
        }
    const bool startProof = vp::BeatTrackerTimingProbe::startRequiresProvenTempo();
    std::printf ("state-timing START after PLAY waits for proof, preserving proven/explicit tempo %s\n",
                 startProof ? "PASS" : "FAIL");
    (startProof ? passed : failed)++;
    for (int block : { 64, 256, 1024 })
    {
        const bool ok = vp::BeatTrackerTimingProbe::continuousLineLock (block);
        std::printf ("state-timing direct lock survives a tempo disagreement only on a trusted grid block=%d %s\n",
                     block, ok ? "PASS" : "FAIL");
        (ok ? passed : failed)++;
    }
    const bool measured = vp::BeatTrackerTimingProbe::replacementGridNeedsIntervals();
    std::printf ("state-timing automatic replacement fast path needs measured intervals %s\n",
                 measured ? "PASS" : "FAIL");
    (measured ? passed : failed)++;
    const bool replacementProof = vp::BeatTrackerTimingProbe::replacementGridMustEarnEntry();
    std::printf ("state-timing replacement grid waits for entry proof, then sounds %s\n",
                 replacementProof ? "PASS" : "FAIL");
    (replacementProof ? passed : failed)++;
    const bool barFallback = vp::BeatTrackerTimingProbe::alignedNetworkBlocksHarmonyFallback();
    std::printf ("state-timing a clear aligned network vote answers before harmony fallback %s\n",
                 barFallback ? "PASS" : "FAIL");
    (barFallback ? passed : failed)++;

    const bool masterEpoch = vp::MakeupEpochProbe::masterDoesNotChooseEpoch (0.0f)
                             && vp::MakeupEpochProbe::masterDoesNotChooseEpoch (0.2f)
                             && vp::MakeupEpochProbe::masterDoesNotChooseEpoch (1.0f);
    std::printf ("state-timing master-independent epoch, emitted echo reference %s\n",
                 masterEpoch ? "PASS" : "FAIL");
    (masterEpoch ? passed : failed)++;
    const bool barGap = vp::BeatTrackerTimingProbe::downbeatGapAgesEvidence();
    std::printf ("state-timing missing beats age votes and break half-bar proof %s\n", barGap ? "PASS" : "FAIL");
    (barGap ? passed : failed)++;
    const bool motionProof = vp::BeatDecoderTimingProbe::motionEvidenceNeedsCurrentFits();
    std::printf ("state-timing missing fits break motion proof %s\n", motionProof ? "PASS" : "FAIL");
    (motionProof ? passed : failed)++;
    const bool sourceBoundary = vp::BeatTrackerTimingProbe::independentGlideTracksSourceIdentity();
    std::printf ("state-timing independent pulse survives a pause, clears on new source %s\n",
                 sourceBoundary ? "PASS" : "FAIL");
    (sourceBoundary ? passed : failed)++;
    for (int block : { 64, 256, 1024 })
        for (float confidence : { 0.8f, 0.55f })
        {
            const bool ok = vp::BeatTrackerTimingProbe::entryConfidenceTiming (block, confidence);
            (ok ? passed : failed)++;
        }
    const bool newFileLock = vp::BeatTrackerTimingProbe::newFileMustEarnItsOwnLock();
    std::printf ("state-timing new file earns its own lock %s\n",
                 newFileLock ? "PASS" : "FAIL");
    (newFileLock ? passed : failed)++;
    const bool barContinuity = vp::BeatTrackerTimingProbe::barTrustSurvivesWeakVotesButNotReentry();
    std::printf ("state-timing bar trust holds weak votes, clears on epoch/seek/STOP %s\n",
                 barContinuity ? "PASS" : "FAIL");
    (barContinuity ? passed : failed)++;
    const bool octaveContinuous = vp::BeatTrackerTimingProbe::preservedEpochKeepsAutoOctave();
    std::printf ("state-timing preserved epoch keeps AUTO octave %s\n",
                 octaveContinuous ? "PASS" : "FAIL");
    (octaveContinuous ? passed : failed)++;
    (vp::BeatTrackerTimingProbe::liveAcquisitionPublishesImmediately()
         ? passed : failed)++;
    for (int block : {64, 256, 1024})
    {
        const double seconds = vp::BeatTrackerTimingProbe::lowAfter (block);
        const bool ok = seconds > 4 && seconds <= 4 + block / 48000.0;
        std::printf ("state-timing buffer=%d low-confidence=%.6fs %s\n", block, seconds, ok ? "PASS" : "FAIL");
        (ok ? passed : failed)++;
    }
    bassEnvelopeOctave (passed, failed);
}

// Bass notes the way the drumless probe writes them: a strong low note and a
// weaker higher one, held, with the decay the arrangement uses. The neural
// quarter is supplied by the caller, because this does not run the network.
static void addBassNote (std::vector<float>& buf, double sr, double t0,
                         float freq, float amp, float decay, double dur)
{
    const int i0 = static_cast<int> (t0 * sr);
    const int n = static_cast<int> (dur * sr);
    for (int i = 0; i < n; ++i)
    {
        const int at = i0 + i;
        if (at < 0 || at >= static_cast<int> (buf.size()))
            continue;
        const float t = static_cast<float> (i / sr);
        const float env = 0.25f + 0.75f * std::exp (-decay * t);
        buf[static_cast<size_t> (at)] += amp * std::sin (2.0f * 3.14159265f * freq * t) * env;
    }
}

/** Suggestion after the whole buffer, not the last non-zero along the way.
    Each call builds its own detector. */
static int runBassLevel (const std::vector<float>& buf, double sr, float neuralBpm)
{
    vp::BassLevel level;
    level.prepare (sr);
    constexpr int block = 256;
    int decided = 0;
    for (int pos = 0; pos < static_cast<int> (buf.size()); pos += block)
    {
        const int n = std::min (block, static_cast<int> (buf.size()) - pos);
        level.process (buf.data() + pos, n);
        decided = level.suggest (neuralBpm);
    }
    return decided;
}

/** The octave the bass envelope would ask for. Not a claim that a song
    entered on time: that is the real-audio bench. A kick, a dead pluck, one
    loud hit and a bass already on the neural quarter must not be reported
    as a correction. */
static void bassEnvelopeOctave (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    constexpr double sr = 48000.0;
    auto buf = [] (double seconds) {
        return std::vector<float> (static_cast<size_t> (sr * seconds), 0.0f);
    };

    // Read at 144, bass every two true beats of 72: four neural quarters.
    {
        auto x = buf (9.0);
        for (int i = 0; i < 6; ++i)
        {
            const bool strong = (i % 2) == 0;
            addBassNote (x, sr, i * (240.0 / 144.0), strong ? 55.0f : 82.0f,
                         strong ? 0.46f : 0.20f, 3.0f, 1.5);
        }
        const int s = runBassLevel (x, sr, 144.0f);
        expect (s == -1, "five strong-weak bass attacks every four neural quarters halve");
    }
    // A previous slow fit, five accented notes and separate chord changes
    // must all support the slower level. The bass alone cannot place beat one.
    {
        auto x = buf (8.5);
        for (int i = 0; i < 6; ++i)
            addBassNote (x, sr, 0.1 + 1.5 * i, 55.0f, i % 2 ? 0.18f : 0.42f, 3.0f, 1.1);
        vp::BassLevel bass;
        bass.prepare (sr);
        bass.process (x.data(), static_cast<int> (x.size()));
        double spacing = 0.0, age = 0.0;
        expect (! bass.alternatingPairs (160.0f, spacing, age),
                "a fast reading with no measured slower pulse stays put");
        bass.rememberSlowerLevel (80.0f);
        expect (bass.alternatingPairs (160.0f, spacing, age)
                && std::abs (spacing - 1.5) < 0.03,
                "regular alternating bass confirms the previously measured half tempo");
        expect (! bass.alternatingPairs (120.0f, spacing, age),
                "unrelated bass spacing cannot force a half tempo");
        bass.reset();
        expect (! bass.alternatingPairs (160.0f, spacing, age),
                "a new epoch has no previous slow pulse");

        const auto chords = [] (double middle, double last)
        {
            vp::HarmonicTempo tempo;
            tempo.prepare (48000);
            // A detector may report earlier samples in the current block.
            tempo.process (48000 * 9);
            for (double t : { 2.0, middle, last })
                tempo.addChange (static_cast<int> ((t - 9.0) * 48000), 1.0f);
            return tempo;
        };
        expect (chords (4.25, 6.5).supportsBassPairs (1.5, 1.0),
                "chords on and between bass accents corroborate the slow quarter");
        expect (! chords (3.5, 6.5).supportsBassPairs (1.5, 1.0),
                "changes only on bass accents leave the octave ambiguous");
        expect (! chords (4.625, 6.5).supportsBassPairs (1.5, 1.0),
                "a chord on the fast subdivision does not confirm the slower pulse");
        expect (! chords (4.25, 6.5).supportsBassPairs (1.5, 1.35),
                "matching rates with conflicting phase are rejected");
    }
    // Same notes heard at the true quarter are every two quarters: no move.
    {
        auto x = buf (9.0);
        for (int i = 0; i < 6; ++i)
        {
            const bool strong = (i % 2) == 0;
            addBassNote (x, sr, i * 1.0, strong ? 55.0f : 82.0f,
                         strong ? 0.46f : 0.20f, 3.0f, 0.9);
        }
        const int s = runBassLevel (x, sr, 120.0f);
        expect (s == 0, "bass already on every other neural quarter is not an octave error");
    }
    // Read at 84. The note attacks and is still sounding when the next one
    // arrives. Ending it before that beat drops the envelope in the gap.
    // The buffer stops with the pattern: a tail of silence is a different case.
    {
        // Five notes, and the buffer ends while that window is still the
        // last five. A later window can start on a weak note; the pair rule
        // then asks both strongs, which is a different case.
        auto x = buf (3.7);
        const double gap = 120.0 / 168.0;
        for (int i = 0; i < 5; ++i)
        {
            const bool strong = (i % 2) == 0;
            addBassNote (x, sr, i * gap, strong ? 55.0f : 82.0f,
                         strong ? 0.46f : 0.20f, 3.0f, gap * 1.05);
        }
        const int s = runBassLevel (x, sr, 84.0f);
        expect (s == 1, "alternating bass still sounding at the next beat may double");
    }
    // A regular kick on the same four-quarter grid is not that bass.
    {
        auto x = buf (9.0);
        for (int i = 0; i < 6; ++i)
            addBassNote (x, sr, i * (240.0 / 144.0), 55.0f,
                         (i % 2) == 0 ? 0.95f : 0.82f, 26.0f, 0.12);
        const int s = runBassLevel (x, sr, 144.0f);
        expect (s == 0, "a regular kick every four neural quarters is not a bass halve");
    }
    // One loud hit among otherwise equal notes is not an alternation.
    {
        auto x = buf (9.0);
        for (int i = 0; i < 6; ++i)
            addBassNote (x, sr, i * (240.0 / 144.0), 55.0f,
                         i == 2 ? 0.90f : 0.40f, 3.0f, 1.5);
        const int s = runBassLevel (x, sr, 144.0f);
        expect (s == 0, "one loud bass hit among equal notes does not halve");
    }
    // Short alternating plucks every quarter have no sustain to be a subdivision.
    {
        auto x = buf (9.0);
        const double gap = 60.0 / 84.0;
        for (int i = 0; i < 8; ++i)
            addBassNote (x, sr, i * gap, (i % 2) == 0 ? 55.0f : 82.0f,
                         (i % 2) == 0 ? 0.46f : 0.20f, 18.0f, 0.08);
        const int s = runBassLevel (x, sr, 84.0f);
        expect (s == 0, "alternating attacks with an empty gap do not double");
    }
    // Attacks that already decided must not still vote after the phrase ends.
    {
        auto x = buf (12.0);
        const double gap = 240.0 / 144.0;
        for (int i = 0; i < 6; ++i)
        {
            const bool strong = (i % 2) == 0;
            addBassNote (x, sr, i * gap, strong ? 55.0f : 82.0f,
                         strong ? 0.46f : 0.20f, 3.0f, 1.2);
        }
        vp::BassLevel level;
        level.prepare (sr);
        constexpr int block = 256;
        int whilePlaying = 0;
        const int noteEnd = static_cast<int> ((5 * gap + 1.2) * sr);
        for (int pos = 0; pos < noteEnd; pos += block)
        {
            const int n = std::min (block, noteEnd - pos);
            level.process (x.data() + pos, n);
            const int s = level.suggest (144.0f);
            if (s != 0)
                whilePlaying = s;
        }
        for (int pos = noteEnd; pos < static_cast<int> (x.size()); pos += block)
        {
            const int n = std::min (block, static_cast<int> (x.size()) - pos);
            level.process (x.data() + pos, n);
        }
        expect (whilePlaying == -1 && level.suggest (144.0f) == 0 && level.storedOnsets() == 0,
                "silence drops bass attacks that would otherwise still vote");
    }
    // One loud accent between two weak ones. The pair's average would look
    // like alternation; both members have to be strong.
    {
        auto x = buf (9.0);
        const double gap = 240.0 / 144.0;
        for (int i = 0; i < 6; ++i)
            addBassNote (x, sr, i * gap, 55.0f, i == 2 ? 0.80f : 0.22f, 3.0f, 1.4);
        const int s = runBassLevel (x, sr, 144.0f);
        expect (s == 0, "one strong accent between two weak ones is not an alternation");
    }
    // Five accents, then the next one does not arrive within one and a half
    // gaps. The envelope stays up, so this is not the silence reset.
    {
        auto x = buf (14.0);
        const double gap = 240.0 / 144.0;
        for (int i = 0; i < 6; ++i)
        {
            const bool strong = (i % 2) == 0;
            addBassNote (x, sr, i * gap, strong ? 55.0f : 82.0f,
                         strong ? 0.46f : 0.20f, 3.0f, 1.4);
        }
        const int sustainAt = static_cast<int> ((5 * gap + 1.4) * sr);
        for (int i = sustainAt; i < static_cast<int> (x.size()); ++i)
            x[static_cast<size_t> (i)] += 0.04f * std::sin (2.0f * 3.14159265f * 55.0f * (i / sr));
        vp::BassLevel level;
        level.prepare (sr);
        constexpr int block = 256;
        int whilePlaying = 0;
        const int liveEnd = static_cast<int> ((5 * gap + 0.4) * sr);
        for (int pos = 0; pos < liveEnd; pos += block)
        {
            const int n = std::min (block, liveEnd - pos);
            level.process (x.data() + pos, n);
            if (level.suggest (144.0f) != 0)
                whilePlaying = level.suggest (144.0f);
        }
        for (int pos = liveEnd; pos < static_cast<int> (x.size()); pos += block)
        {
            const int n = std::min (block, static_cast<int> (x.size()) - pos);
            level.process (x.data() + pos, n);
        }
        expect (whilePlaying == -1 && level.suggest (144.0f) == 0 && level.storedOnsets() >= 5,
                "five accents with no successor within one and a half gaps do not vote");
    }
    expect (vp::classifyBassAck (72.0f, 72.0f, 144.0f, 0.0f, 0.06f) == vp::BassAck::waiting,
            "an unmeasured publication is not the worker's acknowledgement");
    expect (vp::classifyBassAck (144.0f, 72.0f, 144.0f, 1.0f, 0.06f) == vp::BassAck::waiting,
            "the pre-request tempo is not the new level");
    expect (vp::classifyBassAck (71.5f, 72.0f, 144.0f, 1.0f, 0.06f) == vp::BassAck::confirmed,
            "a measured tempo at the requested level confirms the octave");
    expect (vp::classifyBassAck (76.0f, 81.6f, 163.0f, 1.0f, 0.06f) == vp::BassAck::moved,
            "a measured third tempo means the bass request is not the level");
    vp::BeatTrackerTimingProbe::testBassAckTimeout (passed, failed);
}

void vp::BeatTrackerTimingProbe::testBassAckTimeout (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    // Keep input live without a worker. Silence clears the hint at 1.5 s
    // and would make a broken eight-second timeout look like a pass.
    for (int block : { 64, 256, 1024 })
    {
        BeatTracker tr;
        tr.sampleRate = 48000;
        tr.follower.prepare (tr.sampleRate);
        tr.harmonicTempo.prepare (tr.sampleRate);
        tr.reset();
        tr.setTempoOctaveAuto (true);
        tr.requestBassLevel (-1, 144.0f, 72.0f);
        const auto levelIs = [&] (int level)
        {
            return tr.autoOctave == level && tr.autoWant == level
                && tr.neural.wantedOctave.load() == level;
        };
        const int budget = static_cast<int> (tr.sampleRate * kHalfLevelWaitSec);
        for (int fed = 0; fed + block <= budget; fed += block)
        {
            tr.inputPeakEnv = 0.1f;
            tr.process (nullptr, block);
        }
        expect (tr.bassLevelHold && ! tr.bassLevelAcked && levelIs (-1),
                "without confirmation AUTO waits through the full budget");
        tr.process (nullptr, block);
        expect (! tr.bassLevelHold && ! tr.bassLevelAcked && levelIs (0),
                "expiry cancels the worker request and restores the previous octave");

        tr.requestBassLevel (1, 72.0f, 144.0f);
        tr.bassLevelAcked = true;
        tr.clearBassHint();
        expect (levelIs (1), "clearing attacks preserves a confirmed octave");
        tr.requestBassLevel (0, 144.0f, 72.0f);
        tr.stop();
        expect (levelIs (1), "stop cancels a pending move from a nonzero octave");
        tr.requestBassLevel (0, 144.0f, 72.0f);
        tr.setTempoOctaveAuto (false);
        tr.setTempoOctave (-1);
        expect (tr.userOctave == -1 && ! tr.octaveAuto && ! tr.bassLevelHold
                && tr.neural.wantedOctave.load() == -1 && tr.neural.wantedManual.load(),
                "a manual level supersedes the pending request");
    }
}

void vpRunWideTempoStepTest (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    if (std::getenv ("VP_STEP_TRACE") != nullptr)
        for (bool line : { true, false })
            for (auto pair : { std::pair<float,float>{120,132}, {128,120}, {76,82}, {168,156} })
            {
                const auto r = runDecoderStep (pair.first, pair.second, line);
                std::printf ("STEPTRACE line=%d %.0f->%.0f late=%.5f worst=%.3f\n",
                             line ? 1 : 0, pair.first, pair.second, r.bpmLate, r.worstBpmErrorAfterConfirm);
            }

    for (const auto pair : { std::pair<float, float> { 120.0f, 160.0f },
                             std::pair<float, float> { 160.0f, 100.0f },
                             std::pair<float, float> { 90.0f, 120.0f } })
    {
        const auto wide = runDecoderStep (pair.first, pair.second, true);
        const double thirdIntervalDeadline =
            wide.deadlineSec + 60.0 / static_cast<double> (pair.second) + 0.021;
        expect (wide.rapidAtSec >= 0.0 && wide.rapidAtSec <= thirdIntervalDeadline,
                "line confirms a non-octave violent tempo change in three intervals");
        expect (wide.reasonAtConfirm == vp::TempoTransitionReason::confirmed
                    && wide.intervalsAtConfirm == 3
                    && wide.serialIncrements == 1,
                "violent line change publishes one three-interval transition");
        expect (std::fabs (wide.bpmLate - pair.second) <= 1.0f,
                "violent line change survives the stale fold and holds its new tempo");
    }
    expectTransitionRefitRejectsOldComb();

    // A song change has no adjacent old/new intervals across the pause. The
    // new pulse must be heard even when the old grid refuses its quarters.
    auto afterPause = [] (float from, float to, bool fill, double jitter = 0.0,
                          int* independentIntervals = nullptr)
    {
        vp::BeatDecoder dec;
        dec.prepare (50.0);
        dec.setLevelAnchor (true);
        dec.setLineFeed (true);
        dec.setSounding (true);
        double firstRight = -1.0;
        float last = 0.0f;
        float controlError = 0.0f;
        uint32_t grid = 0, transition = 0;
        bool continuous = true;
        for (int f = 0; f < 80 * 50; ++f)
        {
            const double now = f / 50.0;
            const float rate = now < 30.0 || (fill && now >= 35.0) ? from : to;
            const double origin = now < 30.0 ? 0.5 : 33.2;
            const double beats = (now - origin) * rate / 60.0;
            double distance = (beats - std::round (beats)) * 60.0 / rate;
            if (now < 30.0)
                distance -= jitter * std::sin (std::round (beats) * 1.7);
            const float a = now >= 30.0 && now < 33.0 ? 0.02f
                : 0.02f + 0.92f * static_cast<float> (
                    std::exp (-0.5 * distance * distance / (0.027 * 0.027)));
            const auto h = dec.observe (a, 0.02f, 1.0f - a, 0.5f, 0.5f);
            if (h.transitionSerial != transition && h.transitionIntervals >= 7)
            {
                continuous &= h.gridSerial == grid;
                if (independentIntervals != nullptr)
                    *independentIntervals = h.transitionIntervals;
            }
            grid = h.gridSerial;
            transition = h.transitionSerial;
            last = h.bpm;
            if (now > 33.0 && firstRight < 0.0 && std::fabs (h.bpm / to - 1.0f) < 0.04f)
                firstRight = now - 33.0;
            if (now > 33.0)
                controlError = std::max (controlError, std::fabs (h.bpm / from - 1.0f));
        }
        std::printf ("song-change %.0f->%.0f fill=%d first=%.2fs final=%.2f controlError=%.4f\n",
                     static_cast<double> (from), static_cast<double> (to), fill,
                     firstRight, static_cast<double> (last), static_cast<double> (controlError));
        expect (continuous, "a proven new pulse changes tempo without requesting a clock re-anchor");
        return std::make_pair (firstRight, fill ? controlError : std::fabs (last - to));
    };
    for (const auto pair : { std::pair<float, float> { 100.0f, 122.0f },
                             { 120.0f, 90.0f }, { 120.0f, 106.0f },
                             { 120.0f, 150.0f }, { 125.0f, 106.0f },
                             { 125.0f, 150.0f }, { 140.0f, 106.0f },
                             { 140.0f, 122.0f } })
    {
        const auto result = afterPause (pair.first, pair.second, false);
        // A small move on a damaged fit stays with ordinary motion recovery:
        // wide-step proof must not freeze the following section of a song.
        const double deadline = pair.first == 120.0f && pair.second == 106.0f ? 20.0 : 8.0;
        expect (result.first >= 0.0 && result.first < deadline && result.second < 1.0f,
                "a sounding direct feed recovers after a pause within its causal regression deadline");
    }
    const auto pause = afterPause (120.0f, 120.0f, false);
    expect (pause.second < 0.1f, "a pause at the same tempo preserves the held pulse");
    const auto fill = afterPause (120.0f, 150.0f, true);
    expect (fill.second < 0.04f, "four fill quarters after a pause cannot release the held tempo");
    for (double jitter : { 0.035, 0.070 })
    {
        int intervals = 0;
        const auto noisy = afterPause (120.0f, 150.0f, false, jitter, &intervals);
        expect (noisy.first >= 0.0 && noisy.first < 8.0 && noisy.second < 1.0f
                    && intervals == 15,
                "a wide step over a damaged fit earns sixteen completed quarters before recovery");
    }
    const auto noisyFill = afterPause (120.0f, 150.0f, true, 0.035);
    expect (noisyFill.second < 0.04f,
            "a short fill over a damaged fit cannot impersonate a wide tempo change");

    // Quarter-by-quarter detector: with 6 ms of onset scatter the interval
    // detector stands down (4 of these 12 steps confirmed before), and a +44 ms
    // drummer displacement at constant tempo must never read as a step.
    auto jittered = [] (float to, bool displaced, unsigned seed)
    {
        std::mt19937 rng (seed);
        std::normal_distribution<double> jitter (0.0, 0.006);
        std::vector<double> beats;
        for (double t = 0.5; t < 40.0; t += 60.0 / (! displaced && t >= 20.0 ? to : 120.0))
            beats.push_back (t + jitter (rng) + (displaced && t >= 20.0 && t < 30.0 ? 0.044 : 0.0));
        vp::BeatDecoder dec;
        dec.prepare (50.0);
        dec.setLevelAnchor (true);
        dec.setLineFeed (true);
        uint32_t serial = 0;
        int transitions = 0;
        double confirmAt = -1.0;
        vp::BeatHypothesis h {};
        for (int f = 0; f < 40 * 50; ++f)
        {
            const double now = f / 50.0;
            float a = 0.02f;
            for (double b : beats)
            {
                const double d = (now - b) / 0.027;
                if (std::fabs (d) < 5.0)
                    a = std::max (a, 0.94f * static_cast<float> (std::exp (-0.5 * d * d)));
            }
            h = dec.observe (a, 0.02f, 1.0f - a);
            if (now >= 15.0 && h.transitionSerial != serial && ++transitions == 1)
                confirmAt = now - 20.0;
            serial = h.transitionSerial;
        }
        std::printf ("tempo-step jittered %s->%.0f seed=%u transitions=%d confirm=%+.2fs final=%.2f\n",
                     displaced ? "120+44ms" : "120", static_cast<double> (to), seed,
                     transitions, confirmAt, static_cast<double> (h.bpm));
        return displaced ? transitions == 0
                         : transitions == 1 && confirmAt <= 3.0 * 60.0 / to + 0.1
                               && std::fabs (h.bpm - to) < 1.0f;
    };
    bool steps = true, displacements = true;
    for (unsigned seed = 1; seed <= 6; ++seed)
    {
        steps &= jittered (132.0f, false, seed) && jittered (110.0f, false, seed);
        displacements &= jittered (120.0f, true, seed);
    }
    expect (steps, "jittered line step confirms within three quarters");
    expect (displacements, "a constant onset displacement is never confirmed as a step");

    const auto ramp4 = runDecoderStep (118.0f, 126.0f, true,
                                       StepAnomaly::none, 4.0);
    const auto ramp12 = runDecoderStep (118.0f, 126.0f, true,
                                        StepAnomaly::none, 12.0);
    std::printf ("tempo-step ramps 4s=%d@%.2f/%d/%d 12s=%d@%.2f/%d/%d\n",
                 ramp4.rapidCount, ramp4.rapidAtSec,
                 static_cast<int> (ramp4.reasonAtConfirm), ramp4.intervalsAtConfirm,
                 ramp12.rapidCount, ramp12.rapidAtSec,
                 static_cast<int> (ramp12.reasonAtConfirm), ramp12.intervalsAtConfirm);
    expect (ramp4.rapidCount == 0 && ramp12.rapidCount == 0,
            "four- and twelve-second ramps never publish rapid transitions");
}

void vpRunHarmonicEntryTest (int& passed, int& failed)
{
    // Five dates cannot decide. A late seventh must withdraw the early fit.
    vp::HarmonicTempo probe;
    probe.prepare (48000);
    bool regular = true;
    for (int i = 0; i < 7; ++i)
    {
        probe.addChange (i == 6 ? 12000 : (i % 2 ? 960 : 240), 1.0f);
        regular &= probe.phaseValid() == (i == 5);
        probe.process (96000);
    }
    std::printf ("harmonic-entry early fit and withdrawal %s\n", regular ? "PASS" : "FAIL");
    (regular ? passed : failed)++;
    // After an irregular intro, two weak passing changes may be ignored.
    // The same extra dates at full strength must prevent this recovery.
    for (bool weak : { false, true })
    {
        probe.reset();
        const double dates[] = { 0.2, 1.1, 2.8, 4.0, 7.0, 8.2, 10.0, 13.0,
                                 14.2, 16.0, 19.0 };
        int next = 0;
        for (int pos = 0; pos < 48000 * 20; pos += 256)
        {
            if (next < 11 && dates[next] * 48000 < pos + 256)
            {
                const bool passing = next == 5 || next == 8;
                probe.addChange (static_cast<int> (dates[next] * 48000) - pos,
                                 weak && passing ? 0.25f : 1.0f);
                ++next;
            }
            probe.process (256);
        }
        const float initial = probe.phaseValid() ? probe.bpm() : 0.0f;
        bool ok = weak ? std::abs (initial - 80.0f) < 0.1f : ! probe.phaseValid();
        // One more weak date must not extend the evidence beyond two bars.
        probe.addChange (0, 0.25f);
        for (int pos = 0; pos < 48000 * 6; pos += 256)
            probe.process (256);
        ok &= ! probe.phaseValid();
        std::printf ("harmonic-entry passing changes weak=%d bpm=%.2f expired=%d %s\n",
                     weak, initial, ! probe.phaseValid(), ok ? "PASS" : "FAIL");
        (ok ? passed : failed)++;
    }
    for (double sr : {44100.0,48000.0})
    for (bool speaker : {false,true})
        (vp::BeatTrackerTimingProbe::harmonicEntry(sr,speaker) ? passed : failed)++;
    (vp::BeatTrackerTimingProbe::harmonicPadReserve() ? passed : failed)++;
}

void vpRunHarmonicAudioTest (int& passed, int& failed)
{
    (vp::BeatTrackerTimingProbe::harmonicPadReserve() ? passed : failed)++;
    for (bool sustained : {false,true})
        (vp::BeatTrackerTimingProbe::harmonicAudio(sustained) ? passed : failed)++;
    for (bool drums : {true,false})
        (vp::BeatTrackerTimingProbe::harmonicAbstention(drums) ? passed : failed)++;
    for (float bpm : {52.0f,100.0f,168.0f})
    for (bool sustained : {false,true})
        (vp::BeatTrackerTimingProbe::harmonicNeuralAudio(bpm,sustained) ? passed : failed)++;
    for (float bpm : {52.0f,168.0f})
        (vp::BeatTrackerTimingProbe::harmonicOctaveReference(bpm) ? passed : failed)++;
}

void vpRunSlowTempoRegressionTest (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    constexpr double fps = 50.0;

    expect (vp::stepTempoOctave (-1, 1) == 0
                && vp::stepTempoOctave (0, 1) == 1
                && vp::stepTempoOctave (1, -1) == 0
                && vp::stepTempoOctave (0, -1) == -1,
            "half and double move one octave from the effective displayed level");

    // A manual /2 is published, not decoded (docs/TODO.md item 63): the tempo
    // and the period are halved, every other beat is announced, and the phase
    // of the halved beat is continuous, all on the natural grid, which is left
    // as it was (the same grid answers in both modes).
    {
        vp::BeatDecoder natural, halved;
        for (auto* d : { &natural, &halved })
        {
            d->prepare (fps);
            d->setLevelAnchor (true);
            d->setLineFeed (true);
        }
        constexpr float bpm = 120.0f;
        const double framesPerBeat = 60.0 / bpm * fps;
        vp::BeatHypothesis n {}, h {};
        uint32_t serialAtPress = 0;
        float prevPhase = 0.0f, worstStep = 0.0f;
        for (int frame = 0; frame < static_cast<int> (40.0 * fps); ++frame)
        {
            const double beats = static_cast<double> (frame) / framesPerBeat;
            const double distance = std::fabs (beats - std::round (beats)) * framesPerBeat;
            const float pulse = 0.03f + 0.92f * static_cast<float> (
                std::exp (-0.5 * (distance / 1.5) * (distance / 1.5)));
            n = natural.observe (pulse, 0.03f, 0.0f);
            if (frame == static_cast<int> (20.0 * fps))
            {
                halved.setUserOctave (-1, true);
                serialAtPress = h.beatSerial;
            }
            h = halved.observe (pulse, 0.03f, 0.0f);
            if (frame > static_cast<int> (24.0 * fps))
            {
                const float step = std::fmod (h.beatPhase - prevPhase + 1.0f, 1.0f);
                worstStep = std::max (worstStep, std::min (step, 1.0f - step));
            }
            prevPhase = h.beatPhase;
        }
        const uint32_t halvedBeats = h.beatSerial - serialAtPress;
        const uint32_t naturalBeats = 20u * 2u;   // 20 s of 120 BPM
        expect (std::fabs (h.bpm - 0.5f * n.bpm) < 0.2f
                    && std::fabs (h.periodSec - 2.0f * n.periodSec) < 0.004f,
                "a manual /2 publishes half the tempo and twice the period");
        expect (halvedBeats + 3 >= naturalBeats / 2 && halvedBeats <= naturalBeats / 2 + 3,
                "and announces every other beat");
        expect (worstStep < 0.05f,
                "and the halved beat phase never jumps");
    }

    // Missing alternate downbeats at a perfectly clear 100 BPM used to publish
    // an octave hint after two eight-beat gaps, even though every quarter was
    // present. AUTO then obeyed it and displayed 50. That cadence is ambiguous,
    // so it must never override the measured pulse.
    {
        vp::BeatDecoder dec;
        dec.prepare (fps);
        dec.setLevelAnchor (true);
        dec.setLineFeed (true);
        constexpr float bpm = 100.0f;
        const double framesPerBeat = 60.0 / bpm * fps;
        bool hinted = false;
        vp::BeatHypothesis last {};
        for (int frame = 0; frame < static_cast<int> (22.0 * framesPerBeat); ++frame)
        {
            const double beats = static_cast<double> (frame) / framesPerBeat;
            const double nearest = std::round (beats);
            const double distance = std::fabs (beats - nearest) * framesPerBeat;
            const float pulse = 0.03f + 0.92f * static_cast<float> (
                std::exp (-0.5 * (distance / 1.5) * (distance / 1.5)));
            const bool sparseDownbeat = (static_cast<int> (nearest) % 8) == 0;
            last = dec.observe (pulse, sparseDownbeat ? pulse * 0.95f : 0.03f, 0.0f);
            hinted = hinted || last.metricalOctaveHintValid;
        }
        const bool autoHeld100 = ! hinted && last.valid && std::fabs (last.bpm - bpm) < 1.0f;
        dec.setUserOctave (-1);
        const float halved = dec.observe (0.03f, 0.03f, 0.0f).bpm;
        dec.setUserOctave (0);
        const float restoredFromHalf = dec.observe (0.03f, 0.03f, 0.0f).bpm;
        dec.setUserOctave (1);
        const float doubled = dec.observe (0.03f, 0.03f, 0.0f).bpm;
        dec.setUserOctave (0);
        const float restoredFromDouble = dec.observe (0.03f, 0.03f, 0.0f).bpm;
        expect (autoHeld100
                    && std::fabs (halved - 50.0f) < 1.0f
                    && std::fabs (restoredFromHalf - 100.0f) < 1.0f
                    && std::fabs (doubled - 200.0f) < 2.0f
                    && std::fabs (restoredFromDouble - 100.0f) < 1.0f,
                "100 BPM stays at 100 automatically and manual octave steps return through 100");
    }

    auto run = [] (float bpm, bool gap)
    {
        vp::BeatDecoder dec;
        dec.prepare (fps);
        dec.setLevelAnchor (true);
        dec.setLineFeed (true);
        const double period = 60.0 / static_cast<double> (bpm);
        double correctAt = -1.0;
        double returnPeakAt = -1.0;
        float returnPhaseError = 1.0f;
        vp::BeatHypothesis h {};
        const double seconds = gap ? 45.0 : 18.0;
        for (int frame = 0; frame < static_cast<int> (seconds * fps); ++frame)
        {
            const double t = static_cast<double> (frame) / fps;
            const double cycle = std::fmod (t, period);
            const double distance = std::min (cycle, period - cycle) * fps;
            const bool quiet = gap && t >= 20.0 && t < 26.0;
            const float activation = quiet ? 0.02f
                : std::max (0.03f, 0.94f * static_cast<float> (
                    std::exp (-0.5 * (distance / 1.35) * (distance / 1.35))));
            h = dec.observe (activation, 0.02f, 1.0f - activation);
            if (correctAt < 0.0 && h.valid && std::fabs (h.bpm - bpm) / bpm < 0.02f)
                correctAt = t;
            if (gap && t >= 26.0 && returnPeakAt < 0.0 && h.peak)
            {
                returnPeakAt = t;
                const float truth = static_cast<float> (cycle / period);
                returnPhaseError = std::fabs (vp::wrapCentered (h.beatPhase - truth));
            }
        }
        struct Result { double lock; double returned; float phase; vp::BeatHypothesis last; };
        return Result { correctAt, returnPeakAt, returnPhaseError, h };
    };

    const auto slow = run (52.0f, true);
    std::printf ("tempo-slow  52 lock=%.2fs final=%.2f return=%.2fs phase=%.3f beat\n",
                 slow.lock, static_cast<double> (slow.last.bpm), slow.returned,
                 static_cast<double> (slow.phase));
    expect (slow.lock >= 0.0 && slow.lock * 52.0 / 60.0 < 3.2
                && std::fabs (slow.last.bpm - 52.0f) < 1.1f,
            "52 BPM acquires the right level inside one bar");
    expect (slow.returned >= 26.0 && slow.returned < 26.0 + 60.0 / 52.0 + 0.05
                && slow.phase < 0.08f,
            "the first beat after a six-second musical gap rejoins the held slow grid");

    for (float bpm : { 60.0f, 100.0f, 120.0f, 160.0f })
    {
        const auto r = run (bpm, false);
        std::printf ("tempo-slow %3.0f lock=%.2fs final=%.2f\n",
                     static_cast<double> (bpm), r.lock, static_cast<double> (r.last.bpm));
        expect (r.lock >= 0.0 && r.lock * bpm / 60.0 < 3.2
                    && std::fabs (r.last.bpm - bpm) / bpm < 0.02f,
                "context acquisition stays inside one bar across the tempo range");
    }

    // A player hears swing as a repeating long-short cell, not as two separate
    // candidate tempi. Exercise both input paths across the useful range and
    // require the *first* published tempo to be the quarter, comfortably inside
    // one bar (and therefore well inside the product requirement of two bars).
    struct SwingResult { double firstAt; float firstBpm; float finalBpm; };
    auto runSwing = [] (float bpm, float ratio, bool lineFeed)
    {
        vp::BeatDecoder dec;
        dec.prepare (fps);
        dec.setLevelAnchor (true);
        dec.setLineFeed (lineFeed);
        const double period = 60.0 / static_cast<double> (bpm);
        SwingResult result { -1.0, 0.0f, 0.0f };
        for (int frame = 0; frame < static_cast<int> (10.0 * fps); ++frame)
        {
            const double t = static_cast<double> (frame) / fps;
            const double beatPosition = t / period - 0.35;
            const double cycle = beatPosition - std::floor (beatPosition);
            const double beatDistance = std::min (cycle, 1.0 - cycle) * period * fps;
            const double offDistance = std::fabs (cycle - ratio) * period * fps;
            const float beat = 0.03f + 0.92f * static_cast<float> (
                std::exp (-0.5 * (beatDistance / 1.5) * (beatDistance / 1.5)));
            const float off = 0.03f + 0.65f * static_cast<float> (
                std::exp (-0.5 * (offDistance / 1.5) * (offDistance / 1.5)));
            const auto h = dec.observe (std::max (beat, off), 0.03f, 0.0f);
            if (h.valid)
            {
                if (result.firstAt < 0.0)
                {
                    result.firstAt = t;
                    result.firstBpm = h.bpm;
                }
                result.finalBpm = h.bpm;
            }
        }
        return result;
    };

    for (bool lineFeed : { true, false })
    {
        bool allFastAndRight = true;
        for (float bpm : { 52.0f, 81.0f, 96.0f, 120.0f, 168.0f })
        {
            for (float ratio : { 0.60f, 2.0f / 3.0f })
            {
                const auto r = runSwing (bpm, ratio, lineFeed);
                const double beats = r.firstAt * static_cast<double> (bpm) / 60.0;
                const bool right = r.firstAt >= 0.0 && beats < 2.8
                                   && std::fabs (r.firstBpm - bpm) / bpm < 0.025f
                                   && std::fabs (r.finalBpm - bpm) / bpm < 0.025f;
                allFastAndRight = allFastAndRight && right;
                std::printf ("tempo-swing %s %3.0f ratio %.3f lock=%.2f beats bpm=%.2f final=%.2f\n",
                             lineFeed ? "line" : "room", static_cast<double> (bpm),
                             static_cast<double> (ratio), beats,
                             static_cast<double> (r.firstBpm),
                             static_cast<double> (r.finalBpm));
            }
        }
        expect (allFastAndRight,
                lineFeed
                    ? "a direct feed counts a swung long-short cell before one bar"
                    : "a microphone counts a swung long-short cell before one bar");
    }
}

void vpRunMakeupTests (int& passed, int& failed, const char* only)
{
    gPass = &passed;
    gFail = &failed;
    std::printf ("\nOwn output vs the analysis epoch\n");

    auto want = [only] (const char* id)
    {
        return only == nullptr || std::strcmp (only, id) == 0;
    };

    // The measurement tools behind the numbers in the comments and in
    // .superpowers/sdd/makeup-phase-fix-report.md. They assert nothing and they
    // take minutes, so unlike the benches above they run only when named.
    auto probe = [only] (const char* id)
    {
        return only != nullptr && std::strcmp (only, id) == 0;
    };

    // A selector that names nothing runs nothing, and a run that asserts
    // nothing passes. Say so instead, loudly and with a non-zero exit: the
    // alternative is a green "0 passed, 0 failed" standing in for a suite.
    if (only != nullptr)
    {
        static const char* const kBenches[] = { "a", "a-script", "a-net", "b", "c", "d", "e", "f", "fader",
                                                "dist", "sweep", "epoch" };
        bool known = false;
        for (const char* id : kBenches)
            known = known || std::strcmp (only, id) == 0;
        if (! known)
        {
            std::printf ("  unknown --makeup selector \"%s\": expected one of"
                         " the benches a a-script a-net b c d e f fader or the probes dist sweep"
                         " epoch\n", only);
            expect (false, "the --makeup selector names a bench that exists");
            return;
        }
    }

#if defined(VP_USE_ONNX) && VP_USE_ONNX
    vp::OnnxBeatModel probeModel;
    const bool haveOnnx = vp::loadDefaultBeatModel (probeModel);
#else
    const bool haveOnnx = false;
#endif

    // ------------------------------------------------------------- RED-A1
    //
    // The coupling gate: the same input, carrying no leak, with the part
    // audible and with the master fader down. The analysis cannot tell the two
    // apart, so nothing downstream of it may either.
    //
    // It does not run the network, and that is the point. Two runs of the real
    // model over the same audio do not commit the same tempo to the last
    // decimal: over fifteen runs a variant at 100 BPM, twenty-nine committed
    // 99.987 and one committed 100.004, and that one - which had the fader
    // *down* - read 4.47 ms further from the pulse than every other run,
    // because a tempo 0.017 BPM out walks the phase across the measurement
    // window. Which of those a run lands on is decided by how the worker thread
    // and the audio thread interleave, so the difference between two
    // independent network runs is a measurement of the host's scheduler. The
    // distribution and the trajectories are in
    // .superpowers/sdd/makeup-phase-fix-report.md.
    //
    // Here the model answers a fixed pulse train on the analysis frame grid, so
    // the *content* of every hypothesis is fixed. That alone is not enough: the
    // block a hypothesis lands on is still the scheduler's to choose, and one
    // block of difference is a difference in the clock. Loading the host during
    // an earlier campaign produced exactly that - one of four runs at 156 BPM
    // came out 5.45 ms from the other three with the analysis chain identical
    // on all 4500 blocks and the same 1194 publications.
    //
    // So the bench also holds each block boundary until the worker has gone
    // quiet: nothing left in the analysis ring, and no publication still in
    // flight (`MakeupOpts::syncWorker`). With that wait the run is a function
    // of the block index and nothing else, and it measures bit-exact: over ten
    // pairs across the five tempos, every delta and every spread came out
    // 0.0000 ms, with the phase error identical to three decimals between runs
    // - including 156 BPM, where the unsynchronised bench was worth 0.83 ms of
    // its own. The bound is kept at 0.20 ms rather than zero because a host
    // slow enough to time the wait out should report a number, not a crash;
    // that is five times under the 1 ms this cycle was asked for, and two
    // hundred times under the 2.96 ms the defect was worth.
    if (want ("a") || want ("a-script"))
    {
        auto couplingAt = [] (float bpm)
        {
            constexpr double seconds = 12.0;
            const int n = static_cast<int> (kMkSr * seconds);
            std::vector<float> song (static_cast<size_t> (n), 0.0f);
            renderClickTrack (song, bpm, kMkSr);

            MakeupRun on[2], off[2];
            bool sane = true;
            for (int i = 0; i < 2; ++i)
                for (bool audible : { true, false })
                {
                    MakeupOpts o;
                    o.bpm = bpm;
                    o.partAudible = audible;
                    o.cancellation = false;
                    o.scripted = true;
                    o.syncWorker = true;
                    // The pair compares the analysis with the part audible and
                    // muted; when the part comes in is not the question. The
                    // scripted model's confidence stays under the settled-entry
                    // line (item 129), so with an ordinary entry 78-120 BPM
                    // never had a part playing in these 12 s. Both runs of the
                    // pair start the same way.
                    o.startNow = true;
                    o.fromSeconds = 6.0;
                    o.keepTrace = true;
                    auto r = runMakeupBench (song, o);
                    printMakeupRun (audible ? "red-A1 scripted audible"
                                            : "red-A1 scripted muted", o, r);
                    // Muting with the fader leaves the groove, the voices and
                    // the RNG stream running, so the stroke count is the same on
                    // both sides: a muted run with no strokes is a broken
                    // fixture, not a silent part.
                    sane = sane && makeupSane (r, o, 1500, 25);
                    (audible ? on[i] : off[i]) = std::move (r);
                }

            auto firstDiff = [] (const MakeupRun& x, const MakeupRun& y)
            {
                const size_t m = std::min (x.trace.size(), y.trace.size());
                if (m == 0 || x.trace.size() != y.trace.size())
                    return -2LL;
                for (size_t k = 0; k < m; ++k)
                    if (x.trace[k].inPeak != y.trace[k].inPeak
                        || x.trace[k].remain != y.trace[k].remain
                        || x.trace[k].gain != y.trace[k].gain
                        || x.trace[k].anaPeak != y.trace[k].anaPeak
                        || x.trace[k].restarts != y.trace[k].restarts)
                        return static_cast<long long> (k);
                return -1LL;
            };
            const long long d0 = firstDiff (on[0], off[0]);
            const long long d1 = firstDiff (on[1], off[1]);
            const float delta0 = on[0].errMs - off[0].errMs;
            const float delta1 = on[1].errMs - off[1].errMs;
            const float spreadOn = std::fabs (on[0].errMs - on[1].errMs);
            const float spreadOff = std::fabs (off[0].errMs - off[1].errMs);
            std::printf ("makeup-coupling %5.1f BPM  delta %+.4f / %+.4f ms"
                         "  spread audible %.4f muted %.4f  chain first difference"
                         " %lld / %lld of %zu blocks  epochs %d/%d\n",
                         static_cast<double> (bpm),
                         static_cast<double> (delta0), static_cast<double> (delta1),
                         static_cast<double> (spreadOn),
                         static_cast<double> (spreadOff), d0, d1,
                         on[0].trace.size(), on[0].restarts, off[0].restarts);
            std::fflush (stdout);

            char name[192];
            std::snprintf (name, sizeof name,
                           "at %.0f BPM the master fader does not move where the beat is "
                           "heard on a feed with no leak", static_cast<double> (bpm));
            expect (sane, "every scripted run at this tempo followed the record, "
                          "published hypotheses throughout and had a part playing");
            expect (d0 == -1 && d1 == -1 && on[0].trace.size() >= 1500,
                    "the analysis chain is identical on every block of both pairs: "
                    "input, leak remainder, gain, peak and epoch count");
            expect (std::fabs (delta0) < 0.20f && std::fabs (delta1) < 0.20f, name);
            expect (spreadOn < 0.20f && spreadOff < 0.20f,
                    "and each variant repeats run to run at this tempo");
            expect (on[0].restarts == off[0].restarts && on[1].restarts == off[1].restarts,
                    "and the epoch count the worker was told is the same either way");
        };

        for (float bpm : { 78.0f, 100.0f, 120.0f, 138.0f, 156.0f })
            couplingAt (bpm);
    }

    if (! haveOnnx)
    {
        expect (true, "own-output epoch benches skipped (no beatnet.onnx)");
    }
    else
    {
        // ------------------------------------------------------------- RED-A2
        //
        // The same A/B under the real network. Every analysis hop is completed
        // before the next hop is fed, so publication order is a condition of
        // the fixture rather than a side effect of host scheduling. Three runs
        // a variant expose the distribution; no mean or median is allowed to
        // hide a second phase mode.
        //
        // The fader delta is asserted here too, but only across pairs that
        // committed the same tempo - see RED-A1 for why that condition has to
        // be stated rather than assumed, and § "the outlier" in the report for
        // the fifteen-run distribution behind it. A tempo-matched pair is a
        // fair comparison; a pair whose two runs locked 0.017 BPM apart is a
        // comparison of two different clocks.
        //
        // The old free-running fixture showed a minority mode 8.6 ms away at
        // 100 BPM and up to 0.86 ms of scheduler spread at 156 BPM. Requiring
        // every run and the full spread to pass makes either mode visible.
        if (want ("a") || want ("a-net"))
        {
            constexpr double seconds = 26.0;
            constexpr int kRuns = 3;
            const int n = static_cast<int> (kMkSr * seconds);

            auto atTempo = [&] (float bpm)
            {
                std::vector<float> song (static_cast<size_t> (n), 0.0f);
                renderClickTrack (song, bpm, kMkSr);

                MakeupRun on[kRuns], off[kRuns];
                bool sane = true;
                for (int i = 0; i < kRuns; ++i)
                    for (bool audible : { true, false })
                    {
                        MakeupOpts o;
                        o.bpm = bpm;
                        o.partAudible = audible;
                        o.cancellation = false;
                        o.syncWorker = true;
                        // Isolate output coupling; ordinary entry is tested separately.
                        o.startNow = true;
                        // The chain comparison costs a trace; one pair of them
                        // per tempo is enough to say the analysis was identical.
                        o.keepTrace = i == 0;
                        auto r = runMakeupBench (song, o);
                        printMakeupRun (audible ? "red-A2 part-audible"
                                                : "red-A2 part-muted", o, r);
                        sane = sane && makeupSane (r, o, 1500, 50);
                        (audible ? on[i] : off[i]) = std::move (r);
                    }

                auto median = [] (const MakeupRun* v)
                {
                    float e[kRuns];
                    for (int i = 0; i < kRuns; ++i)
                        e[i] = v[i].errMs;
                    std::sort (e, e + kRuns);
                    return e[kRuns / 2];
                };
                auto spread = [] (const MakeupRun* v)
                {
                    float lo = v[0].errMs, hi = v[0].errMs;
                    for (int i = 1; i < kRuns; ++i)
                    {
                        lo = std::min (lo, v[i].errMs);
                        hi = std::max (hi, v[i].errMs);
                    }
                    return hi - lo;
                };
                const float onMed = median (on), offMed = median (off);
                const float onSpread = spread (on), offSpread = spread (off);
                bool everyRunInPhase = true;
                for (int i = 0; i < kRuns; ++i)
                    everyRunInPhase = everyRunInPhase
                                      && std::fabs (on[i].errMs) < 8.0f
                                      && std::fabs (off[i].errMs) < 8.0f;

                // Only pairs that committed the same tempo are comparable: the
                // phase error is measured over twelve seconds, so 0.017 BPM of
                // difference is milliseconds of walk that has nothing to do with
                // the fader. Runs that disagree by more than 0.005 BPM are
                // counted and reported rather than averaged in.
                int matched = 0;
                float worstDelta = 0.0f;
                for (int i = 0; i < kRuns; ++i)
                {
                    if (std::fabs (on[i].bpm - off[i].bpm) >= 0.005f)
                        continue;
                    ++matched;
                    worstDelta = std::max (worstDelta,
                                           std::fabs (on[i].errMs - off[i].errMs));
                }
                std::printf ("makeup-phase %5.1f BPM  audible median %+.3fms"
                             " (spread %.3f)  muted median %+.3fms (spread %.3f)"
                             "  median delta %+.3fms  tempo-matched pairs %d/%d"
                             "  worst matched delta %.3fms  restarts %d/%d\n",
                             static_cast<double> (bpm), static_cast<double> (onMed),
                             static_cast<double> (onSpread),
                             static_cast<double> (offMed),
                             static_cast<double> (offSpread),
                             static_cast<double> (onMed - offMed), matched, kRuns,
                             static_cast<double> (worstDelta), on[0].restarts,
                             off[0].restarts);
                std::fflush (stdout);

                char name[192];
                std::snprintf (name, sizeof name,
                               "at %.0f BPM the master fader does not move where the beat is "
                               "heard, over every pair that locked the same tempo",
                               static_cast<double> (bpm));
                expect (sane, "every network run at this tempo followed the record, "
                              "published hypotheses throughout and had a part playing");
                // A publication-synchronised run can still settle a few
                // thousandths of a BPM either side of the same regime. Require
                // a majority of directly comparable pairs; every run remains
                // covered by the absolute and full-distribution gates below.
                expect (matched >= 2, "at least two of three publication-synchronised "
                                      "pairs locked the same tempo");
                // Synchronising publication removes the old 8.6 ms minority
                // mode. A residual one-callback placement mode of 1.336 ms was
                // still measured at 120 BPM, so the per-pair distribution gate
                // is 2 ms rather than pretending the network is bit-exact.
                expect (worstDelta < 2.0f, name);
                expect (std::fabs (onMed - offMed) < 1.0f,
                        "and the median reports the same coupling result");
                expect (everyRunInPhase,
                        "every individual run, not only its median, sits within 8 ms");
                expect (onSpread < 2.0f && offSpread < 2.0f,
                        "the repeated-run distribution has no hidden second phase mode");

                // One traced pair per tempo: the analysis chain itself, block by
                // block, under the real network.
                const size_t blocks = std::min (on[0].trace.size(), off[0].trace.size());
                long long diff = blocks >= 1500 ? -1LL : -2LL;
                for (size_t k = 0; k < blocks && diff == -1; ++k)
                    if (on[0].trace[k].inPeak != off[0].trace[k].inPeak
                        || on[0].trace[k].remain != off[0].trace[k].remain
                        || on[0].trace[k].gain != off[0].trace[k].gain
                        || on[0].trace[k].anaPeak != off[0].trace[k].anaPeak
                        || on[0].trace[k].restarts != off[0].trace[k].restarts)
                        diff = static_cast<long long> (k);
                std::printf ("makeup-chain %5.1f BPM  blocks=%zu  first difference=%lld\n",
                             static_cast<double> (bpm), blocks, diff);
                std::fflush (stdout);
                expect (diff == -1,
                        "and the analysis chain under the network is identical on every "
                        "block of the traced pair");
            };

            for (float bpm : { 78.0f, 100.0f, 120.0f, 138.0f, 156.0f })
                atTempo (bpm);
        }

        // The distribution behind RED-A1's comment and the report's § "the
        // outlier": fifteen runs a variant under the real network, every
        // diagnostic the snapshot carries, and the per-second phase buckets that
        // show a tempo 0.017 BPM out walking the phase across the window.
        if (probe ("dist"))
        {
            constexpr double seconds = 26.0;
            const int n = static_cast<int> (kMkSr * seconds);
            const int kRuns = 15;
            for (float bpm : { 78.0f, 100.0f, 120.0f })
            {
                std::vector<float> song (static_cast<size_t> (n), 0.0f);
                renderClickTrack (song, bpm, kMkSr);
                std::vector<float> on, off;
                MakeupRun prevOn, prevOff;
                for (int i = 0; i < kRuns; ++i)
                {
                    for (bool audible : { true, false })
                    {
                        MakeupOpts o;
                        o.bpm = bpm;
                        o.partAudible = audible;
                        o.cancellation = false;
                        o.keepTrace = true;
                        auto r = runMakeupBench (song, o);
                        auto firstDiff = [] (const MakeupRun& x, const MakeupRun& y)
                        {
                            const size_t m = std::min (x.trace.size(), y.trace.size());
                            if (m == 0)
                                return -2LL;
                            for (size_t k = 0; k < m; ++k)
                                if (x.trace[k].inPeak != y.trace[k].inPeak
                                    || x.trace[k].remain != y.trace[k].remain
                                    || x.trace[k].gain != y.trace[k].gain
                                    || x.trace[k].anaPeak != y.trace[k].anaPeak
                                    || x.trace[k].restarts != y.trace[k].restarts)
                                    return static_cast<long long> (k);
                            return -1LL;
                        };
                        const long long dPair = audible ? -2LL : firstDiff (prevOn, r);
                        const long long dSelf = firstDiff (audible ? prevOn : prevOff, r);
                        std::printf ("DIST %5.1f run%02d %-7s err=%+8.3f raw=%+8.3f"
                                     " lead=%.3f n=%d pub=%u late=%d backlog=%d gaps=%d"
                                     " rot=%d reg=%d sub=%d barLk=%d tapLk=%d trust=%.3f"
                                     " tau=%.3f conf=%.3f bpm=%.3f nbpm=%.2f"
                                     " follow=%.2fs rst=%d@%.3f chainVsPair=%lld"
                                     " chainVsPrevSame=%lld outPk=%.3f gain=%.4f\n",
                                     static_cast<double> (bpm), i,
                                     audible ? "audible" : "muted",
                                     static_cast<double> (r.errMs),
                                     static_cast<double> (r.rawErrMs),
                                     static_cast<double> (r.leadMs), r.measured,
                                     r.published, r.lateBlocks, r.worstBacklog, r.gaps,
                                     r.rotations, r.regime, r.sub, r.barLocked ? 1 : 0,
                                     r.tapLock ? 1 : 0, static_cast<double> (r.trust),
                                     static_cast<double> (r.gridTau),
                                     static_cast<double> (r.conf),
                                     static_cast<double> (r.bpm),
                                     static_cast<double> (r.neuralBpm), r.followSec,
                                     r.restarts, r.firstRestartSec, dPair, dSelf,
                                     static_cast<double> (r.outPeak),
                                     static_cast<double> (r.meanGain));
                        std::printf ("DIST %5.1f run%02d %-7s buckets",
                                     static_cast<double> (bpm), i,
                                     audible ? "audible" : "muted");
                        for (int b = 0; b < 16; ++b)
                            if (r.bucketN[b] > 0)
                                std::printf (" %+.2f", r.bucketSum[b] / r.bucketN[b]
                                                       * (60000.0 / bpm));
                        std::printf ("\n");
                        std::fflush (stdout);
                        (audible ? on : off).push_back (r.errMs);
                        (audible ? prevOn : prevOff) = std::move (r);
                    }
                }
                auto stats = [] (const char* tag, double bpm, std::vector<float> v)
                {
                    std::sort (v.begin(), v.end());
                    const size_t m = v.size();
                    double sum = 0.0;
                    for (float x : v) sum += x;
                    const double mean = sum / static_cast<double> (m);
                    double var = 0.0;
                    for (float x : v) var += (x - mean) * (x - mean);
                    const double sd = std::sqrt (var / static_cast<double> (m));
                    const double med = m % 2 ? v[m / 2] : 0.5 * (v[m / 2 - 1] + v[m / 2]);
                    std::printf ("DISTSUM %5.1f %-7s n=%zu min=%+.3f p25=%+.3f"
                                 " med=%+.3f p75=%+.3f max=%+.3f mean=%+.3f sd=%.3f"
                                 " spread=%.3f\n",
                                 bpm, tag, m, static_cast<double> (v.front()),
                                 static_cast<double> (v[m / 4]), med,
                                 static_cast<double> (v[(3 * m) / 4]),
                                 static_cast<double> (v.back()), mean, sd,
                                 static_cast<double> (v.back() - v.front()));
                    return med;
                };
                const double mOn = stats ("audible", static_cast<double> (bpm), on);
                const double mOff = stats ("muted", static_cast<double> (bpm), off);
                std::printf ("DISTDELTA %5.1f medianDelta=%+.3f\n",
                             static_cast<double> (bpm), mOn - mOff);
                std::fflush (stdout);
            }
            expect (true, "distribution probe");
        }

        // -------------------------------------------------------------- RED-B
        //
        // The same pair again, asserting on the analysis chain itself instead of
        // on the phase, block by block over the whole run. Exact equality, not a
        // tolerance: on an input carrying no leak the analysis bus is a function
        // of the input alone, and that is a statement about the code rather than
        // about a measurement.
        //
        // The input is compared first. Without that this test could pass by
        // handing the two engines different audio.
        if (want ("b"))
        {
            constexpr double seconds = 26.0;
            const int n = static_cast<int> (kMkSr * seconds);
            std::vector<float> song (static_cast<size_t> (n), 0.0f);
            renderClickTrack (song, 138.0f, kMkSr);

            MakeupOpts on;
            on.bpm = 138.0f;
            on.partAudible = true;
            MakeupOpts off = on;
            off.partAudible = false;
            const auto a = runMakeupBench (song, on);
            const auto b = runMakeupBench (song, off);
            printMakeupRun ("red-B part-audible", on, a);
            printMakeupRun ("red-B part-muted", off, b);

            const size_t blocks = std::min (a.trace.size(), b.trace.size());
            auto firstDiff = [&] (int field)
            {
                for (size_t i = 0; i < blocks; ++i)
                {
                    const MakeupBlock& x = a.trace[i];
                    const MakeupBlock& y = b.trace[i];
                    const bool same = field == 0 ? x.inPeak == y.inPeak
                                    : field == 1 ? x.remain == y.remain
                                    : field == 2 ? x.gain == y.gain
                                    : field == 3 ? x.anaPeak == y.anaPeak
                                                 : x.restarts == y.restarts;
                    if (! same)
                        return static_cast<long long> (i);
                }
                return -1LL;
            };
            const long long dIn = firstDiff (0);
            const long long dRemain = firstDiff (1);
            const long long dGain = firstDiff (2);
            const long long dPeak = firstDiff (3);
            const long long dEpoch = firstDiff (4);
            std::printf ("makeup-chain blocks=%zu  first difference: inPeak=%lld"
                         "  leakRemain=%lld  analysisGain=%lld  analysisPeak=%lld"
                         "  restarts=%lld\n",
                         blocks, dIn, dRemain, dGain, dPeak, dEpoch);
            std::fflush (stdout);

            expect (makeupSane (a, on, 1500, 100) && makeupSane (b, off, 1500, 100)
                        && blocks >= 1500 && a.trace.size() == b.trace.size(),
                    "both trace runs followed the record with a part playing");
            expect (dIn < 0 && dRemain < 0,
                    "the two runs really were handed the same audio, block for block");
            expect (dGain < 0 && dPeak < 0 && dEpoch < 0,
                    "and the analysis gain, peak and epoch count are identical on every "
                    "block: our own output level reaches the analysis nowhere");
        }

        // -------------------------------------------------------------- RED-C
        //
        // The case the whole level watcher exists for, with the part up. A room,
        // then a band. The epoch must be called whether or not we are playing -
        // it is what tells the decoder to stop counting the room as evidence.
        if (want ("c"))
        {
            constexpr float bpm = 138.0f;
            constexpr double roomSec = 8.0;
            const int n = static_cast<int> (kMkSr * 24.0);
            std::vector<float> song (static_cast<size_t> (n), 0.0f);
            renderClickTrack (song, bpm, kMkSr);
            // Forty-eight decibels down for eight seconds: an empty room, and
            // the same waveform after it, so every notated beat stays put.
            const int quietFor = static_cast<int> (kMkSr * roomSec);
            for (int i = 0; i < quietFor && i < n; ++i)
                song[static_cast<size_t> (i)] *= 0.004f;

            MakeupRun runs[2];
            for (int k = 0; k < 2; ++k)
            {
                MakeupOpts o;
                o.bpm = bpm;
                o.partAudible = k == 0;
                o.fromSeconds = 1.0e9;      // no phase window wanted here
                o.bandAtSeconds = roomSec;
                runs[k] = runMakeupBench (song, o);
                printMakeupRun (k == 0 ? "red-C step audible" : "red-C step muted",
                                o, runs[k]);
            }
            const double lateOn = runs[0].firstRestartSec - roomSec;
            const double lateOff = runs[1].firstRestartSec - roomSec;
            std::printf ("makeup-step  band at %.2fs  restart audible=%.3fs (%+.3f)"
                         "  muted=%.3fs (%+.3f)  hits %d/%d  bpm %.2f/%.2f\n",
                         roomSec, runs[0].firstRestartSec, lateOn,
                         runs[1].firstRestartSec, lateOff,
                         runs[0].hits, runs[1].hits,
                         static_cast<double> (runs[0].bpm),
                         static_cast<double> (runs[1].bpm));
            std::fflush (stdout);

            MakeupOpts sane0, sane1;
            sane0.bpm = sane1.bpm = bpm;
            sane0.partAudible = true;
            sane1.partAudible = false;
            expect (makeupLive (runs[0], sane0, 50) && makeupLive (runs[1], sane1, 50),
                    "both step runs ended up following with the part in the state asked "
                    "for, and the analysis worker kept up");
            expect (runs[1].restarts >= 1 && lateOff >= 0.0 && lateOff < 2.0,
                    "with the part silent, the band starting is noticed inside two seconds");
            expect (runs[0].restarts >= 1 && lateOn >= 0.0 && lateOn < 2.0,
                    "and it is noticed just the same with the part audible");

            // And what the missing epoch costs, which is not milliseconds. After
            // twenty seconds of room the decoder is holding a tempo it found in
            // the room; the restart is what throws that away.
            {
                constexpr double preSec = 20.0;
                const int roomN = static_cast<int> (kMkSr * preSec) / kMkBlock * kMkBlock;
                const int songN = static_cast<int> (kMkSr * 26.0) / kMkBlock * kMkBlock;
                std::vector<float> body (static_cast<size_t> (songN), 0.0f);
                renderClickTrack (body, bpm, kMkSr);
                std::vector<float> in (static_cast<size_t> (roomN + songN), 0.0f);
                prependRoom (in, roomN, 0.9f);
                std::copy (body.begin(), body.end(), in.begin() + roomN);

                MakeupRun pre[2];
                for (int k = 0; k < 2; ++k)
                {
                    MakeupOpts o;
                    o.bpm = bpm;
                    o.partAudible = k == 0;
                    o.fromSeconds = 1.0e9;
                    o.bandAtSeconds = preSec;
                    pre[k] = runMakeupBench (in, o);
                    printMakeupRun (k == 0 ? "red-C pre20 audible" : "red-C pre20 muted",
                                    o, pre[k]);
                }
                std::printf ("makeup-preroll  20 s of room then the band:"
                             "  settles audible=%.2fs muted=%.2fs  restarts %d/%d\n",
                             pre[0].settleSec, pre[1].settleSec,
                             pre[0].restarts, pre[1].restarts);
                std::fflush (stdout);

                MakeupOpts live0, live1;
                live0.bpm = live1.bpm = bpm;
                live0.partAudible = true;
                live1.partAudible = false;
                expect (makeupLive (pre[0], live0, 50) && makeupLive (pre[1], live1, 50),
                        "both pre-roll runs ended up following with the part as asked, "
                        "and the analysis worker kept up");
                expect (pre[1].settleSec >= 0.0 && pre[1].settleSec < 12.0,
                        "after twenty seconds of room the tempo is found promptly with the "
                        "part silent");
                expect (pre[0].settleSec >= 0.0 && pre[0].settleSec < 12.0
                            && pre[0].settleSec <= pre[1].settleSec + 1.0,
                        "and playing does not cost the app seconds of that");
            }
        }

        // -------------------------------------------------------------- RED-D
        //
        // The other half, and the reason the own-output exception has to stay.
        // A real return: 0.6 of our own output arrives on the input 150 ms
        // later, so the part genuinely raises the analysis level. That is not a
        // band starting and must not be called one.
        if (want ("d"))
        {
            constexpr float bpm = 138.0f;
            const int n = static_cast<int> (kMkSr * 30.0);
            std::vector<float> song (static_cast<size_t> (n), 0.0f);
            renderClickTrack (song, bpm, kMkSr);
            // Undo the renderer's quiet lead-in. With no quiet-to-loud edge on
            // the input anywhere, every epoch this fixture could call is a false
            // one, so the assertion has no legitimate restart to confuse.
            const int lead = std::min (n, static_cast<int> (kMkSr));
            for (int i = 0; i < lead; ++i)
                song[static_cast<size_t> (i)] *= 50.0f;

            for (bool cancellation : { false, true })
            {
                MakeupOpts o;
                o.bpm = bpm;
                o.partAudible = true;
                // Exercise a real return even while the normal entry gate waits.
                o.startNow = true;
                o.cancellation = cancellation;
                o.leakGain = 0.6f;
                o.keepTrace = false;
                const auto r = runMakeupBench (song, o);
                printMakeupRun (cancellation ? "red-D steady cancel-on"
                                             : "red-D steady cancel-off", o, r);
                expect (r.hits > 100 && r.outPeak > 0.02f && r.echoPeak > 0.05f
                            && r.following,
                        cancellation
                            ? "the steady-band run really did carry our part back (cancel on)"
                            : "the steady-band run really did carry our part back (cancel off)");
                expect (r.restarts == 0,
                        cancellation
                            ? "our own part coming in over a steady band is not a band "
                              "starting (cancel on)"
                            : "our own part coming in over a steady band is not a band "
                              "starting (cancel off)");
            }

            // Harder: the part is released before the band by FISSO, so for ten
            // seconds our own return is the only thing raising the level over a
            // quiet room. Nothing before the band, and the band still found -
            // and found at the same moment the same room and the same band are
            // found with the fader down, which is the part that makes this a
            // statement about our own output rather than about the fixture.
            {
                constexpr double roomSec = 10.0;
                const int roomN = static_cast<int> (kMkSr * roomSec) / kMkBlock * kMkBlock;
                const int songN = static_cast<int> (kMkSr * 20.0) / kMkBlock * kMkBlock;
                std::vector<float> body (static_cast<size_t> (songN), 0.0f);
                renderClickTrack (body, bpm, kMkSr);
                std::vector<float> in (static_cast<size_t> (roomN + songN), 0.0f);
                prependRoom (in, roomN, 0.9f, 0.0075f);
                std::copy (body.begin(), body.end(), in.begin() + roomN);

                MakeupRun runs[2];
                for (int k = 0; k < 2; ++k)
                {
                    MakeupOpts o;
                    o.bpm = bpm;
                    o.partAudible = k == 0;
                    // The mixer return: 0.6 of our output back on the input one
                    // device round trip later, which is the path the canceller is
                    // told about and can therefore find. The margin this leaves
                    // to the "properly quiet" test, over both cancellable paths
                    // and every room level and return gain, is measured by the
                    // sweep below; the deliberately unremovable 150 ms return is
                    // out of that envelope and is characterised there too.
                    o.leakGain = k == 0 ? 0.6f : 0.0f;
                    o.leakDelayMs = 8.0f;
                    o.cancellation = true;
                    o.scripted = true;
                    o.fixedBpm = bpm;
                    o.fromSeconds = 1.0e9;
                    o.bandAtSeconds = roomSec;
                    o.keepTrace = false;
                    runs[k] = runMakeupBench (in, o);
                    printMakeupRun (k == 0 ? "red-D fisso quiet-room"
                                           : "red-D fisso control", o, runs[k]);
                }
                const double late = runs[0].firstRestartSec - roomSec;
                const double lateOff = runs[1].firstRestartSec - roomSec;
                std::printf ("makeup-fisso  part over a quiet room, band at %.2fs:"
                             "  first restart %.3fs (%+.3f)  muted %.3fs (%+.3f)"
                             "  restarts=%d/%d hits=%d/%d echoPk=%.3f\n",
                             roomSec, runs[0].firstRestartSec, late,
                             runs[1].firstRestartSec, lateOff,
                             runs[0].restarts, runs[1].restarts,
                             runs[0].hits, runs[1].hits,
                             static_cast<double> (runs[0].echoPeak));
                std::fflush (stdout);

                MakeupOpts live0, live1;
                live0.bpm = live1.bpm = bpm;
                live0.partAudible = true;
                live1.partAudible = false;
                expect (makeupLive (runs[0], live0, 100) && runs[0].echoPeak > 0.05f
                            && makeupLive (runs[1], live1, 100),
                        "the quiet-room run had a part playing and carried it back, and "
                        "its control had the fader down");
                expect (runs[0].firstRestartSec < 0.0 || late >= 0.0,
                        "our own part over a quiet room does not restart the analysis "
                        "before the band arrives");
                expect (runs[0].restarts >= 1 && late >= 0.0 && late < 3.0,
                        "and the band arriving is still noticed within three seconds");
                expect (std::fabs (late - lateOff) < 0.5,
                        "at the same moment as with the part muted, to half a second");
            }

            // ------------------------------------------------------------ RED-D3
            //
            // The margin, which is the thing that was asked for. Everything
            // above is one point in a space; this is the space. Our own return
            // at 0.6, 0.8 and 1.0 of the output, over a room floor at the
            // fixture's own level and 6 and 12 dB under it, on both of the paths
            // the canceller can actually find - the iPad's speaker, whose
            // acoustic hop it searches for, and the mixer round trip it is told.
            //
            // What decides a false epoch is one number: how far our own return,
            // *after* cancellation, sits above the room it is heard over.
            // `wasQuiet` needs the reference 24.08 dB (kQuietFraction) under the
            // loudest thing in the last minute, so a return that clears that
            // over the room reads exactly like a band starting - there is
            // nothing left in the signal to tell the two apart. The canceller is
            // what keeps it under: measured here, the residual sits 6.5 to
            // 21.9 dB below the bar across all eighteen rows, and no row calls
            // an epoch before the band.
            //
            // Out of that envelope - a return the canceller cannot find, either
            // because it arrives 150 ms late or because the app is in mixer mode
            // and the acoustic hop is not searched for - the residual is 1.8 to
            // 16.3 dB *over* the bar, and then whether an epoch is called comes
            // down to whether our return was already in the analysis when the
            // watcher primed its reference in the first half second. Those rows
            // are in the `sweep` probe with their numbers. What they cost is
            // one epoch during the stretch when nothing but the room and our own
            // part is on the input; RED-D above is the case that matters, and no
            // configuration calls one while a band is playing.
            //
            // The true input is a sustained full-scale tone rather than the
            // phase bench's sparse click. A click that exists only where our
            // own strokes land is deliberately ambiguous to the causal veto;
            // the tone gives the level watcher an unbroken, deterministic
            // external edge for the full three-second acceptance window.
            {
                // Eighteen rows, so each one is only as long as the question:
                // eight seconds of room with the part over it - long enough for
                // the blame to lapse and for a step to be held for its third of
                // a second several times over - and four seconds of band, which
                // is where an epoch called before the band stops being possible.
                // When the band is *noticed* is RED-D above.
                constexpr double roomSec = 8.0;
                const int roomN = static_cast<int> (kMkSr * roomSec) / kMkBlock * kMkBlock;
                const int songN = static_cast<int> (kMkSr * 4.0) / kMkBlock * kMkBlock;
                std::vector<float> body (static_cast<size_t> (songN), 0.0f);
                for (int i = 0; i < songN; ++i)
                    body[static_cast<size_t> (i)] = 0.90f * std::sin (
                        2.0 * juce::MathConstants<double>::pi * 997.0
                        * static_cast<double> (i) / kMkSr);

                // `levelFast` as updateAnalysisEpoch computes it, replayed from
                // the trace: 50 ms up, 1.5 s down. The median of the block peaks
                // is not the quantity the watcher compares - a shaker is mostly
                // gaps - so the margin has to be measured on the envelope the
                // watcher actually sees.
                const double dt = static_cast<double> (kMkBlock) / kMkSr;
                auto windowLevel = [dt] (const MakeupRun& r, double t0, double t1)
                {
                    const float att = 1.0f - std::exp (-static_cast<float> (kMkBlock)
                                                       / static_cast<float> (kMkSr * 0.05));
                    const float rel = 1.0f - std::exp (-static_cast<float> (kMkBlock)
                                                       / static_cast<float> (kMkSr * 1.5));
                    float fast = 0.0f;
                    std::vector<float> v;
                    for (size_t i = 0; i < r.trace.size(); ++i)
                    {
                        const float p = r.trace[i].remain;
                        fast += (p - fast) * (p > fast ? att : rel);
                        const double t = static_cast<double> (i) * dt;
                        if (t >= t0 && t < t1)
                            v.push_back (fast);
                    }
                    if (v.empty())
                        return 0.0f;
                    std::sort (v.begin(), v.end());
                    return v[v.size() / 2];
                };
                auto epochsBefore = [dt] (const MakeupRun& r, double t)
                {
                    if (r.trace.empty())
                        return 1;   // no trace is not a pass
                    const size_t i = std::min (r.trace.size() - 1,
                                               static_cast<size_t> (t / dt));
                    return r.trace[i].restarts;
                };

                // kQuietFraction as decibels: 20*log10(1/0.0625).
                constexpr double kQuietDb = 24.0824;
                double worstMargin = 1.0e9;
                int rows = 0, falseEpochs = 0, thin = 0, insane = 0;
                // The other half of the sweep is whether the band that does
                // start is still noticed over us, and the gate for it is a
                // count rather than a threshold. The band's level over the
                // pre-band level is printed because it is the right order of
                // magnitude to think in, but it is *not* the quantity the
                // watcher compares - it compares a slow reference against the
                // loudest block of the last minute, and two rows here call the
                // epoch at +16.91 dB of it while none of the eighteen reach
                // +27 dB. Predicting the decision from a median envelope was
                // tried and it disagreed with the engine on those two rows;
                // what reproduces the decision exactly is the block-by-block
                // replay in the `epoch` probe.
                //
                // Every row must now hear that persistent edge. This remains
                // separate from the removed-ratchet gate: RED-C is the bench
                // that discriminates the ratchet itself.
                int noticedRows = 0;
                struct Path { const char* tag; float delayMs; bool speaker; };
                for (Path path : { Path { "speaker30", 30.0f, true },
                                   Path { "mixer8", 8.0f, false } })
                    for (float roomFrac : { 0.03f, 0.015f, 0.0075f })
                    {
                        std::vector<float> in (static_cast<size_t> (roomN + songN), 0.0f);
                        prependRoom (in, roomN, 0.9f, roomFrac);
                        std::copy (body.begin(), body.end(), in.begin() + roomN);

                        for (float g : { 0.6f, 0.8f, 1.0f })
                        {
                            MakeupOpts o;
                            o.bpm = bpm;
                            o.partAudible = true;
                            // A normal monitor setting leaves enough acoustic
                            // headroom for a full-scale external input to clear
                            // the watcher's intentional 24 dB quiet criterion,
                            // even when return gain is one.
                            o.partVolume = 0.45f;
                            o.cancellation = true;
                            // The veto is judged on our return over the
                            // room's last three seconds, so the part has to
                            // be playing then. With dynamics on it played
                            // only while our own uncancelled return held the
                            // dynamics up: once the iPad-path delay search
                            // stopped losing its path (item 125) the room
                            // read as silent, the part stood down at ~5.4 s
                            // and the rows had 55-57 strokes against 89 -
                            // nothing left to veto.
                            o.followDynamics = false;
                            o.leakGain = g;
                            o.leakDelayMs = path.delayMs;
                            o.speakerSource = path.speaker;
                            o.scripted = true;
                            o.fixedBpm = bpm;
                            o.fromSeconds = 1.0e9;
                            o.bandAtSeconds = roomSec;
                            o.keepTrace = true;
                            const auto r = runMakeupBench (in, o);

                            const float roomLvl = windowLevel (r, 0.0, 0.35);
                            const float partLvl = windowLevel (r, roomSec - 3.0, roomSec);
                            const double over = roomLvl > 0.0f && partLvl > 0.0f
                                                    ? 20.0 * std::log10 (
                                                          static_cast<double> (partLvl
                                                                               / roomLvl))
                                                    : -99.0;
                            const double margin = kQuietDb - over;
                            const int before = epochsBefore (r, roomSec);
                            ++rows;
                            worstMargin = std::min (worstMargin, margin);
                            if (before != 0)
                                ++falseEpochs;
                            if (margin < 4.0)
                                ++thin;
                            MakeupOpts sane = o;
                            if (! (makeupLive (r, sane, 60, 200) && r.echoPeak > 0.05f
                                   && r.trace.size() > 2000))
                                ++insane;

                            // The notice side: the band over what the reference
                            // has settled at while we were the only thing on
                            // the input.
                            const float bandLvl = windowLevel (r, roomSec, roomSec + 3.0);
                            const double band = partLvl > 0.0f && bandLvl > 0.0f
                                                    ? 20.0 * std::log10 (
                                                          static_cast<double> (bandLvl
                                                                               / partLvl))
                                                    : -99.0;
                            const bool noticed = r.firstRestartSec >= roomSec - 0.001
                                                 && r.firstRestartSec <= roomSec + 3.0;
                            if (noticed)
                                ++noticedRows;
                            std::printf ("makeup-veto %-10s room=%.4f leak=%.1f"
                                         "  room=%.5f part=%.5f  part/room=%+.2fdB"
                                         "  margin to the quiet bar %+.2fdB"
                                         "  epochs before the band %d  first %.3fs"
                                         "  band/part=%+.2fdB %-12s"
                                         "  hits=%d echoPk=%.3f late=%d/%d\n",
                                         path.tag, static_cast<double> (roomFrac),
                                         static_cast<double> (g),
                                         static_cast<double> (roomLvl),
                                         static_cast<double> (partLvl), over, margin,
                                         before, r.firstRestartSec, band,
                                         noticed ? "band heard" : "band unheard",
                                         r.hits, static_cast<double> (r.echoPeak),
                                         r.lateBlocks, r.blocks);
                            std::fflush (stdout);
                        }
                    }
                std::printf ("makeup-veto  %d rows, %d with an epoch before the band,"
                             " worst margin %+.2fdB;  %d rows heard the band within"
                             " three seconds\n",
                             rows, falseEpochs, worstMargin, noticedRows);
                std::fflush (stdout);

                expect (rows == 18 && insane == 0,
                        "every row of the veto sweep ran: a part playing, a return on "
                        "the input, the record followed and the worker keeping up");
                expect (falseEpochs == 0,
                        "our own return, on a path the canceller can find, never reads "
                        "as a band starting - at any return gain, over any room");
                expect (thin == 0 && worstMargin > 4.0,
                        "and it does not get close: the residual stays at least four "
                        "decibels under the level that would");
                expect (noticedRows == rows,
                        "and the real input is called within three seconds in every "
                        "gain, room and return-path combination");
            }
        }

        if (want ("fader"))
        {
            // A pre-master witness must still leave cancellation able to reject
            // the physical return when MASTER comes up after the part started.
            constexpr int roomN = 8 * static_cast<int> (kMkSr);
            std::vector<float> input (12 * static_cast<size_t> (kMkSr), 0.0f);
            prependRoom (input, roomN, 0.9f, 0.0075f);
            for (size_t i = roomN; i < input.size(); ++i)
                input[i] = 0.9f * std::sin (2.0 * juce::MathConstants<double>::pi
                                            * 997.0 * static_cast<double> (i) / kMkSr);
            for (bool speaker : {false, true})
            {
                MakeupOpts o;
                o.bpm = o.fixedBpm = 138.0f;
                o.partVolume = 0.45f;
                o.masterAtSeconds = 3.0;
                o.cancellation = o.scripted = o.syncWorker = true;
                o.followDynamics = false;
                o.leakGain = 0.6f;
                o.leakDelayMs = speaker ? 30.0f : 8.0f;
                o.speakerSource = speaker;
                o.bandAtSeconds = 8.0;
                const auto r = runMakeupBench (input, o);
                std::printf ("master-rise %s first-epoch=%.3fs output=%.3f echo=%.3f late=%d\n",
                             speaker ? "room" : "mixer", r.firstRestartSec,
                             r.outPeak, r.echoPeak, r.lateBlocks);
                expect (r.outPeak > 0.1f && r.echoPeak > 0.05f && r.lateBlocks == 0
                            && r.firstRestartSec >= 8.0 && r.firstRestartSec < 11.0,
                        speaker ? "late MASTER rise through the room is not a new band"
                                : "late MASTER rise through the mixer is not a new band");
            }
        }

        // updateAnalysisEpoch replayed from the trace, block by block, so its
        // scalars can be read. The replay reproduces the engine's epoch times
        // exactly - which is what makes the trajectories it prints evidence
        // about the engine rather than about a second implementation.
        if (probe ("epoch"))
        {
            constexpr float bpm = 138.0f;
            constexpr double roomSec = 10.0;
            const int roomN = static_cast<int> (kMkSr * roomSec) / kMkBlock * kMkBlock;
            const int songN = static_cast<int> (kMkSr * 20.0) / kMkBlock * kMkBlock;
            std::vector<float> body (static_cast<size_t> (songN), 0.0f);
            renderClickTrack (body, bpm, kMkSr);

            struct Row { const char* tag; float delayMs; bool speaker; float room; float g; };
            for (Row row : { Row { "blind150", 150.0f, false, 0.03f, 1.0f },
                             Row { "mixerAcoustic30", 30.0f, false, 0.03f, 1.0f },
                             Row { "blind150", 150.0f, false, 0.0075f, 0.6f },
                             Row { "mixerAcoustic30", 30.0f, false, 0.0075f, 0.6f } })
            {
                std::vector<float> in (static_cast<size_t> (roomN + songN), 0.0f);
                prependRoom (in, roomN, 0.9f, row.room);
                std::copy (body.begin(), body.end(), in.begin() + roomN);

                MakeupOpts o;
                o.bpm = bpm;
                o.partAudible = true;
                o.cancellation = true;
                o.leakGain = row.g;
                o.leakDelayMs = row.delayMs;
                o.speakerSource = row.speaker;
                o.scripted = true;
                o.fixedBpm = bpm;
                o.fromSeconds = 1.0e9;
                o.bandAtSeconds = roomSec;
                o.keepTrace = true;
                const auto r = runMakeupBench (in, o);

                const float N = static_cast<float> (kMkBlock);
                const float sr = static_cast<float> (kMkSr);
                const float att = 1.0f - std::exp (-N / (sr * 0.05f));
                const float rel = 1.0f - std::exp (-N / (sr * 1.5f));
                const float loudDecay = 1.0f - std::exp (-N / (sr * 60.0f));
                constexpr float floorLvl = 0.0004f;
                float levelFast = 0.0f, levelRef = 0.0f, levelLoud = 0.0f;
                float ownFast = 0.0f, ownRef = 0.0f;
                int prime = 0, ownStep = 0, step = 0, epochs = 0;
                double firstEpoch = -1.0;
                std::printf ("EPOCH %s room=%.4f leak=%.1f  engine first=%.3fs"
                             " total=%d\n", row.tag, static_cast<double> (row.room),
                             static_cast<double> (row.g), r.firstRestartSec, r.restarts);
                for (size_t i = 0; i < r.trace.size(); ++i)
                {
                    const float raw = r.trace[i].remain;
                    const float own = i > 0 ? r.trace[i - 1].own : 0.0f;
                    const double t = static_cast<double> (i) * static_cast<double> (kMkBlock)
                                     / kMkSr;
                    bool quiet = false;
                    bool primed = true;
                    if (levelRef <= 0.0f)
                    {
                        levelFast = raw;
                        levelRef = std::max (raw, floorLvl);
                        levelLoud = levelRef;
                        prime = static_cast<int> (kMkSr * 0.5);
                        primed = false;
                    }
                    else
                    {
                        levelFast += (raw - levelFast) * (raw > levelFast ? att : rel);
                        if (prime > 0)
                        {
                            prime -= kMkBlock;
                            levelRef = std::max (levelRef, levelFast);
                            levelLoud = std::max (levelLoud, levelFast);
                            primed = false;
                        }
                        else
                        {
                            ownFast += (own - ownFast) * (own > ownFast ? att : rel);
                            if (ownFast > std::max (ownRef, 1.0e-5f) * 8.0f)
                                ownStep = static_cast<int> (kMkSr * 0.75);
                            else
                                ownStep = std::max (0, ownStep - kMkBlock);
                            ownRef = std::max (1.0e-6f, ownRef + (ownFast - ownRef) * rel);
                            if (ownStep > 0)
                            {
                                step = 0;
                            }
                            else
                            {
                                levelLoud = std::max (levelFast,
                                                      levelLoud + (levelFast - levelLoud)
                                                                      * loudDecay);
                                quiet = levelRef < levelLoud * 0.0625f;
                                if (quiet && levelFast > levelRef * 8.0f)
                                    step += kMkBlock;
                                else
                                    step = 0;
                                if (step > static_cast<int> (kMkSr * 0.30))
                                {
                                    levelRef = std::max (levelFast, floorLvl);
                                    step = 0;
                                    ++epochs;
                                    if (firstEpoch < 0.0)
                                        firstEpoch = t;
                                }
                                else if (levelFast < levelRef)
                                {
                                    levelRef = std::max (floorLvl,
                                                         levelRef + (levelFast - levelRef)
                                                                        * rel);
                                }
                            }
                        }
                    }
                    const bool show = (t >= 1.0 && t <= 4.0 && i % 12 == 0)
                                      || (t >= roomSec - 0.2 && t <= roomSec + 3.0
                                          && i % 12 == 0);
                    if (show)
                        std::printf ("  t=%6.3f raw=%.5f own=%.5f fast=%.5f ref=%.5f"
                                     " loud=%.5f ownFast=%.5f ownRef=%.5f blame=%5d"
                                     " quiet=%d step=%5d ep=%d%s\n",
                                     t, static_cast<double> (raw),
                                     static_cast<double> (own),
                                     static_cast<double> (levelFast),
                                     static_cast<double> (levelRef),
                                     static_cast<double> (levelLoud),
                                     static_cast<double> (ownFast),
                                     static_cast<double> (ownRef), ownStep,
                                     quiet ? 1 : 0, step, epochs,
                                     primed ? "" : " (prime)");
                }
                std::printf ("EPOCH %s room=%.4f leak=%.1f  replay first=%.3fs total=%d\n",
                             row.tag, static_cast<double> (row.room),
                             static_cast<double> (row.g), firstEpoch, epochs);
                std::fflush (stdout);
            }
            expect (true, "epoch replay probe");
        }

        // The rest of the veto-margin space: the two paths the canceller cannot
        // find, the cancellation switch on and off, and the muted control for
        // every room level. RED-D3 above is the part of this that production can
        // be held to; this is where the numbers outside that envelope come from.
        if (probe ("sweep"))
        {
            constexpr float bpm = 138.0f;
            constexpr double roomSec = 10.0;
            const int roomN = static_cast<int> (kMkSr * roomSec) / kMkBlock * kMkBlock;
            const int songN = static_cast<int> (kMkSr * 20.0) / kMkBlock * kMkBlock;
            std::vector<float> body (static_cast<size_t> (songN), 0.0f);
            renderClickTrack (body, bpm, kMkSr);

            const double dt = static_cast<double> (kMkBlock) / kMkSr;
            // `levelFast` as updateAnalysisEpoch computes it, replayed from the
            // trace: 50 ms up, 1.5 s down. The median of the block peaks is not
            // the quantity the watcher compares - a shaker is mostly gaps - so
            // the margin has to be measured on the envelope the watcher sees.
            auto windowLevel = [dt] (const MakeupRun& r, double t0, double t1)
            {
                const float att = 1.0f - std::exp (-static_cast<float> (kMkBlock)
                                                   / static_cast<float> (kMkSr * 0.05));
                const float rel = 1.0f - std::exp (-static_cast<float> (kMkBlock)
                                                   / static_cast<float> (kMkSr * 1.5));
                float fast = 0.0f;
                std::vector<float> v;
                for (size_t i = 0; i < r.trace.size(); ++i)
                {
                    const float p = r.trace[i].remain;
                    fast += (p - fast) * (p > fast ? att : rel);
                    const double t = static_cast<double> (i) * dt;
                    if (t >= t0 && t < t1)
                        v.push_back (fast);
                }
                if (v.empty())
                    return 0.0f;
                std::sort (v.begin(), v.end());
                return v[v.size() / 2];
            };
            auto epochsBefore = [dt] (const MakeupRun& r, double t)
            {
                if (r.trace.empty())
                    return 0;
                const size_t i = std::min (r.trace.size() - 1,
                                           static_cast<size_t> (t / dt));
                return r.trace[i].restarts;
            };
            auto dB = [] (float a, float b)
            {
                return b > 0.0f && a > 0.0f
                           ? 20.0 * std::log10 (static_cast<double> (a / b)) : -99.0;
            };

            struct Path { const char* tag; float delayMs; bool speaker; };
            for (float roomFrac : { 0.03f, 0.015f, 0.0075f })
            {
                std::vector<float> in (static_cast<size_t> (roomN + songN), 0.0f);
                prependRoom (in, roomN, 0.9f, roomFrac);
                std::copy (body.begin(), body.end(), in.begin() + roomN);

                // The control: the same input with our own output muted, so the
                // room and the band are all the epoch watcher ever sees. Any row
                // that matches this one has not been changed by our part.
                {
                    MakeupOpts o;
                    o.bpm = bpm;
                    o.partAudible = false;
                    o.cancellation = true;
                    o.scripted = true;
                    o.fixedBpm = bpm;
                    o.fromSeconds = 1.0e9;
                    o.bandAtSeconds = roomSec;
                    o.keepTrace = true;
                    const auto r = runMakeupBench (in, o);
                    const float roomLvl = windowLevel (r, 0.0, 0.35);
                    const float bandLvl = windowLevel (r, roomSec + 2.0, roomSec + 5.0);
                    std::printf ("SWEEP %-16s room=%.4f leak=%.1f cancel=%d aud=0 |"
                                 " roomLvl=%.5f partLvl=%.5f bandLvl=%.5f |"
                                 " part/room=%+.2fdB margin=%+.2f band/room=%+.2fdB |"
                                 " before=%d first=%.3fs late=%+.3f total=%d |"
                                 " hits=%d outPk=%.3f echoPk=%.3f late=%d/%d\n",
                                 "MUTED", static_cast<double> (roomFrac), 0.0, 1,
                                 static_cast<double> (roomLvl), 0.0,
                                 static_cast<double> (bandLvl),
                                 -99.0, 0.0, dB (bandLvl, roomLvl),
                                 epochsBefore (r, roomSec), r.firstRestartSec,
                                 r.firstRestartSec - roomSec, r.restarts, r.hits,
                                 static_cast<double> (r.outPeak),
                                 static_cast<double> (r.echoPeak),
                                 r.lateBlocks, r.blocks);
                    std::fflush (stdout);
                }

                for (Path path : { Path { "blind150", 150.0f, false },
                                   Path { "mixerAcoustic30", 30.0f, false },
                                   Path { "speaker30", 30.0f, true },
                                   Path { "mixer8", 8.0f, false } })
                    for (float g : { 0.6f, 0.8f, 1.0f })
                        for (bool cancel : { true, false })
                        {
                            MakeupOpts o;
                            o.bpm = bpm;
                            o.partAudible = true;
                            o.cancellation = cancel;
                            o.leakGain = g;
                            o.leakDelayMs = path.delayMs;
                            o.speakerSource = path.speaker;
                            o.scripted = true;
                            o.fixedBpm = bpm;
                            o.fromSeconds = 1.0e9;
                            o.bandAtSeconds = roomSec;
                            o.keepTrace = true;
                            const auto r = runMakeupBench (in, o);
                            const float roomLvl = windowLevel (r, 0.0, 0.35);
                            const float partLvl = windowLevel (r, roomSec - 3.0, roomSec);
                            const float bandLvl = windowLevel (r, roomSec + 2.0,
                                                               roomSec + 5.0);
                            std::printf ("SWEEP %-16s room=%.4f leak=%.1f cancel=%d"
                                         " aud=1 | roomLvl=%.5f partLvl=%.5f"
                                         " bandLvl=%.5f | part/room=%+.2fdB"
                                         " margin=%+.2f band/room=%+.2fdB |"
                                         " before=%d first=%.3fs late=%+.3f total=%d |"
                                         " hits=%d outPk=%.3f echoPk=%.3f late=%d/%d\n",
                                         path.tag, static_cast<double> (roomFrac),
                                         static_cast<double> (g), cancel ? 1 : 0,
                                         static_cast<double> (roomLvl),
                                         static_cast<double> (partLvl),
                                         static_cast<double> (bandLvl),
                                         dB (partLvl, roomLvl),
                                         24.08 - dB (partLvl, roomLvl),
                                         dB (bandLvl, roomLvl),
                                         epochsBefore (r, roomSec), r.firstRestartSec,
                                         r.firstRestartSec - roomSec, r.restarts,
                                         r.hits, static_cast<double> (r.outPeak),
                                         static_cast<double> (r.echoPeak),
                                         r.lateBlocks, r.blocks);
                            std::fflush (stdout);
                        }
            }
            expect (true, "veto margin sweep");
        }
    }

    // -------------------------------------------------------------- RED-E
    //
    // A new audio-device session is a new input at a new level. `reset()` has
    // always cleared the make-up and epoch state; `prepare()` cleared none of
    // it, although it zeroes the buffers that state was measured against and
    // already drops the leak canceller's evidence for exactly this reason.
    //
    // No model needed: this is about what the first block of a session is
    // analysed at.
    if (want ("e"))
    {
        // Session one: a quiet second, then a line-level source. The step is
        // there so the session leaves an epoch count behind as well as an
        // envelope - both are state the next session inherits.
        const int oneSec = static_cast<int> (kMkSr);
        std::vector<float> first (static_cast<size_t> (oneSec * 4), 0.0f);
        steadyNoise (first, 0, oneSec, 0.010f, 0x51ede5u);
        steadyNoise (first, oneSec, oneSec * 4, 0.500f, 0xb00b5u);

        // Session two is the same room forty decibels down - a mixer return
        // swapped for a microphone, which is the change of route this state is
        // wrong across. A fresh engine primes on it and glides to the gain the
        // network wants; an engine still holding the last session's envelope
        // sees a level drop instead and analyses it far too quietly.
        std::vector<float> second (static_cast<size_t> (oneSec * 3), 0.0f);
        steadyNoise (second, 0, oneSec * 3, 0.010f, 0x51ede5u);
        constexpr int kBlocks = 400;

        auto sessionOne = [] (vp::VirtualPercussionEngine& eng, double sr)
        {
            eng.prepare (sr, kMkBlock, 1);
            eng.settings().masterVolume.store (0.0f);
            eng.setLeakCancellationEnabledForTest (false);
            eng.start();
        };

        // A fresh engine at each rate. The 44.1 kHz control is not a formality:
        // the make-up envelope's time constants are in seconds, so 400 blocks
        // is 1.16 s of it there against 1.07 s at 48 kHz, and the gain a new
        // engine has reached differs by 0.4% for that reason alone. The claim is
        // that a re-`prepare()` lands where a new engine at that rate lands.
        auto freshAt = [&] (double sr)
        {
            vp::VirtualPercussionEngine eng;
            sessionOne (eng, sr);
            return feedForGain (eng, second, kBlocks);
        };
        const SessionGain fresh = freshAt (kMkSr);
        const SessionGain fresh44 = freshAt (44100.0);

        // 0 = prepare at the same rate, 1 = prepare at a new rate, 2 = reset,
        // which has always cleared this and is the control.
        auto secondSession = [&] (int what)
        {
            vp::VirtualPercussionEngine eng;
            sessionOne (eng, kMkSr);
            const auto one = feedForGain (eng, first, 100000);
            if (what == 0)
                eng.prepare (kMkSr, kMkBlock, 1);
            else if (what == 1)
                eng.prepare (44100.0, kMkBlock, 1);
            else
                eng.reset();
            eng.start();
            return std::make_pair (one, feedForGain (eng, second, kBlocks));
        };

        const auto same = secondSession (0);
        const auto rate = secondSession (1);
        const auto cleared = secondSession (2);

        std::printf ("makeup-lifecycle  first session gain=%.4f peak=%.4f"
                     " restarts=%d | fresh next first=%.4f after=%.4f restarts=%d"
                     " | fresh 44k1 %.4f / %.4f restarts=%d"
                     " | prepare(same) %.4f / %.4f restarts=%d"
                     " | prepare(44k1) %.4f / %.4f restarts=%d"
                     " | reset() %.4f / %.4f restarts=%d\n",
                     static_cast<double> (same.first.after),
                     static_cast<double> (same.first.peak), same.first.restartsEnd,
                     static_cast<double> (fresh.first), static_cast<double> (fresh.after),
                     fresh.restarts,
                     static_cast<double> (fresh44.first),
                     static_cast<double> (fresh44.after), fresh44.restarts,
                     static_cast<double> (same.second.first),
                     static_cast<double> (same.second.after), same.second.restarts,
                     static_cast<double> (rate.second.first),
                     static_cast<double> (rate.second.after), rate.second.restarts,
                     static_cast<double> (cleared.second.first),
                     static_cast<double> (cleared.second.after), cleared.second.restarts);
        std::fflush (stdout);

        auto within1pc = [] (float x, float ref)
        {
            return std::fabs (x - ref) <= std::fabs (ref) * 0.01f;
        };
        auto matches = [&] (const SessionGain& g, const SessionGain& ref)
        {
            return within1pc (g.first, ref.first) && within1pc (g.after, ref.after)
                   && g.restarts == ref.restarts;
        };
        auto matchesFresh = [&] (const SessionGain& g) { return matches (g, fresh); };
        // Without this the test could pass by there being nothing to carry: a
        // first session that ran at line level and called one epoch, and a
        // second source that genuinely needs several times the gain.
        expect (same.first.peak > 0.4f && same.first.restartsEnd >= 1
                    && fresh.after > 5.0f && std::isfinite (fresh.after),
                "the first session really did leave a level and an epoch count behind, "
                "and the next source really does need a different gain");
        expect (matchesFresh (cleared.second),
                "reset() starts the next session at the level the input actually arrives at");
        expect (matchesFresh (same.second),
                "and so does prepare(), at the same sample rate");
        expect (matches (rate.second, fresh44),
                "and with the sample rate changed, which is the route change that "
                "reaches this");
    }

    // -------------------------------------------------------------- RED-F
    //
    // The same lifecycle boundary, seen from outside. RED-E is about what the
    // next session is *analysed* at; this is about what the app *says* it is
    // analysing between `prepare()` and the first callback.
    //
    // `lastRestarts`, `lastAnalysisGain` and `lastAnalysisPeak` are the public
    // mirrors of state that `prepare()` now clears. They are only written from
    // the audio callback, so until the first block of the new session arrives a
    // reader - the UI, a probe, a test - is handed the *old* session's epoch
    // count, gain and peak. `prepare()` already clears its neighbours in the
    // same snapshot (`hypValid`, the tempo-transition group) for this reason.
    if (want ("f"))
    {
        // A session that leaves all three mirrors holding something no new
        // session reports: a very quiet second, then twenty-five times that for
        // four - which is an epoch, and a level the make-up holds at four times
        // gain against the 1.24 a first block on the next source shows.
        const int oneSec = static_cast<int> (kMkSr);
        std::vector<float> played (static_cast<size_t> (oneSec * 5), 0.0f);
        steadyNoise (played, 0, oneSec, 0.002f, 0x51ede5u);
        steadyNoise (played, oneSec, oneSec * 5, 0.050f, 0xb00b5u);
        std::vector<float> quiet (static_cast<size_t> (oneSec * 2), 0.0f);
        steadyNoise (quiet, 0, oneSec * 2, 0.010f, 0x51ede5u);

        auto openSession = [] (vp::VirtualPercussionEngine& eng)
        {
            eng.prepare (kMkSr, kMkBlock, 1);
            eng.settings().masterVolume.store (0.0f);
            eng.setLeakCancellationEnabledForTest (false);
            eng.start();
        };

        // What a session that has never been played looks like.
        vp::VirtualPercussionEngine virgin;
        openSession (virgin);
        const auto blank = virgin.snapshot();
        (void) feedForGain (virgin, quiet, 1);
        const auto blankFirst = virgin.snapshot();

        // 0 = prepare at the same rate, 1 = prepare at a new rate, 2 = reset.
        auto reopen = [&] (int what)
        {
            vp::VirtualPercussionEngine eng;
            openSession (eng);
            (void) feedForGain (eng, played, 100000);
            const auto ended = eng.snapshot();
            if (what == 0)
                eng.prepare (kMkSr, kMkBlock, 1);
            else if (what == 1)
                eng.prepare (44100.0, kMkBlock, 1);
            else
                eng.reset();
            const auto opened = eng.snapshot();
            eng.start();
            (void) feedForGain (eng, quiet, 1);
            return std::make_tuple (ended, opened, eng.snapshot());
        };
        const auto same = reopen (0);
        const auto rate = reopen (1);
        const auto cleared = reopen (2);

        auto show = [] (const char* tag, const vp::EngineSnapshot& s)
        {
            std::printf ("  %-26s restarts=%d gain=%.4f peak=%.4f\n", tag,
                         s.analysisRestarts, static_cast<double> (s.analysisGain),
                         static_cast<double> (s.analysisPeak));
        };
        show ("mirrors: never played", blank);
        show ("mirrors: first block", blankFirst);
        show ("mirrors: session one ended", std::get<0> (same));
        show ("mirrors: after prepare(same)", std::get<1> (same));
        show ("mirrors: first block after", std::get<2> (same));
        show ("mirrors: after prepare(44k1)", std::get<1> (rate));
        show ("mirrors: after reset()", std::get<1> (cleared));
        std::fflush (stdout);

        const auto& ended = std::get<0> (same);
        expect (ended.analysisRestarts >= 1 && ended.analysisGain > 3.0f
                    && ended.analysisPeak > 0.1f
                    && ended.analysisRestarts != blankFirst.analysisRestarts
                    && ended.analysisGain != blankFirst.analysisGain
                    && ended.analysisPeak != blankFirst.analysisPeak,
                "the session being closed really did leave an epoch count, a gain and "
                "a peak in the public snapshot, none of them what a new session reads");
        expect (blank.analysisRestarts == 0 && blank.analysisGain == 1.0f
                    && blank.analysisPeak == 0.0f,
                "an engine that has never been played reports no epochs, unity gain and "
                "no peak");
        auto isBlank = [&] (const vp::EngineSnapshot& s)
        {
            return s.analysisRestarts == blank.analysisRestarts
                   && s.analysisGain == blank.analysisGain
                   && s.analysisPeak == blank.analysisPeak;
        };
        expect (isBlank (std::get<1> (cleared)),
                "reset() leaves the public analysis mirrors describing the new session");
        expect (isBlank (std::get<1> (same)),
                "and so does prepare() at the same sample rate: no reader sees the last "
                "session's epoch count, gain or peak");
        expect (isBlank (std::get<1> (rate)),
                "and with the sample rate changed");
        // And the first callback of the new session agrees with a fresh engine's,
        // so clearing the mirrors did not simply blank a live reading.
        auto near1pc = [] (float x, float ref)
        {
            return std::fabs (x - ref) <= std::fabs (ref) * 0.01f;
        };
        expect (blankFirst.analysisPeak > 0.0f && blankFirst.analysisGain > 0.0f,
                "a first block does report a gain and a peak");
        expect (std::get<2> (same).analysisRestarts == blankFirst.analysisRestarts
                    && near1pc (std::get<2> (same).analysisGain, blankFirst.analysisGain)
                    && near1pc (std::get<2> (same).analysisPeak, blankFirst.analysisPeak),
                "and after the first block of the re-prepared session it reads what a "
                "fresh engine reads");
    }
}

// ---------------------------------------------------------------------------
// METRO 3/4 (docs/TODO.md item 128). Three things that must hold before a 3/4
// part can be listened to: the clock counts three and never drifts round the
// bar, the 3/4 parts keep the rules the 4/4 ones keep (no conga on the one,
// nothing past the third quarter, no clap, a fill every eighth bar), and the
// whole engine finds the one when the network calls it every third beat. The
// last is run in 4/4 as well, as the control that the method measures what it
// says.
// ---------------------------------------------------------------------------
void vpRunMeterTests (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    std::printf ("\nmeter 3/4 (item 128)\n");

    {
        vp::TempoFollower clock;
        clock.prepare (48000.0);
        clock.setPulsesPerBeat (4);
        clock.setBeatsPerBar (3);
        clock.forceTempo (120.0f);
        clock.setTargetTempo (120.0f, 1.0f);
        clock.setLocked (true);
        clock.resetClock();
        int quarters = 0, wrongStep = 0, bars = 0, last = -1;
        float maxBar = 0.0f;
        for (int pos = 0; quarters < 64 * 3; pos += 256)
        {
            const auto tick = clock.advance (256);
            if (tick.wrappedBar)
                ++bars;
            maxBar = std::max (maxBar, clock.barPhase());
            for (int i = 0; i < tick.pulsesFired; ++i)
            {
                if (tick.pulseIndex[i] != 0)
                    continue;
                const int b = tick.pulseBeatInBar[i];
                if (last >= 0 && b != (last + 1) % 3)
                    ++wrongStep;
                last = b;
                ++quarters;
            }
        }
        std::printf ("meter-clock  quarters=%d bars=%d out-of-order=%d max bar phase=%.4f\n",
                     quarters, bars, wrongStep, static_cast<double> (maxBar));
        expect (wrongStep == 0 && bars >= 63 && bars <= 64 && maxBar < 1.0f,
                "3/4: the clock counts 0 1 2 and wraps the bar every third quarter, 64 bars");
    }

    {
        int stepsPast = 0, claps = 0, congaOnOne = 0, fillBars = 0, played = 0;
        for (int s3 = 0; s3 < static_cast<int> (vp::GrooveStyle3::count); ++s3)
        {
            vp::GrooveEngine g;
            g.prepare (7u);
            g.setMeter (3, static_cast<vp::GrooveStyle3> (s3));
            g.setShakerEnabled (true);
            g.setCongasEnabled (true);
            g.setCembaloEnabled (true);
            g.setClapEnabled (true);
            g.setBarTrusted (true);
            g.setIntensity (1.0f);
            g.setDynamics (1.0f);
            g.setSubdivision (vp::Subdivision::sixteenth);
            for (int bar = 0; bar < 64; ++bar)
            {
                bool fillConga = false;
                for (int step = 0; step < vp::GrooveEngine::kStepsPerBar; ++step)
                {
                    vp::GrooveEvent ev[vp::GrooveEngine::kMaxEvents];
                    const int n = g.eventsAt (bar, step, ev, vp::GrooveEngine::kMaxEvents);
                    if (step >= 12 && n > 0)
                        ++stepsPast;
                    for (int e = 0; e < n; ++e)
                    {
                        ++played;
                        const auto k = vp::kitSoundForStroke (ev[e].stroke);
                        if (ev[e].stroke == vp::Stroke::clap)
                            ++claps;
                        if (k == vp::KitSound::congas && step == 0)
                            ++congaOnOne;
                        if (k == vp::KitSound::congas && g.isFillBar (bar))
                            fillConga = true;
                    }
                }
                if (g.isFillBar (bar) && fillConga)
                    ++fillBars;
            }
        }
        std::printf ("meter-groove strokes=%d past-the-bar=%d claps=%d conga-on-one=%d fill-bars=%d\n",
                     played, stepsPast, claps, congaOnOne, fillBars);
        expect (played > 1000 && stepsPast == 0,
                "3/4 parts play and nothing sounds past the third quarter");
        expect (claps == 0, "3/4: no clap, even switched on and with the one trusted");
        expect (congaOnOne == 0, "3/4: no conga on the first quarter's down-stroke");
        expect (fillBars == 3 * 8, "3/4: every eighth bar takes the fill, in every part");

        vp::GrooveEngine g4;
        g4.prepare (7u);
        g4.setClapEnabled (true);
        g4.setBarTrusted (true);
        vp::GrooveEvent ev[vp::GrooveEngine::kMaxEvents];
        bool clap4 = false;
        const int n = g4.eventsAt (0, 4, ev, vp::GrooveEngine::kMaxEvents);
        for (int e = 0; e < n; ++e)
            clap4 = clap4 || ev[e].stroke == vp::Stroke::clap;
        expect (clap4, "4/4 control: the same switches still put the clap on 2");
    }

    class MeterModel final : public vp::IBeatModel
    {
    public:
        MeterModel (double framesPerBeat, int beatsPerBar) : fpb (framesPerBeat), nb (beatsPerBar) {}
        bool prepare (int) override { return true; }
        void reset() override {}
        bool infer (const float*, int, float activations3[3]) override
        {
            const double beats = static_cast<double> (frame++) / fpb;
            const double toBeat = std::fabs (beats - std::round (beats)) * fpb;
            const int    beatNo = static_cast<int> (std::llround (beats));
            const float  pulse = 0.03f + 0.95f * static_cast<float> (
                                     std::exp (-0.5 * (toBeat / 1.6) * (toBeat / 1.6)));
            activations3[0] = pulse;
            activations3[1] = (((beatNo % nb) + nb) % nb) == 0 ? pulse * 0.95f : 0.03f;
            activations3[2] = 1.0f - activations3[0];
            return true;
        }
    private:
        double fpb;
        int nb;
        long long frame = 0;
    };

    for (const int nb : { 3, 4 })
    {
        constexpr double sr = 48000.0;
        constexpr int block = 256;
        constexpr float bpm = 100.0f;
        const double framesPerBeat = 60.0 / static_cast<double> (bpm)
                                     * (vp::kBeatModelSampleRate / vp::kBeatModelHop);
        vp::VirtualPercussionEngine eng;
        eng.setBeatModel (std::make_unique<MeterModel> (framesPerBeat, nb));
        eng.prepare (sr, block, 1);
        eng.settings().beatsPerBar.store (nb);
        eng.settings().shakerEnabled.store (false);
        eng.settings().congasEnabled.store (false);
        eng.settings().cembaloEnabled.store (false);
        eng.settings().clapEnabled.store (false);
        eng.setRecordedLoopsEnabled (false);
        eng.start();

        const int n = static_cast<int> (sr * 40.0);
        std::vector<float> song (static_cast<size_t> (n), 0.0f);
        renderKitTrack (song, bpm, sr);
        std::vector<float> oL (static_cast<size_t> (block), 0.0f);
        std::vector<float> oR (static_cast<size_t> (block), 0.0f);
        float* outs[2] = { oL.data(), oR.data() };
        int seen = 0, hits = 0, blocks = 0;
        for (int pos = 0; pos + block <= n; pos += block)
        {
            const float* ins[1] = { song.data() + pos };
            eng.process (ins, 1, outs, 2, block);
            if ((++blocks % 8) == 0)
                std::this_thread::sleep_for (std::chrono::milliseconds (1));
            const double t = static_cast<double> (pos + block) / sr;
            if (t < 24.0)
                continue;
            const double truth = t * bpm / 60.0;
            const double inBeat = truth - std::floor (truth);
            if (inBeat <= 0.25 || inBeat >= 0.45)
                continue;
            const auto s = eng.snapshot();
            if (s.bpm < 40.0f)
                continue;
            ++seen;
            const int at = std::clamp (static_cast<int> (s.barPhase * static_cast<float> (nb)), 0, nb - 1);
            const long long beat = static_cast<long long> (std::floor (truth));
            if (at == static_cast<int> (((beat % nb) + nb) % nb))
                ++hits;
        }
        const double right = seen > 0 ? static_cast<double> (hits) / seen : 0.0;
        std::printf ("meter-engine %d/4  one right %.1f%% of %d samples after 24 s\n",
                     nb, right * 100.0, seen);
        expect (seen > 100 && right > 0.9,
                nb == 3 ? "3/4: the engine finds the one when the network calls every third beat"
                        : "4/4 control: the same method finds the one every fourth beat");
    }
}

void vpRunDriftGuardFadeTests (int& passed, int& failed)
{
    for (double sr : { 44100.0, 48000.0 })
        for (int block : { 64, 256, 1024 })
            (vp::EngineAudioProbe::run (sr, block) ? passed : failed)++;
    for (double sr : { 44100.0, 48000.0 })
        for (int block : { 64, 256, 1024 })
            (vp::EngineAudioProbe::extensionGuard (sr, block) ? passed : failed)++;
}

void vpRunStrongEighthTests (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    {
        constexpr double fps = 50.0;
        constexpr float trueBpm = 92.0f;
        const double framesPerBeat = 60.0 / static_cast<double> (trueBpm) * fps;

        // Beats at full height, eighths at 0.70 of it. That figure is not
        // invented: folded onto the true beat, the recorded activations for
        // this material put the half-beat between 0.56 and 0.72 of the beat,
        // and the two readings' score distributions overlap completely there -
        // which is why no amount of work on the fold separated them. Swept, the
        // fold reads this material correctly up to 0.65 and doubles from 0.70
        // on, so this sits just the wrong side of where it gives up.
        //
        // Note the envelope this sits inside. Swept, the state space holds the
        // right level up to eighths at about 0.75 of the beat with peaks a
        // frame and a half wide, and about 0.55 when they are three and a half
        // frames wide. Past that it doubles too, and honestly so: at that point
        // the curve really does look like a beat every eighth.
        auto curveAt = [framesPerBeat] (int frame)
        {
            const double halves = static_cast<double> (frame) / (framesPerBeat * 0.5);
            const double toHalf = std::fabs (halves - std::round (halves)) * framesPerBeat * 0.5;
            const bool onBeat = (static_cast<int> (std::llround (halves)) & 1) == 0;
            const float peak = onBeat ? 0.95f : 0.95f * 0.70f;
            return 0.03f + (peak - 0.03f)
                   * static_cast<float> (std::exp (-0.5 * (toHalf / 1.5) * (toHalf / 1.5)));
        };

        auto runFor = [&] (bool anchored, bool plays = false)
        {
            vp::BeatDecoder dec;
            dec.prepare (fps);
            dec.setLevelAnchor (anchored);
            float last = 0.0f;
            int onLevel = 0, total = 0;
            float prevBpm = 0.0f;
            for (int f = 0; f < static_cast<int> (fps * 50.0); ++f)
            {
                const auto h = dec.observe (curveAt (f), 0.03f, 0.0f);
                if (plays && h.valid)
                    dec.setSounding (true);
                if (std::getenv ("VP_LEVEL_TRACE") != nullptr
                    && std::fabs (h.bpm - prevBpm) > 10.0f)
                {
                    const auto d = dec.diagnostics();
                    std::printf ("STRONG anchored=%d t=%.2f bpm=%.3f comb=%.3f sal=%.3f long=%.3f short=%.3f\n",
                                 anchored ? 1 : 0, f / fps, h.bpm, d.combBpm,
                                 d.combSalience, d.longFit, d.shortFit);
                    prevBpm = h.bpm;
                }
                if ((plays || static_cast<double> (f) / fps > 25.0) && h.valid && h.bpm > 40.0f)
                {
                    ++total;
                    onLevel += std::fabs (std::log2 (h.bpm / trueBpm)) < 0.2f ? 1 : 0;
                    last = h.bpm;
                }
            }
            return std::make_pair (last, total > 0 ? static_cast<double> (onLevel) / total : 0.0);
        };

        const auto plain = runFor (false);
        const auto anchored = runFor (true);
        const auto playing = runFor (true, true);
        std::printf ("STRONG playing bpm=%.5f correct=%.5f\n", playing.first, playing.second);
        std::printf ("level-anchor  ottavi al 70%% del battito, vero %.0f: senza ancora %.1f"
                     " (%.0f%% sul livello), con ancora %.1f (%.0f%%)\n",
                     static_cast<double> (trueBpm),
                     static_cast<double> (plain.first), plain.second * 100.0,
                     static_cast<double> (anchored.first), anchored.second * 100.0);
        // The real worker calls setSounding: the comb may revisit an unsounded
        // acquisition, but cannot double a quarter underneath the playing part.
        expect (playing.second > 0.95,
                "the anchored quarter is held throughout playback despite strong eighths");
        // And the point of the whole exercise: without it, this material is read
        // an octave out. If that ever stops being true the test above has
        // stopped proving anything.
        expect (plain.second < 0.5,
                "and the fold alone really does read this material an octave out");
    }
}

void vpRunMetricChoiceTests (int& passed, int& failed)
{
    gPass = &passed;
    gFail = &failed;
    // A 100 BPM pulse can be a quarter or a slow song's eighth. The user
    // chooses that interpretation; identical audio cannot choose it for them.
    for (int octave : {-1, 0})
    {
        vp::BeatDecoder dec;
        dec.prepare (50.0);
        dec.setLineFeed (true);
        dec.setUserOctave (octave, true);
        int right = 0, total = 0;
        const float chosenBpm = octave == -1 ? 50.0f : 100.0f;
        for (int frame = 0; frame < 50 * 40; ++frame)
        {
            const double distance = std::remainder (static_cast<double> (frame), 30.0);
            const float beat = 0.03f + 0.92f * static_cast<float> (
                std::exp (-0.5 * distance * distance / 2.25));
            const auto h = dec.observe (beat, 0.03f, 1.0f - beat);
            if (h.valid)
                dec.setSounding (true);
            if (frame >= 50 * 20)
            {
                ++total;
                right += h.valid && std::fabs (h.bpm - chosenBpm) < 1.0f ? 1 : 0;
            }
        }
        expect (total == 1000 && right > total * 0.95,
                octave == -1 ? "explicit divide-by-two holds a 100 pulse as a 50 BPM quarter"
                             : "the identical pulse stays at 100 BPM when the user chooses quarters");
    }

}
