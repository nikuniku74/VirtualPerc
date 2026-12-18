#pragma once

#include "AI/BeatHypothesis.h"
#include "AI/NeuralBeatTracker.h"
#include "AI/IBeatModel.h"
#include "Tracking/BassLevel.h"
#include "Tracking/HarmonicChange.h"
#include "Tracking/HarmonicTempo.h"
#include "Tracking/PhaseTrust.h"
#include "Tracking/TempoFollower.h"

#include <cmath>
#include <cstdint>
#include <memory>
#include <type_traits>

namespace vp
{

/** One bounded decision shared by BeatTracker and its transition tests.

    Serial identity and manual ownership have to be decided together: even a
    transition rejected because TAP/FISSO owns the tempo is consumed, otherwise
    releasing the control while that publication remains would replay it. */
class TempoTransitionConsumer
{
public:
    void reset() noexcept
    {
        lastSerial = 0;
        seenSerial = false;
        quarantined = true;
    }

    bool consume (const BeatHypothesis& hyp, bool tempoOwned) noexcept
    {
        if (! hyp.valid)
            return false;

        if (quarantined)
        {
            // Reset may race a publication, and a rapid state can persist over
            // many frames. Consume every serial but expose/adopt none until a
            // fresh accepted stable frame proves the old event has ended.
            lastSerial = hyp.transitionSerial;
            seenSerial = true;
            if (hyp.transitionState == TempoTransitionState::stable)
                quarantined = false;
            return false;
        }

        if (hyp.transitionState != TempoTransitionState::rapid)
            return false;
        if (seenSerial && hyp.transitionSerial == lastSerial)
            return false;

        lastSerial = hyp.transitionSerial;
        seenSerial = true;
        return ! tempoOwned && std::isfinite (hyp.transitionBpm)
               && hyp.transitionBpm > 40.0f && hyp.transitionBpm < 220.0f;
    }

    bool transitionDiagnosticsAllowed() const noexcept { return ! quarantined; }

private:
    uint32_t lastSerial = 0;
    bool seenSerial = false;
    bool quarantined = false;
};
static_assert (std::is_trivially_copyable<TempoTransitionConsumer>::value,
               "audio-thread transition state must remain trivially copyable");

class BeatTracker
{
    friend struct BeatTrackerTimingProbe;
public:
    /** Test seam: supply the model the neural worker will run, instead of
        letting it load the bundled BeatNet. Must be called before prepare(),
        which is what starts the worker. Nothing in the app calls this; it is
        how the tests get a network whose output they choose, which is the only
        way to test what the tracker does with a *particular* activation - a
        stray downbeat, say - rather than with whatever the real one emits. */
    void setBeatModel (std::unique_ptr<IBeatModel> model);

    void prepare (double sampleRate) noexcept;
    /** Stop the inference worker while no audio device can feed it. This is a
        lifecycle-thread call, never an audio-thread operation. A later
        prepare() starts a fresh analysis session. */
    void suspendAnalysis();
    void reset() noexcept;

    void setFollowStrength (FollowStrength s) noexcept;
    void setSubdivisionOverride (Subdivision s) noexcept;
    /** START SUBITO: the listener takes responsibility for entry - no proof
        that somebody is playing, no wait for the comb. See EngineSettings.
        The part is heard at once, so a bass octave move here would be a
        change under that part. */
    void setStartImmediately (bool on) noexcept
    {
        if (on && ! startImmediately)
            clearBassHint();
        startImmediately = on;
    }
    void setSpeakerFollow (bool on) noexcept
    {
        if (speakerFollow != on)
        {
            glideRebuiltGrid = false;
            lineLockSamples = 0;
            if (on)
            {
                resetHarmonicListening();
                clearBassHint();
            }
        }
        speakerFollow = on;
        neural.setLineFeed (! on);
    }
    /** SEGUI vs FISSO. Default true. Switching back to follow hands the tempo
        to the analysis again; a count-in that is still in progress is not
        cleared by calling this with the value already in force. */
    void setTempoFollow (bool on) noexcept;
    /** Apply a listener-set BPM. `generation` must change for the value to
        take; the same stamp is ignored so a tap can keep moving the tempo
        without the control fighting it every block. */
    void setUserTempo (float bpm, uint32_t generation) noexcept;
    /** Half or double, and whether the app chooses it.

        AUTO keeps the pulse the part is played on inside the range a
        percussionist counts in, which is the one thing that can be said about
        the metrical level without solving it - see the note on
        BeatDecoder::userOctave for why the signal does not settle it. A manual
        choice switches AUTO off and stands. */
    void setTempoOctave (int octaves) noexcept;
    void setTempoOctaveAuto (bool on) noexcept;

    /** Move the bar on by whole beats, because the listener says so. Clears the
        tally and locks the bar: the evidence that produced the current bar is
        exactly the evidence that has just been overruled, so leaving the
        automatic alignment free to act on it would undo the correction within a
        phrase. */
    void nudgeBar (int beats) noexcept;

    /** Quarters to the bar (METRO): 4, or 3. Passed to the clock; the one's
        votes from the old meter are about positions that no longer exist,
        so both histograms start again and the count must earn its trust.
        A bar the listener locked stays locked. Audio thread. */
    void setBeatsPerBar (int n) noexcept;

    /** The listener has just said "the one is here": this instant is beat
        zero. Snaps the clock onto that quarter (a half-beat correction is
        allowed) even while a part is sounding, holds the bar so the auto
        cannot rotate it back, and asks the decoder to re-anchor lastBeat.
        Automatic hat crests still cannot steal the origin. Not a nudge and
        not a toggle. */
    void declareBarHere() noexcept;

    /** Whether the count is the listener's to move and nobody else's.

        Locked, `alignBarFromVotes` does nothing at all: the histogram keeps
        being built, because it costs nothing and is right again the moment the
        lock comes off, but it never rotates anything. Moving the one and a tap
        that declares it both set this; only the listener clears it.

        It does not freeze the count against the *grid*. When the clock
        re-places its phase over a beat boundary the count still goes with it -
        that is what keeps a locked bar on the beat of the song it was locked
        to, instead of drifting a quarter away from it. */
    void setBarLocked (bool on) noexcept
    {
        barLocked = on;
        if (on)
            barTrustEstablished = true;
    }
    /** Seconds since the analysis last accepted a beat. */
    double secondsSinceBeat() const noexcept { return samplesSinceBeat / sampleRate; }
    bool barIsLocked() const noexcept { return barLocked; }

    /** The band came back after a hole (two quarters muted, a seek in the
        loaded track). Opens a short coming-in window so the one can be
        rotated onto the new downbeats without waiting eight bars of playing
        evidence, and without restarting the tempo decoder.

        `fromPause` is the level detector, not a seek. The clock kept the
        count through the rest, so a bar that was already trusted may only
        move by half a bar, and only on the same margin used while playing.
        A one-quarter move is the battere/levare swap. A seek can still
        land on any quarter.

        Audio thread. No alloc. A lock set by the listener still forbids it. */
    void notifyBarReentry (bool fromPause = false) noexcept;


    void setReportedLatencyMs (float ms) noexcept { reportedLatencyMs = ms; }

    /** A kick strike, timed on the audio of a channel that carries only the
        kick drum. `sampleOffset` is relative to the start of the block about to
        be processed and may be negative; `strength` is 0..1.

        Call before `process` for the block the onset was found in. What it buys
        is precision, not a new reference: the absolute calibration of the clock
        - the pipeline delay, the device round trip, the network's own response
        offset - is measured on the neural path and is left exactly as it is.
        This removes the +/-10 ms of frame quantisation on top of it, which is
        the largest single term left in the phase once everything else is right.
        See Tracking/KickOnsetDetector.h. */
    void notifyKickOnset (int sampleOffset, float strength) noexcept;

    /** The harmony has moved. `sampleOffset` is relative to the start of the
        block about to be processed and may be negative; `strength` is 0..1.

        Used for one thing: which quarter is the one. Harmony changes on bar
        lines, and on material with no drums in it that is the only cue there
        is - measured on a drum-free arrangement, every single change landed on
        the downbeat, where the network's own vote through a speaker is no
        better than a coin. On a full mix it is a lean rather than an answer and
        is weighted as one. See Tracking/HarmonicChange.h. */
    void notifyHarmonicChange (int sampleOffset, float strength) noexcept;

    /** What share of the recent signal carried a chord at all, 0..1 - see
        HarmonicChange::tonalShare. The harmony may only place the bar on
        material that is actually harmonic, and this is the only thing measured
        here that says so stably. */
    void setHarmonicShare (float share) noexcept
    {
        harmonicShare = std::isfinite (share) ? std::clamp (share, 0.0f, 1.0f) : 0.0f;
    }


    /** How long the kick channel has been silent, and whether one is assigned
        at all. A negative value means none is, and everything the kick path
        does is then switched off. */
    void setKickChannelState (bool assigned, float quietSeconds) noexcept;

    /** Whether the kick onsets are landing where the clock says beats are, and
        are therefore worth believing. False when no channel is assigned, and
        also when one is assigned but is not a kick - somebody routing the app
        the full mix by mistake is the case this catches, and it costs nothing
        to catch it. */
    bool kickIsTrusted() const noexcept { return kickTrusted; }

    /** The analysis input has changed character - an empty room becoming a band
        playing. Counted rather than flagged; see
        BeatDecoder::notifyInputRestart.

        The tracker remembers whether it has *ever* seen the input change since
        the app was opened. Until it has, a tempo it found may be the room's -
        measured, an empty room reaches FOLLOWING at 99 BPM with 0.91 confidence.
        A new epoch also makes the bar vote earn its one again. */
    void setInputEpoch (uint32_t epoch, bool preserveComb = false,
                        bool dropQueued = false) noexcept
    {
        const bool changed = ! seenEpoch || epoch != lastInputEpoch;
        if (changed)
            stablePulse = {};
        if (changed && dropQueued)
        {
            glideRebuiltGrid = false;
        }
            if (seenEpoch && epoch != lastInputEpoch)
            {
                // A tap owns the tempo until this point: every block retargets
                // the clock at the tapped BPM, so a song that starts afterwards
                // is never acquired. STOP releases the same three flags, which
                // is why start-then-stop appeared to fix it. A tap during the
                // song still owns it; only a new epoch ends that ownership.
                tapHold = false;
                tapAligned = false;
                tapEstablished = false;
                resetHarmonicListening();
            noNetworkTempoSamples = 0;
            // A new source earns its own level check before its first entry.
            halfLevel = {};
            follower.cancelPhaseRecovery();
            sawInputStart = true;
            // Keep the tempo model across an arrangement entrance, but ask
            // the newly audible rhythm section to establish its own one.
            barTrustEstablished = false;
            std::fill (downbeatVotes, downbeatVotes + 4, 0.0f);
            voteBeats = 0.0f;
            std::fill (harmonyVotes, harmonyVotes + 4, 0.0f);
            harmonyVoteCount = 0.0f;
            // A new source must earn its own metrical level. A preserved epoch
            // is an arrangement entrance in the same song: resetting AUTO
            // there would change the pulse density under a playing part even
            // though the worker deliberately retains its comb and model.
            // A new source's bass has not been heard, including an arrangement
            // entrance that keeps the octave. Old attacks must not vote on it.
            clearBassHint();
            if (! preserveComb && octaveAuto && autoOctave != 0)
            {
                autoOctave = 0;
                autoWant = 0;
                autoHoldSamples = 0;
                neural.setUserOctave (0);
            }
        }
        // A cold epoch before the part has ever played is the band arriving
        // after an intro, and a lock held from that intro is a lock on
        // different music: the worker has just restarted its evidence, but
        // the tracker stayed `following` on the intro's tempo, so the part
        // came in on it a few blocks after the band - before the decoder had
        // read a single band beat - and the sounding keep then folded every
        // new reading onto that level for the rest of the song. EVERYTIME
        // (loaded file): intro read 62.6, band in at 8.7 s, part in at 9.5 s
        // on 62.6, the decoder's first reading (120 at 11.1 s) folded to 60;
        // the true tempo is 123.7. Dropped like a new file, the part waits
        // for the band's own lock. 54 files against the teacher (docs/TODO.md
        // item 96): right tempo, loaded files 78.2 -> 81.6% (EVERYTIME 44k
        // and 48k 0 -> 99%), MIXER -12 dB 76.9 -> 81.0% (VIVERE x2 0 -> 85%,
        // WRECKING BALL 44k 9 -> 83%, THE REASON 48k 97 -> 92%); every other
        // file bit-identical. Entry 1-3 s later on those files only. Not once
        // the part has played (a break inside the song keeps its lock: on
        // WRECKING BALL 44k a cold epoch at 51 s after a break reacquired at
        // the half), and not without a lock (the first epoch from silence).
        const bool staleIntroLock = changed && seenEpoch && epoch != lastInputEpoch
                                    && ! preserveComb && ! hadPlayed
                                    && (currentState == TrackingState::following
                                        || currentState == TrackingState::lowConfidence
                                        || currentState == TrackingState::recovering);
        if (dropQueued)
            newFileEntryPending = true;
        if (dropQueued || staleIntroLock)
        {
            // The hypothesis still in the slot describes the file that just
            // ended. Leaving it there lets the clock keep steering at that
            // tempo until the worker finishes the old queue - which is the
            // same lock STOP appears to release, because disarming clears
            // `sounding` and the on-grid keep stands down.
            neural.invalidatePublicationsBeforeNow();
            // Stay armed. Do not restart the clock: an in-song tempo change
            // never comes through here. A new file does, and the part has to
            // leave the old grid before the decoder is allowed to defend it.
            // Tell the worker the part is quiet now, not at the end of this
            // callback: the on-grid keep otherwise holds the previous file
            // until STOP. `needsResync` adopts a tempo only from a grid serial
            // the restart has not already published.
            neural.setSounding (false);
            // A new source is not a tempo change inside one song. The part is
            // held silent above, so nothing is playing on this clock: keeping
            // the previous tempo, phase and trim is what the second song
            // inherits. Drop them. An in-song tempo change does not come
            // through here, and that one still must not restart the clock.
            follower.reset();
            evidence.restart();
            // The old clock is gone, so its acquisition proof is gone too.
            // Keeping these counters let the next file enter FOLLOWING on its
            // first provisional beat, with the previous file's confidence and
            // listening time. A retained bar hold could also prevent the
            // silent clock from snapping to the new file's beat for seconds.
            samplesSinceBeat = 0;
            lockHoldSamples = 0;
            lineLockSamples = 0;
            lowHoldSamples = 0;
            listeningSamples = 0;
            beatCount = 0;
            smoothedConf = 0.0f;
            inputPeakEnv = 0.0f;
            quietSamples = 0;
            gridMuteSamples = 0;
            ghostLockSamples = 0;
            downbeatHoldSamples = 0;
            barReentrySamples = 0;
            barReentryHalfOnly = false;
            sounding = false;
            hadPlayed = false;
            lockedOnce = false;
            heldBpm = 0.0f;
            currentState = TrackingState::listening;
            if (tempoFollow && ! tapEstablished)
            {
                waitForQuantize = true;
                quantizeWaitSamples = 0;
                needsResync = true;
                resyncGridSerial = lastGridSerial;
                resyncGridArmed = true;
            }
        }
        lastInputEpoch = epoch;
        seenEpoch = true;
        // The worker clears the sticky queue-drop bit after consuming it.
        // Re-publishing the same epoch on every audio block could race that
        // clear and re-arm the restart for a file that has already begun.
        if (changed || dropQueued)
            neural.setInputEpoch (epoch, preserveComb, dropQueued);
    }

    /** The un-normalised analysis input is plainly music-level. This must be
        supplied before analysis make-up: after make-up an empty room is raised
        to the network's operating level and is indistinguishable by amplitude. */
    void setSourceAudible (bool audible) noexcept
    {
        if (audible)
            heardMusic = true;
    }

    struct Output
    {
        ClockTick     clock;
        TrackingState state = TrackingState::idle;
        Subdivision   subdivision = Subdivision::sixteenth;
        /** Resolution the clock is emitting pulses at, for the groove. */
        int           clockPulsesPerBeat = 4;
        float         bpm = 0.0f;
        float         targetBpm = 0.0f;
        float         tempoTrimBpm = 0.0f;
        float         observedPhaseErrorBeats = 0.0f;
        uint32_t      phaseRecoveryEvents = 0;
        float         silentSnapBeats = 0.0f;
        uint32_t      silentSnapCount = 0;
        uint32_t      phaseNudgeCount = 0;
        float         confidence = 0.0f;
        float         beatPhase = 0.0f;
        float         barPhase = 0.0f;
        bool          percussionShouldPlay = false;
        bool          tapLocked = false;
        bool          tempoOwned = false;
        FollowBar     followBar = FollowBar::ready;
        int           beatsElapsed = 0;
        bool          aiOnnx = false;
        bool          aiModelFailed = false;
        bool          hypValid = false;
        bool          harmonicTempoSource = false;
        float         neuralBpm = 0.0f;
        /** Probe diagnostics for matching a worker publication to an offline
            activation dump. Scalars only; no work is added to the callback. */
        uint64_t      analysisFrameIndex = 0;
        int64_t       analysisSample = 0;
        /** neural.samplesFed() minus analysisSample. -1 without a neural publication. */
        int64_t       analysisAgeSamples = -1;
        float         pBeat = 0.0f;
        float         pDownbeat = 0.0f;
        /** Measured analysis-plus-output delay the clock is running ahead by. */
        float         leadMs = 0.0f;
        TempoRegime   regime = TempoRegime::unknown;
        float         combBpm = 0.0f;
        float         combRawBpm = 0.0f;   // unfolded, for OctaveDoubt
        bool          levelSettled = false;
        float         fitResidual = 1.0f;
        float         fitCoverage = 0.0f;
        float         shortFitBpm = 0.0f;
        float         longFitBpm = 0.0f;
        float         shortFitResidual = 1.0f;
        bool          projectedPulse = false;
        TempoTransitionState tempoTransitionState = TempoTransitionState::stable;
        TempoTransitionReason tempoTransitionReason = TempoTransitionReason::none;
        float         tempoTransitionBpm = 0.0f;
        float         tempoTransitionConfidence = 0.0f;
        int           tempoTransitionIntervals = 0;

        /** Copy only a complete, valid worker publication. The audio callback
            calls this once per block; invalid or absent evidence clears every
            scalar so stale transition diagnostics cannot survive a dropout. */
        void setTempoTransitionDiagnostics (const BeatHypothesis* latest) noexcept
        {
            if (latest != nullptr && latest->valid)
            {
                tempoTransitionState = latest->transitionState;
                tempoTransitionReason = latest->transitionReason;
                tempoTransitionBpm = latest->transitionBpm;
                tempoTransitionConfidence = latest->transitionConfidence;
                tempoTransitionIntervals = latest->transitionIntervals;
                return;
            }

            tempoTransitionState = TempoTransitionState::stable;
            tempoTransitionReason = TempoTransitionReason::none;
            tempoTransitionBpm = 0.0f;
            tempoTransitionConfidence = 0.0f;
            tempoTransitionIntervals = 0;
        }

        /** Direct-feed motion diagnostics, same copy/clear contract as the
            transition scalars above. Nothing consumes them as authority. */
        float fastTempoDeviation = 0.0f;
        float fastIntervalDeviation = 0.0f;
        int   fastTempoEvidence = 0;
        int   fastTempoDirection = 0;

        void setTempoMotionDiagnostics (const BeatHypothesis* latest) noexcept
        {
            const BeatHypothesis cleared {};
            const BeatHypothesis& h = latest != nullptr && latest->valid ? *latest : cleared;
            fastTempoDeviation = h.fastTempoDeviation;
            fastIntervalDeviation = h.fastIntervalDeviation;
            fastTempoEvidence = h.fastTempoEvidence;
            fastTempoDirection = h.fastTempoDirection;
        }
        /** True for a moment after a tap has declared where beat one is, so the
            UI can show that the gesture landed rather than leaving the player
            guessing whether the bar moved because of them. */
        bool          barDeclared = false;
        /** And whether the count is now the listener's. Reported rather than
            assumed, because a tap sets it as well as the on-screen control, and
            the screen has to say so either way. */
        bool          barLocked = false;
        /** Times the analysis lost audio because the worker fell behind, and
            how many loops that worker has run. Both are diagnostics, and both
            are worth having: a gap costs the recent evidence, and a worker
            spinning is a battery draining. */
        int64_t       analysisGaps = 0;
        /** Input samples fed but not yet analysed. */
        int           analysisBacklog = 0;
        /** The metrical level actually in force, whether AUTO or the listener
            picked it. Reported rather than assumed, so the screen can say what
            the part is being played at rather than what was asked for. */
        int           tempoOctave = 0;
        /** How well the analysis is fitting compared with how well it has been
            fitting on this song, 1 down to 0.3, and the constant the clock is
            therefore averaging its phase over. Diagnostics: together they say
            whether a passage the listener can hear going soft is one the clock
            has noticed. */
        float         evidenceTrust = 1.0f;
        float         gridTauSec = 0.0f;
        /** The kick channel: strikes counted since the tracker was reset,
            whether they are being believed, and whether the channel says the
            drummer has stopped. */
        int           kickOnsets = 0;
        bool          kickTrusted = false;
        bool          drumsOut = false;
        /** Harmonic changes counted, and whether the bar is currently being
            placed from them rather than from the network. */
        int           harmonicChanges = 0;
        bool          barFromHarmony = false;
        /** How clear the harmony's histogram is: the winner's share of it less
            the runner-up's. Near one is a chord on every bar line; near zero is
            material the chroma has nothing to say about. */
        float         harmonyMargin = 0.0f;
        /** How many times the automatic alignment has rotated the bar since the
            tracker was reset. Diagnostic, and the only way from outside to know
            that a rotation has just happened - which is the moment the count is
            held still, and therefore the moment worth asking what else that
            hold is stopping. */
        int           barRotations = 0;
        /** The rotations by one or three quarters: the ones that move a clap
            from 2 and 4 onto 1 and 3. Half a bar leaves it where it was. */
        int           barOddRotations = 0;
        /** True when the one has been established for quarter-specific voices
            (the clap on 2 and 4). A weak later vote does not revoke the
            established bar; a new source or a bar re-entry does. */
        bool          barTrusted = false;
        /** True while the post-cut coming-in window is open. Diagnostic. */
        bool          barReentry = false;
    };

    void start() noexcept;
    void stop() noexcept;
    void tap (double timeSeconds) noexcept;

    Output process (const float* mono, int numSamples) noexcept;

    /** Input samples fed to the analysis but not yet analysed, read live rather
        than as of the last `process`. The probes wait on this to make a run
        repeatable: otherwise how far behind the worker happens to be is decided
        by the host's scheduler, and the same build measures differently from
        one run to the next. */
    int analysisBacklog() const noexcept { return neural.backlog(); }
    float analysisInferMs() const noexcept { return neural.inferMs(); }
    float analysisLoadPercent() const noexcept { return neural.loadPercent(); }
    bool analysisUsesCoreMl() const noexcept { return neural.usingCoreMl(); }
    int64_t analysisCompletedSamples() const noexcept
    {
        return neural.completedSamples();
    }
    uint32_t hypothesisPublicationSequence() const noexcept
    {
        return neural.publicationSequence();
    }

    TrackingState state() const noexcept { return currentState; }
    bool tryLoadHypothesis (BeatHypothesis& out) const noexcept { return neural.tryLoad (out); }

private:
    void updateState (float confidence, bool hadBeat, bool loudEnough, bool periodic, int numSamples) noexcept;
    bool holdEntryForLevel (int numSamples) noexcept;
    void recordDownbeatVote (int at, float strength, int elapsedBeats) noexcept;
    void alignBarFromVotes (bool comingIn) noexcept;
    /** One source's opinion about the bar, acted on or not. Returns true when
        it moved the count, so the caller can stop asking. */
    bool tryAlignFrom (const float* votes, float evidence, bool comingIn,
                       float extraMargin) noexcept;
    bool barIsTrustedNow() noexcept;
    bool holdSoundingLevel (float bpm, uint32_t gridSerial) noexcept;
    void updateAutoOctave (float bpm, bool periodic, int numSamples,
                           bool metricalHintValid, int metricalHint) noexcept;
    void holdBarDecision() noexcept;
    void requestBassLevel (int want, float nnBpm, float shifted) noexcept;
    /** Cancel an unconfirmed worker request. A confirmed level belongs to
        the clock and survives clearing the attack history. */
    void clearBassHint() noexcept
    {
        if (bassLevelHold && ! bassLevelAcked && octaveAuto)
        {
            // Merely lifting the entry gate leaves a delayed worker free to
            // apply the stale octave after the first note has already sounded.
            autoOctave = autoWant = bassPreviousOctave;
            autoHoldSamples = 0;
            neural.setUserOctave (autoOctave);
        }
        bassLevel.reset();
        bassLevelHold = false;
        bassLevelAcked = false;
        bassExpectBpm = 0.0f;
        bassFromBpm = 0.0f;
        bassAckSeq = 0;
        bassAckSamples = 0;
        bassQuietSamples = 0;
        bassSteadyBpm = 0.0f;
        bassFitSamples = 0;
        bassFitCoverage = 0.0f;
    }

    void updateKickTrust (float phaseErr) noexcept;

    NeuralBeatTracker neural;
    TempoFollower     follower;
    EvidenceTrust     evidence;
    HarmonicTempo     harmonicTempo;
    /** Slow-median changes only. Never a bar vote. Used on a direct feed when
        the fast harmonic estimate is not valid and the network has no tempo. */
    HarmonicChange    harmonicFloor;
    HarmonicTempo     harmonicReserve;
    bool harmonicSourceActive = false;
    /** 0 none, 1 fast harmonic, 2 slow reserve. A change of reader rebaselines
        serials and the beat index; it does not reset the clock. */
    int harmonicReader = 0;
    /** True only while the reserve chromagram is being fed. Cleared by the
        single reset that stops it. */
    bool reserveListening = false;
    int64_t harmonicBeatIndex = -1;
    uint32_t harmonicBeatSerial = 0;
    void resetHarmonicReserve() noexcept;
    void resetHarmonicListening() noexcept;
    bool selectHarmonicSource (BeatHypothesis& hyp, bool haveHyp, int numSamples) noexcept;
    int               noNetworkTempoSamples = 0;

    /** The kick channel's state, as the audio thread last reported it. */
    bool  kickAssigned = false;
    float kickQuietSec = 0.0f;
    int   kickOnsetCount = 0;
    bool  kickTrusted = false;
    /** A running share of kick strikes that landed near a beat of the clock.
        A channel that is not a kick fails this immediately and permanently;
        one that is passes it inside a bar. */
    float kickOnGrid = 0.0f;
    float kickSeen = 0.0f;
    /** Pending onsets for the block about to be processed. */
    static constexpr int kMaxPendingKicks = 8;
    int   pendingKicks = 0;
    int   pendingKickOffset[kMaxPendingKicks] {};
    float pendingKickStrength[kMaxPendingKicks] {};

    TrackingState currentState = TrackingState::idle;
    Subdivision userSubdivision = Subdivision::autoDetect;
    Subdivision effectiveSubdivision = Subdivision::sixteenth;

    double sampleRate = 48000.0;
    uint32_t lastBeatSerial = 0;
    uint32_t lastGridSerial = 0;
    bool glideRebuiltGrid = false;
    /** How long the decoder has held FISSO on one grid under a sounding part;
        see TempoFollower::setFixedDirectFeed. */
    uint32_t fixedGridSerial = 0;
    int fixedGridSamples = 0;
    StablePulse stablePulse;
    /** Diagnostics for the STOP/START log: the last silent placement. */
    float lastSilentSnapBeats = 0.0f;
    uint32_t silentSnapCount = 0;
    uint32_t phaseNudgeCount = 0;
    bool seenSerials = false;
    TempoTransitionConsumer transitionConsumer;
    float lastLeadMs = 0.0f;
    int samplesSinceBeat = 0;
    int lockHoldSamples = 0;
    int lowHoldSamples = 0;
    int listeningSamples = 0;
    int beatCount = 0;
    float smoothedConf = 0.0f;
    float heldBpm = 0.0f;
    float reportedLatencyMs = 0.0f;
    float inputPeakEnv = 0.0f;
    int quietSamples = 0;
    int gridMuteSamples = 0;
    int ghostLockSamples = 0;
    bool armed = true;
    bool speakerFollow = false;
    bool tempoFollow = true;
    uint32_t userTempoGen = ~0u;
    bool lockedOnce = false;
    bool tapHold = false;
    bool tapAligned = false;
    bool tapEstablished = false;
    /** Whether the input has changed character since the app was opened, and
        the last value the engine reported. See setInputEpoch. */
    bool sawInputStart = false;
    bool seenEpoch = false;
    uint32_t lastInputEpoch = 0;
    bool waitForQuantize = false;
    bool heardMusic = false;
    /** The decoder's tempo and its comb name the same pulse (or an octave of
        it). Automatic entry waits for it; see updateState. */
    bool entryTempoAgrees = false;
    /** How long an otherwise ready entry has waited for that agreement. */
    int entryWaitSamples = 0;
    /** How long the confidence has stayed at kEntryConfSettled while
        listening, and how long everything else has been ready while it
        had not (BeatTracker.cpp, kEntryConfSettled). */
    int entryConfHeldSamples = 0;
    int entryConfWaitSamples = 0;
    bool entryConfExempt = false;
    /** The first entry after STOP or a new source waits while the level may
        be half the pulse; see holdEntryForLevel and HalfLevelCheck. */
    HalfLevelCheck halfLevel;
    /** Confident, comb-agreed entry time. Direct feeds may retain a completed
        proof through a tempo change while sounding on a supported grid. */
    int lineLockSamples = 0;
    bool startImmediately = false;
    bool hadPlayed = false;
    bool needsResync = false;
    bool newFileEntryPending = false; // An explicit replacement keeps the pending pulse-level proof.
    int nudgeSamples = 0;
    int nudgeSide = 0;
    bool resyncGridArmed = false;
    uint32_t resyncGridSerial = 0;
    bool waitForSongBeat = false;
    /** Whether a stroke actually came out last block. Nothing on the grid means
        nothing to disturb by moving it, which is the difference between placing
        the clock and having to lean it into place. */
    bool sounding = false;
    /** The level the listener chose, the level AUTO has settled on, the level it
        is arguing for, and how long it has been arguing. */
    int  userOctave = 0;
    bool octaveAuto = true;
    int  autoOctave = 0;
    int  autoWant = 0;
    int  autoHoldSamples = 0;
    /** Bass evidence has chosen the level for this entry and the range rule
        must not take it back before the part plays. Cleared once the part
        is in, and on silence, STOP, a manual level, FISSO, tap, speaker or
        a new source — it must not disable AUTO after that. */
    bool bassLevelHold = false;
    /** Worker has republished a measured tempo at the requested level. */
    bool bassLevelAcked = false;
    int bassPreviousOctave = 0;
    float bassExpectBpm = 0.0f;
    float bassFromBpm = 0.0f;
    uint32_t bassAckSeq = 0;
    int bassAckSamples = 0;
    int bassQuietSamples = 0;
    float bassSteadyBpm = 0.0f;
    int bassFitSamples = 0;
    float bassFitCoverage = 0.0f;
    BassLevel bassLevel;
    /** The grid serial on which holdSoundingLevel last moved the level: the
        worker has not applied that shift until a later serial arrives. */
    uint32_t levelHoldSerial = 0;
    bool levelHoldPending = false;
    int tapHoldSamples = 0;
    int downbeatHoldSamples = 0;
    bool barLocked = false;
    /** The bar as a histogram over its four quarters: how much downbeat the
        network has found on each, decayed, and how many beats have gone into
        it. The count is what says whether the shares mean anything yet, and it
        is kept separately because activation and evidence are different
        quantities - a network that is loud about every beat has said nothing. */
    float downbeatVotes[4] {};
    float voteBeats = 0.0f;
    bool  barTrustEstablished = false;
    int   barRotations = 0;
    int   barOddRotations = 0;
    int   halfBarStreak = 0;        // beats the half-bar move has kept winning (item 121)
    bool  halfCandidateThisBeat = false;
    /** Samples remaining in the post-cut coming-in window. Zero is closed. */
    int   barReentrySamples = 0;
    /** Set when a pause re-opens the window on a bar that was already
        trusted. Only a half-bar rotation is then accepted. */
    bool  barReentryHalfOnly = false;

    /** The bar as the harmony votes on it, one vote per chord change, decayed
        the same way the network's is. Kept apart from the network's histogram
        rather than added into it: they are not the same quality of evidence -
        on material with no drums the harmony is the only evidence there is -
        and mixing them would hide which one answered. */
    float harmonyVotes[4] {};
    float harmonyVoteCount = 0.0f;
    int   harmonicChangeCount = 0;
    bool  barFromHarmony = false;
    float harmonicShare = 0.0f;
    static constexpr int kMaxPendingHarmony = 4;
    int   pendingHarmony = 0;
    int   pendingHarmonyOffset[kMaxPendingHarmony] {};
    float pendingHarmonyStrength[kMaxPendingHarmony] {};
    int   barDeclaredSamples = 0;

    int quantizeWaitSamples = 0;
    double lastTapSec = -1.0;
    float tapIoi[8] {};
    int tapIoiWrite = 0;
    int tapIoiFilled = 0;
};

} // namespace vp
