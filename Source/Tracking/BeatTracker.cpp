#include "Tracking/BeatTracker.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace vp
{

namespace
{
    // Sixteenths. See the note in process().
    constexpr int kClockPulsesPerBeat = 4;

    // How long to hold out for a downbeat before coming in on any quarter.
    // Percussion entering mid-bar is the kind of mistake a listener hears
    // immediately, so this is generous - but it cannot be unbounded, because
    // material the network never finds a downbeat in would then never start.
    constexpr double kBarsBeforeGivingUp = 4.0;

    // Beats the histogram has to hold before it is worth acting on while
    // waiting to come in, and the larger number needed to move a bar that is
    // already playing - where the correction is something the listener hears.
    // The decayed counter reaches this after the eighth accepted beat, so a
    // clear opinion can place the one by the end of two bars (6.63 at the
    // current kVoteDecay; it was 7 when the decay was 0.982 - the beat count
    // is the decision, the number only follows it, docs/TODO.md item 106). Waiting twelve used to
    // require thirteen beats in practice: more than three bars before a player
    // could even call the first quarter. The confidence margin below still has
    // to win; this only removes evidence that arrived after the deadline.
    constexpr float kBeatsToTrustTheBar = 6.6f;
    // The counter is `v = v * kVoteDecay + 1` and converges to 20 at the
    // current decay; 11.6 is the same share of that limit (0.58) that 32 was of
    // 55.6 when the decay was 0.982, i.e. the twelfth beat - three bars - rather
    // than the forty-seventh. See kVoteDecay for why it is short now.
    constexpr float kBeatsToMoveTheBar = 11.6f;
    // What a listener-declared one (SPOSTA L'1 / L'1 e' QUI) starts the vote
    // with: a full count, so the network has to argue a long while against it
    // once the lock comes off. Unchanged from when it was kBeatsToMoveTheBar.
    constexpr float kLockedBarVotes = 32.0f;
    // Two bars: with per-beat decay this threshold is crossed by the eighth
    // vote (see kBeatsToTrustTheBar). After a hole the new downbeats are a flip of 1 vs 3, not a noisy
    // plurality, so there is no reason to charge a ninth beat.
    constexpr float kBeatsToTrustReentry = 6.6f;
    // Four bars at the current tempo. Long enough for the eight beats of
    // evidence, short enough that a false hole does not leave the clap muted
    // for a phrase.
    constexpr double kBarReentryBars = 4.0;

    // Per beat (it used to be per downbeat *event*, so the window was a
    // function of how sure the network happened to be). Half the weight is
    // gone after 13.5 beats - three bars and a half. It was 0.982 (38 beats,
    // ten bars), and measured against the offline teacher that was what kept
    // the count wrong: on the 54-file bench the app already matched the best
    // fixed alignment per song (72.1 vs 72.7% of true ones, loaded files),
    // while realigning every four bars would reach 88%, because the true one
    // moves mid-song (odd bars, pick-ups, sections) and the long memory needed
    // ten bars to follow. Bench split by song, chosen on one half, checked on
    // the other (docs/TODO.md item 106), true one counted as one, loaded file /
    // MIXER -12 dB: held-out half 73.0 / 82.6 -> 78.2 / 85.1%; 0.93 was 79.3 /
    // 85.1 and 0.90 dropped. The cost is audible: bar rotations 0.27 -> 0.39
    // per minute (loaded) and 0.21 -> 0.45 (MIXER), and of those 14 and 19
    // moved a one that was right (1 and 4 before). 0.95 is the listener's
    // choice between the two. Tempo, phase and rate surges unchanged.
    constexpr float kVoteDecay = 0.95f;
    // The harmony keeps the long memory it was measured with: chord changes
    // arrive about once a bar, not once a beat.
    constexpr float kHarmonyVoteDecay = 0.982f;

    /** Harmonic changes the histogram has to hold before the harmony is allowed
        to place the bar. One change is an anecdote; eight is a section, and on
        material that changes chord once a bar that is eight bars of agreement.
        Decayed per change by kHarmonyVoteDecay, so an arrangement that stops
        moving stops answering. */
    constexpr float kChangesToTrustTheBar = 8.0f;

    /** How much clearer than the network the harmony has to be before it is
        allowed to answer. On top of the ordinary margins, so coming in it needs
        0.30 of the histogram clear of the runner-up and playing it needs 0.40.
        
        Not near-unanimity: in the engine even the good case only reaches
        0.35-0.45, because a chord change is timed to a quarter of a beat at
        best and the votes spread over two quarters. Asking for more than the
        good case can give was the first attempt, and it switched the whole
        thing off.

        And this is the *second* line of defence, not the first. On material the
        harmony has nothing to say about, what actually protects the bar is that
        the network is asked first and answers - the margin only matters where
        both are unsure. Worth being exact about, because the margin on a kit
        track is not a stable number: measured at 0.10 on one run and 0.36 on
        another of the same material, which is a chroma reading drums and
        getting a different answer each time. It is not a line that would hold
        on its own, and it is not being asked to. */
    constexpr float kHarmonyExtraMargin = 0.20f;

    /** And the gate that actually holds: what share of the signal carried a
        chord at all. The margin above is not a line - measured on one kit track
        across five runs it came out anywhere from 0.07 to 0.58 - because a
        chroma pointed at drums finds a different arbitrary answer every time,
        and at 0.58 it rotated the bar on that track three times. How often the
        material is tonal is a property of the material rather than of a draw,
        and it separates them:

            a kit track                        tonal share 0.32
            a band with no drummer             tonal share 0.55

        Thin - a factor of a little under two, where the kick channel's own
        guard separates by four - and it is the honest width of it. The line is
        set below the good case rather than half way, because both figures are
        maxima over their runs and the gate reads the instantaneous value. */
    constexpr float kHarmonicShareToTrust = 0.42f;

/** How long the network has to have had no tempo before the harmony is asked
    for one. See where it is used: a fill is a second of silence and a voice
    with a guitar is a song of it. */
constexpr float kNoNetworkTempoSec = 6.0f;

    // How far the winner has to stand clear of the runner-up before the bar is
    // moved at all - and how much further while the part is playing. Shares of
    // the histogram, so four quarters the network cannot separate sit at 0.25
    // each and no margin at all is available: material that carries no bar
    // leaves the count where it is instead of being rotated onto noise.
    //
    // Measured over the thirty rendered tracks, the margin the winner actually
    // achieves separates the two cases cleanly: 0.34 on a line feed, where the
    // network finds the true one in 73% of bars, against 0.014 through an iPad
    // speaker and a room, where it is no better than a coin. See
    // scripts/probe_bar.cpp.
    constexpr float kBarWinMargin = 0.10f;
    constexpr float kBarWinMarginPlaying = 0.20f;
    // The network alone may move a trusted one by a quarter while the part is
    // playing, but only this far clear of the runner-up (normalised shares).
    // Item 61 asked the harmony to agree first; on a live mix it mostly says
    // nothing, so a count that slipped a quarter stayed there for the rest of
    // the song while the network named the right quarter: FLAMINGO 4500 the
    // last 70 bars on the 4, GARDEN 600 the last 40. Against the offline beat
    // truth (scripts/analysis/truth.py, docs/TODO.md item 87) true ones the
    // part counts as one 50.6 -> 57.5% (0.45: 57.3), no song lower, phase
    // unchanged; `VPTests --bar` 10/0.
    constexpr float kBarNetAloneMargin = 0.30f;
    // The part enters only once the decoder's tempo and the comb over the
    // activation agree, at this ratio or an octave of it. Three peaks were
    // enough before, and on the song bench 21 of 46 files entered more than
    // 3% off the tempo the song settles on - SALLY live at 80 against a band
    // at 103 for fourteen seconds, ratios of 4:3 and 3:2, the tempo of an
    // intro. With the comb asked first: 10 of 46, mean entry error 10.9 ->
    // 4.7%, phase over the first 8 s 79 -> 51 ms; the cost is entering 3 s
    // later in the median (3.6 s on a live set, nothing on most records).
    // The listener chose later and right (docs/TODO.md item 87). Also asking
    // the comb's level to be settled took the error to 2.5% for 7.4 s.
    constexpr float kEntryCombAgree = 0.03f;
    // ...but never longer than this: the comb is slow on slow tempos (52 BPM on
    // the level sweep entered at 8-17 s instead of 1.9), and the listener
    // accepted three or four seconds, not a verse.
    constexpr double kEntryCombWaitSec = 12.0;
    // The part comes in only once the confidence has *settled*: at or above
    // this for kEntryConfHoldSec, or after kEntryConfWaitSec spent ready for
    // everything else. The confidence before an entry separates the entries
    // that start right from the ones that do not (AUC 0.80 BRANO / 0.83
    // MIXER on its 3 s minimum, 54 files), and before this the part came in
    // on the first block that crossed 0.22: half the BRANO entries had one of
    // their first four strokes off (tempo 4:3 or 3:2, octave, levare).
    // Measured (docs/TODO.md item 129), today -> this, BRANO / MIXER -12 dB:
    // first four strokes right 26 -> 36 / 33 -> 36 of 54; seconds played
    // wrong in the 25 s from today's entry 505 -> 322 / 347 -> 288, and of
    // the seconds no longer played 85% / 74% were wrong (37% / 28% on
    // average); waiting 1.3 s more in the median (MIXER 0), 15-21 s only on
    // songs that today play wrong for the whole first 25 s (WRECKING BALL
    // 04, UNA CANZONE, FLAMINGO 1200, VIVERE). Held on both halves of the
    // titles. Whole songs: MIXER right tempo 85.7 -> 86.2%; BRANO 81.7 ->
    // 80.2%, all of it VIVERE 48k, the bench's split 50/100 song, turning to
    // the other octave. The listener chose this over a hard 6 s cap (fewer
    // wrong seconds saved: 378) and over no rule.
    constexpr float  kEntryConfSettled = 0.60f;
    constexpr double kEntryConfHoldSec = 4.0;
    constexpr double kEntryConfWaitSec = 6.0;
    // A direct feed held this long, this confident, counts as somebody playing
    // even without a quiet-to-loud edge or a heavy low end (see alreadyPlaying).
    constexpr double kLineLockSec = 4.0;
    constexpr float kLineLockConf = 0.80f;
    // The same on the iPad microphone, held twice as long because an empty room
    // does lock there. --speaker bench (docs/TODO.md item 132): never entered
    // 4 -> 0 of 54 (in at 18-46 s, 97-100% of the played beats on the right
    // tempo), every other entry unchanged (first four beats right 31 -> 31 of
    // 50). Rooms rendered for it (noise at two levels, talk) stay silent at 8 s
    // as they did before; their confidence peaks at 0.74-0.95 but not for 8 s.
    constexpr double kSpeakerLockSec = 8.0;

    // And once moved, left alone for four bars at 100 BPM. Anything shorter and
    // two disagreeing votes can trade the bar back and forth inside one phrase.
    constexpr double kBarMoveHoldSeconds = 9.6;


    // AUTO half/double. The upper bound still folds an uncomfortably fast pulse
    // down. The lower bound deliberately sits below BeatDecoder's 50 BPM
    // reported floor: 50 is a real requested playing tempo, not a value AUTO
    // may silently double. Slow music with loud eighths is decided instead by
    // the causal bar-cadence evidence published by BeatDecoder.
    constexpr float kOctaveTooFast = 168.0f;
    constexpr float kOctaveTooSlow = 49.0f;

    // Held before it is taken. Changing the metrical level in the middle of a
    // song is one of the most audible things this app can do, and a reading that
    // has only just arrived is not evidence enough to do it on.
    constexpr double kAutoOctaveHoldSeconds = 2.5;

    // How long the one stays marked after a tap has declared it.
    constexpr double kBarDeclaredFlashSeconds = 0.9;
    // "L'1 è QUI" pressed in this part of the clock's beat means the grid is
    // on the levare: the press is about half a beat from any beat we have.
    // Lopsided because a press only ever arrives late: touch and output
    // latency put a press on the true one at 0.5 + 0.05..0.20 of a beat when
    // the grid is on the levare, and a press on a right grid at 0..0.20. The
    // old +-0.15 band around 0.5 missed the late presses, which then only
    // renumbered the bar and left the part on the levare - reported live
    // (2026-10-21, "difficilmente si riesce a farlo rientrare"). docs/TODO.md
    // item 132.
    constexpr float kLevarePressFrom = 0.30f;
    constexpr float kLevarePressTo   = 0.75f;

    // The pipeline delay computed below is a geometric figure - where the
    // analysis frame sits in the input stream - and it comes out about one hop
    // too long. Measured against a notated click through the real network, the
    // clock ran a steady 15-20 ms *ahead* of the song at 78, 100 and 138 BPM:
    // constant in milliseconds rather than in beats, which is what identifies
    // it as a fixed pipeline offset and not a rate error.
    //
    // The old 20 ms value covered only 78, 100 and 138 BPM and was rounded to
    // one hop. Extending the same muted click measurement to 120 and 156 found
    // the real envelope at +3.44 .. -8.98 ms: the high-tempo edge was outside
    // the unchanged 8 ms heard-phase budget even with no part playing. A 17 ms
    // minimax calibration centres that measured envelope at about +/-6.3 ms.
    // This remains a calibration, not a derivation: the geometry in
    // NeuralBeatTracker::analysisSampleFor checks out frame by frame, and the
    // tempo-dependent residue is the network/decoder response to the click.
    // See .superpowers/sdd/phase-156-root-cause.md.
    constexpr float kAnalysisLeadTrimSec = 0.017f;
    // The analysis FIFO holds 2^19 samples, 10.9 s at 48 kHz.
    constexpr float kMaxProjectionSec = 10.0f;
}

void BeatTracker::setBeatModel (std::unique_ptr<IBeatModel> m)
{
    neural.setModel (std::move (m));
}

void BeatTracker::prepare (double sr) noexcept
{
    sampleRate = sr > 1.0 ? sr : 48000.0;
    halfBarStreak = 0;
    follower.prepare (sampleRate);
    harmonicTempo.prepare (sampleRate);
    harmonicReserve.prepare (sampleRate);
    harmonicFloor.prepare (sampleRate);
    harmonicFloor.setSlowMedian (true);
    bassLevel.prepare (sampleRate);
    neural.start (sampleRate);
    reset();
}

void BeatTracker::suspendAnalysis()
{
    neural.stop();
}

void BeatTracker::reset() noexcept
{
    neural.invalidatePublicationsBeforeNow();
    transitionConsumer.reset();
    follower.reset();
    harmonicTempo.reset();
    harmonicReserve.reset();
    harmonicFloor.reset();
    harmonicFloor.setSlowMedian (true);
    harmonicSourceActive = false;
    harmonicBeatIndex = -1;
    harmonicReader = 0;
    reserveListening = false;
    harmonicBeatSerial = 0;
    noNetworkTempoSamples = 0;
    evidence.reset();
    kickAssigned = false;
    kickQuietSec = 0.0f;
    kickOnsetCount = 0;
    kickTrusted = false;
    kickOnGrid = 0.0f;
    kickSeen = 0.0f;
    pendingKicks = 0;
    std::fill (harmonyVotes, harmonyVotes + 4, 0.0f);
    harmonyVoteCount = 0.0f;
    harmonicShare = 0.0f;
    harmonicChangeCount = 0;
    barFromHarmony = false;
    pendingHarmony = 0;
    currentState = TrackingState::listening;
    effectiveSubdivision = Subdivision::sixteenth;
    lastBeatSerial = 0;
    lastGridSerial = 0;
    glideRebuiltGrid = false;
    seenSerials = false;
    lastLeadMs = 0.0f;
    samplesSinceBeat = 0;
    lockHoldSamples = 0;
    lowHoldSamples = 0;
    listeningSamples = 0;
    beatCount = 0;
    smoothedConf = 0.0f;
    heldBpm = 0.0f;
    inputPeakEnv = 0.0f;
    quietSamples = 0;
    gridMuteSamples = 0;
    ghostLockSamples = 0;
    lockedOnce = false;
    tapHold = false;
    tapAligned = false;
    tapEstablished = false;
    sawInputStart = false;
    seenEpoch = false;
    lastInputEpoch = 0;
    waitForQuantize = false;
    heardMusic = false;
    stablePulse = {};
    lineLockSamples = 0;
    hadPlayed = false;
    halfLevel = {};
    sounding = false;
    needsResync = false;
    newFileEntryPending = false;
    resyncGridArmed = false;
    waitForSongBeat = false;
    armed = false;
    clearBassHint();
    autoOctave = octaveAuto ? 0 : userOctave;
    autoWant = autoOctave;
    autoHoldSamples = 0;
    neural.setUserOctave (autoOctave, ! octaveAuto);
    tapHoldSamples = 0;
    downbeatHoldSamples = 0;
    barLocked = false;
    std::fill (downbeatVotes, downbeatVotes + 4, 0.0f);
    voteBeats = 0.0f;
    barTrustEstablished = false;
    barRotations = 0;
    barOddRotations = 0;
    barReentrySamples = 0;
    barReentryHalfOnly = false;
    quantizeWaitSamples = 0;
    lastTapSec = -1.0;
    barDeclaredSamples = 0;
    tapIoiWrite = 0;
    tapIoiFilled = 0;
    std::fill (tapIoi, tapIoi + 8, 0.0f);
    userTempoGen = ~0u;
}

void BeatTracker::setFollowStrength (FollowStrength s) noexcept
{
    follower.setFollowStrength (s);
}

void BeatTracker::setTempoFollow (bool on) noexcept
{
    if (on == tempoFollow)
        return;

    // SEGUI after FISSO: the listener asked the analysis to drive again, so a
    // tap that had owned the tempo no longer does. Calling this every block
    // with the same value is a no-op above, so a count-in that is still
    // landing is not cleared.
    if (on)
    {
        tapEstablished = false;
        tapHold = false;
        tapAligned = false;
    }
    else
        resetHarmonicListening();
    // FISSO listens to nothing, and coming back to SEGUI must not inherit
    // attacks heard under the other mode.
    clearBassHint();
    tempoFollow = on;
}

void BeatTracker::setUserTempo (float bpm, uint32_t generation) noexcept
{
    if (generation == userTempoGen)
        return;
    userTempoGen = generation;
    if (! std::isfinite (bpm) || bpm < 50.0f || bpm > 200.0f)
        return;

    heldBpm = bpm;
    follower.forceTempo (bpm);
    follower.setTargetTempo (bpm, 0.95f);
    currentState = TrackingState::following;
    lockedOnce = true;
}

void BeatTracker::setSubdivisionOverride (Subdivision s) noexcept
{
    userSubdivision = s;
}

void BeatTracker::start() noexcept
{
    armed = true;
    waitForQuantize = true;
    quantizeWaitSamples = 0;
    if (currentState == TrackingState::idle || currentState == TrackingState::stopped)
        currentState = TrackingState::listening;
    // A fresh file must earn entry. For a warm live input, do not promote
    // a currently valid provisional AUTO level before its level check.
    BeatHypothesis current;
    const bool pendingLevel = ! lockedOnce && octaveAuto
        && neural.tryLoad (current) && current.valid
        && ((autoOctave < 1 && heldBpm * 2.0f <= kOctaveTooFast) || halfLevel.doubled);
    if (heldBpm > 50.0f && ((! newFileEntryPending && ! pendingLevel)
                          || tapEstablished || ! tempoFollow || startImmediately))
    {
        currentState = TrackingState::following;
        follower.setTargetTempo (heldBpm, 0.90f);
        if (needsResync)
            waitForSongBeat = true;
    }
}

void BeatTracker::stop() noexcept
{
    resetHarmonicListening();
    armed = false;
    stablePulse = {};
    lineLockSamples = 0;
    waitForQuantize = false;
    tapHold = false;
    tapAligned = false;
    tapEstablished = false;
    if (hadPlayed)
        needsResync = true;
    hadPlayed = false;
    clearBassHint();
    halfLevel = {};
    waitForSongBeat = false;
    barTrustEstablished = false;
    std::fill (downbeatVotes, downbeatVotes + 4, 0.0f);
    voteBeats = 0.0f;
}

void BeatTracker::tap (double timeSeconds) noexcept
{
    const double dt = lastTapSec >= 0.0 ? timeSeconds - lastTapSec : 1.0e9;
    if (lastTapSec >= 0.0 && dt < 0.240)
    {
        lastTapSec = timeSeconds;
        return;
    }

    // A gap this long ends the group: the next tap starts a new count, and it
    // is the one that gets to say where the bar is.
    const bool groupIdle = lastTapSec < 0.0 || dt > 2.0;
    if (groupIdle)
    {
        tapIoiWrite = 0;
        tapIoiFilled = 0;
    }

    if (dt >= 0.090 && dt <= 2.00)
    {
        tapIoi[tapIoiWrite] = static_cast<float> (dt);
        tapIoiWrite = (tapIoiWrite + 1) % 8;
        tapIoiFilled = std::min (8, tapIoiFilled + 1);
    }

    const bool startsGroup = groupIdle || tapIoiFilled == 0;
    lastTapSec = timeSeconds;

    // The first tap of a group is the one.
    //
    // A single tap, on its own, does not say anything about the tempo - three
    // intervals are needed for that - but it says exactly where the bar starts,
    // and that is the thing the analysis cannot work out for itself. So the
    // first tap of a group declares the downbeat whether or not a tempo is
    // already held: tap one-two-three-four and the one was the first of them.
    if (startsGroup)
    {
        follower.snapBeat (0, 0.0f);
        holdBarDecision();
        barDeclaredSamples = static_cast<int> (sampleRate * kBarDeclaredFlashSeconds);
        // Deliberately not tapHold/tapEstablished: those hand the tempo to the
        // tapper, and this tap may not have been about the tempo.
    }

    if (tapIoiFilled < 3)
        return;

    float tapped = 0.0f;
    {
        float sorted[8];
        std::copy (tapIoi, tapIoi + tapIoiFilled, sorted);
        const int mid = tapIoiFilled / 2;
        std::nth_element (sorted, sorted + mid, sorted + tapIoiFilled);
        const float median = sorted[mid];
        float sum = 0.0f;
        int nKeep = 0;
        for (int i = 0; i < tapIoiFilled; ++i)
        {
            if (std::fabs (sorted[i] - median) <= median * 0.18f)
            {
                sum += sorted[i];
                ++nKeep;
            }
        }
        const float ioi = nKeep > 0 ? sum / static_cast<float> (nKeep) : median;
        if (ioi > 1.0e-4f)
            tapped = 60.0f / ioi;
    }

    if (tapped < 50.0f || tapped > 200.0f)
        return;

    const bool fourthTap = tapIoiFilled == 3;
    float candidate = tapped;

    if (fourthTap)
    {
        follower.forceTempo (candidate);
        follower.setTargetTempo (candidate, 0.95f);
        heldBpm = candidate;
        // Four taps counted in: this one is beat four, so the next is the one.
        follower.snapBeat (3);
        holdBarDecision();
        barDeclaredSamples = static_cast<int> (sampleRate * kBarDeclaredFlashSeconds);
        if (armed && ! hadPlayed)
        {
            waitForQuantize = true;
            waitForSongBeat = false;
        }
    }
    else
    {
        // Keep tapping: the tempo is what the last few intervals say.
        //
        // Used to accept a follow-up tap only inside 8% of the count-in, so
        // accelerating (120 → 140 is 17%) did nothing until a 2 s pause reset
        // the group. A percussionist who is still tapping is conducting; the
        // new rate is the one that counts. Mean of the last three intervals
        // so one rushed tap does not yank the grid, but two or three at the
        // new speed take it.
        float recent = 0.0f;
        {
            const int n = std::min (3, tapIoiFilled);
            float sum = 0.0f;
            for (int k = 0; k < n; ++k)
            {
                const int idx = (tapIoiWrite - 1 - k + 8) % 8;
                sum += tapIoi[idx];
            }
            const float ioi = sum / static_cast<float> (n);
            if (ioi > 1.0e-4f)
                recent = 60.0f / ioi;
        }
        if (recent < 50.0f || recent > 200.0f)
            return;

        candidate = recent;
        const float rel = heldBpm > 50.0f
                              ? std::fabs (candidate - heldBpm) / heldBpm
                              : 1.0f;
        if (rel > 0.06f)
        {
            heldBpm = candidate;
            follower.forceTempo (candidate);
        }
        else
        {
            heldBpm += (candidate - heldBpm) * 0.55f;
            follower.setTargetTempo (heldBpm, 0.95f);
        }
        follower.snapPhase (0.0f);
    }

    tapEstablished = true;
    clearBassHint();
    resetHarmonicListening();
    // Somebody tapped, so somebody is playing. That does not stop being true
    // when they switch back to SEGUI and the tap stops owning the tempo.
    sawInputStart = true;
    currentState = TrackingState::following;
    gridMuteSamples = static_cast<int> (sampleRate * 0.35);
    tapHold = true;
    tapHoldSamples = 0;
    tapAligned = true;
    if (armed && (! fourthTap || hadPlayed))
        waitForQuantize = false;
}

void BeatTracker::updateState (float confidence, bool hadBeat, bool loudEnough, bool periodic, int numSamples) noexcept
{
    const int sr = static_cast<int> (sampleRate);
    if (currentState != TrackingState::listening)
    {
        entryWaitSamples = 0;
        entryConfHeldSamples = 0;
        entryConfWaitSamples = 0;
    }
    else if (confidence >= kEntryConfSettled)
        entryConfHeldSamples += std::max (0, numSamples);
    else
        entryConfHeldSamples = 0;

    switch (currentState)
    {
        case TrackingState::idle:
            currentState = TrackingState::listening;
            listeningSamples = 0;
            break;

        case TrackingState::listening:
        {
            const bool combOrWaited = entryTempoAgrees
                || entryWaitSamples > static_cast<int> (sampleRate * kEntryCombWaitSec);
            const bool entryReady = periodic && combOrWaited && (loudEnough || inputPeakEnv > 0.0008f) && confidence > 0.22f
                && listeningSamples > static_cast<int> (sampleRate * 0.70)
                && heldBpm > 50.0f && beatCount >= 2
                && samplesSinceBeat < static_cast<int> (sampleRate * 1.6);
            // And the confidence has to have settled, not just touched the line:
            // kEntryConfSettled held for kEntryConfHoldSec, or kEntryConfWaitSec
            // spent ready for everything else. See kEntryConfSettled.
            const bool confSettled = entryConfExempt
                || entryConfHeldSamples >= static_cast<int> (sampleRate * kEntryConfHoldSec)
                || entryConfWaitSamples >= static_cast<int> (sampleRate * kEntryConfWaitSec);
            if (entryReady && ! confSettled)
                entryConfWaitSamples += std::max (0, numSamples);
            // And not on half the pulse: the first entry of a song waits while
            // the half-beats stand as high as the beats (holdEntryForLevel).
            const bool levelHeld = entryReady && confSettled && holdEntryForLevel (numSamples);
            if (entryReady && confSettled && ! levelHeld)
            {
                // Decoder lock plus the confidence and level gates above are
                // the entry proof; do not add the old 160 ms LOCKING delay.
                // Background listening keeps LOCKING's empty-room window.
                const bool liveStart = armed && (sawInputStart || heardMusic || startImmediately);
                currentState = liveStart ? TrackingState::following
                                         : TrackingState::locking;
                lockHoldSamples = 0;
                entryWaitSamples = 0;
            }
            else if (! levelHeld && periodic && ! entryTempoAgrees && confidence > 0.22f
                     && heldBpm > 50.0f && beatCount >= 2)
            {
                entryWaitSamples += std::max (0, numSamples);
            }
            break;
        }

        case TrackingState::locking:
            if (! loudEnough && ! armed)
            {
                currentState = TrackingState::listening;
                lockHoldSamples = 0;
            }
            else if (periodic && confidence > 0.28f
                     && (entryTempoAgrees || lockHoldSamples > static_cast<int> (sampleRate * kEntryCombWaitSec))
                     && lockHoldSamples > static_cast<int> (sampleRate * (lockedOnce ? 0.10f : 0.16f)))
            {
                currentState = TrackingState::following;
            }
            else if (confidence < 0.18f && lockHoldSamples > static_cast<int> (sampleRate * 1.2))
            {
                currentState = TrackingState::listening;
            }
            break;

        case TrackingState::following:
            if (tapEstablished || ! tempoFollow)
            {
                lowHoldSamples = 0;
                break;
            }
            if (! tapHold && confidence < 0.22f)
            {
                // Four seconds of audio, not 200 callbacks of arbitrary size.
                lowHoldSamples += std::max (0, numSamples);
                if (lowHoldSamples > sr * 4)
                    currentState = TrackingState::lowConfidence;
            }
            else
            {
                lowHoldSamples = 0;
            }
            break;

        case TrackingState::lowConfidence:
            if (confidence > 0.40f)
            {
                currentState = TrackingState::following;
                lowHoldSamples = 0;
            }
            else if (samplesSinceBeat > sr * 8)
            {
                currentState = TrackingState::recovering;
            }
            break;

        case TrackingState::recovering:
            if (confidence > 0.50f && hadBeat)
                currentState = TrackingState::following;
            break;

        case TrackingState::stopped:
            currentState = TrackingState::listening;
            break;
    }
}

void BeatTracker::holdBarDecision() noexcept
{
    // The evidence that produced the current bar is exactly the evidence that
    // has just been overruled, so it is cleared - and the count becomes the
    // listener's until they hand it back. It used to be held for thirty
    // seconds instead, which is long enough to look like it worked and short
    // enough that the bar the listener placed by hand was moved again before
    // the song was over. On material where the vote is no better than a coin
    // that is the worst of both: the correction appears to take, and then goes.
    std::fill (downbeatVotes, downbeatVotes + 4, 0.0f);
    downbeatVotes[0] = kLockedBarVotes;
    voteBeats = kLockedBarVotes;
    barLocked = true;
    barTrustEstablished = true;
}

void BeatTracker::setTempoOctave (int octaves) noexcept
{
    const int next = octaves < -1 ? -1 : (octaves > 1 ? 1 : octaves);
    // The engine republishes the current choice every block. Clearing on
    // that would throw the attacks away before five of them exist.
    if (next != userOctave)
        clearBassHint();
    userOctave = next;
    if (! octaveAuto)
        neural.setUserOctave (userOctave, true);
}

void BeatTracker::setTempoOctaveAuto (bool on) noexcept
{
    if (on == octaveAuto)
        return;

    octaveAuto = on;
    // Switching AUTO on starts from the level the listener had chosen rather
    // than from the analysis's own reading: what they picked is the best
    // evidence there is about the pulse they want, and jumping levels the
    // instant the button is released would change the part under their hands.
    autoOctave = userOctave;
    autoWant = userOctave;
    autoHoldSamples = 0;
    clearBassHint();
    neural.setUserOctave (octaveAuto ? autoOctave : userOctave, ! octaveAuto);
}

void BeatTracker::requestBassLevel (int want, float nnBpm, float shifted) noexcept
{
    bassPreviousOctave = autoOctave;
    autoOctave = want;
    autoWant = want;
    autoHoldSamples = 0;
    bassLevelHold = true;
    bassLevelAcked = false;
    bassFromBpm = nnBpm;
    bassExpectBpm = shifted;
    bassAckSeq = neural.publicationSequence();
    bassAckSamples = 0;
    neural.setUserOctave (autoOctave);
}

bool BeatTracker::holdEntryForLevel (int numSamples) noexcept
{
    // Only the first entry of a song, only when AUTO owns the level, and not
    // for a tempo somebody gave the app (the entry exemptions above).
    if (hadPlayed || ! octaveAuto || ! tempoFollow || entryConfExempt)
        return false;
    // setUserOctave runs on the worker. This only gates the step into
    // FOLLOWING. Quantize after that is guarded on canPlay, and the wait
    // itself is counted in process, including blocks with no hypothesis.
    if (bassLevelHold && ! bassLevelAcked)
        return true;
    // A confirmed halve. The half-beat contrast of that grid is high
    // precisely because the network counted the bass notes as beats.
    if (bassLevelHold && bassLevelAcked && autoOctave < 0)
        return false;
    const bool canDouble = autoOctave < 1 && heldBpm * 2.0f <= kOctaveTooFast;
    // Waiting only helps when the answer can still change: a level AUTO may
    // not double, unless it has just doubled and the new reading is due.
    // THE MESSAGE: an intro at 84.6 held for nothing (169 is past the bound),
    // the entry slid onto a 4:3 jump of the band's 126 and played at 63.
    if (! canDouble && ! halfLevel.doubled)
        return false;
    const auto verdict = halfLevel.update (std::max (0, numSamples) / sampleRate, heldBpm, canDouble);
    if (verdict == HalfLevelCheck::Verdict::doubleLevel)
    {
        ++autoOctave;
        autoWant = autoOctave;
        autoHoldSamples = 0;
        neural.setUserOctave (autoOctave);
    }
    return verdict != HalfLevelCheck::Verdict::enter;
}

void BeatTracker::updateAutoOctave (float bpm, bool periodic, int numSamples,
                                    bool metricalHintValid, int metricalHint) noexcept
{
    if (! periodic || bpm < 40.0f)
    {
        autoHoldSamples = 0;
        return;
    }

    // Never under a part that is playing. Halving or doubling the level
    // mid-performance is not a tempo correction to a percussionist: it is the
    // grid they are playing against moving, and everything after it - the
    // density of the part, where the bar falls, what the display says - is
    // wrong at once. Measured on a band drifting through the upper bound: a
    // take at 168 BPM climbs to 168.20 at 23 s and the level halves to 84 at
    // 26 s, mid-song, and never comes back, because returning would need the
    // reading to fall under kOctaveTooSlow.
    //
    // So the level is chosen while nothing is sounding - before the part comes
    // in, at a stand-down, after STOP - and held for as long as it plays. A new
    // input is not covered by this and must not be: setInputEpoch clears the
    // level so a new song earns its own. And if the held level is the wrong
    // one, ÷2/×2 is the way out, which is the case those controls exist for
    // (TODO items 1 and 15; docs/HANDOFF_OCTAVE_50BPM.md).
    if (sounding)
    {
        autoWant = autoOctave;
        autoHoldSamples = 0;
        return;
    }

    // A bass decision is the level for this entry. The fast/slow bounds must
    // not take it back: after a double, 84 becomes 168 and the bound would
    // halve it again on the next blocks.
    if (bassLevelHold)
        return;

    // The reading already carries whatever shift is in force, so a level too
    // fast is answered by going one below the shift now applied, not one below
    // zero.
    int want = autoOctave;
    if (metricalHintValid)
        want = std::clamp (metricalHint, -1, 1);
    else if (bpm > kOctaveTooFast && want > -1)
        --want;
    else if (bpm < kOctaveTooSlow && want < 1)
        ++want;

    if (want != autoWant)
    {
        autoWant = want;
        autoHoldSamples = 0;
        return;
    }
    if (want == autoOctave)
    {
        autoHoldSamples = 0;
        return;
    }

    autoHoldSamples += numSamples;
    if (autoHoldSamples > static_cast<int> (sampleRate * kAutoOctaveHoldSeconds))
    {
        autoOctave = want;
        autoHoldSamples = 0;
        neural.setUserOctave (autoOctave);
    }
}

bool BeatTracker::holdSoundingLevel (float bpm, uint32_t gridSerial) noexcept
{
    // A part that is playing keeps its level, whoever argues otherwise.
    // updateAutoOctave already refuses to move AUTO under a sounding part, but
    // the analysis can move by itself: an arrangement entrance drops the grid
    // and the next acquisition may pick the other octave. THE REASON, about
    // 85 BPM: rhythm entrance at 167.7 s, the new lattice acquired at 170.45,
    // the clock took it in one block and the decoder then held 170 for the
    // rest of the song (docs/TODO.md item 57). An exact double or half of the
    // tempo being played is answered by shifting the level back. Only ÷2/×2,
    // a new file or a seek change the octave while the part plays. Returns
    // true when this hypothesis is such an octave: the clock must not take it,
    // not even for the half second before the worker applies the shift.
    // AUTO only. ÷2/×2 switch to a manual level, and that press is exactly an
    // octave jump under a sounding part: holding it back undid the press, and
    // the next block re-applied cfg.tempoOctave, so the two fought and the
    // tempo did not change (listener report, 2026-09-29). A manual level is
    // the listener's; this rule does not touch it.
    if (! octaveAuto || ! sounding || ! tempoFollow || tapEstablished
        || bpm < 40.0f || heldBpm < 40.0f)
        return false;

    constexpr float kOctaveMatch = 0.10f;   // log2, about 7%
    const float r = std::log2 (bpm / heldBpm);
    int jump = std::fabs (r - 1.0f) < kOctaveMatch ? 1
             : (std::fabs (r + 1.0f) < kOctaveMatch ? -1 : 0);
    // The analysis can also jump by itself from one wrong lattice to another
    // after the part came in on a provisional reading: LET ME LOVE YOU 165
    // (5:3 of 99) -> 190, FEEL at 48 kHz 158 (3:2 of 104) -> 205, UNA
    // CANZONE PER TE 114 -> 180. The part changes tempo at that moment
    // anyway, so AUTO places the new reading with the same range rule it uses
    // before the part enters, instead of leaving it on the double for the
    // rest of the song. Not an extra octave change on a steady song: only
    // where the analysis itself moved by more than ~11%. docs/TODO.md item 57.
    constexpr float kAnalysisJump = 0.15f;  // log2, about 11%
    if (jump == 0 && std::fabs (r) > kAnalysisJump)
        jump = bpm > kOctaveTooFast ? 1 : (bpm < kOctaveTooSlow ? -1 : 0);
    if (jump == 0)
        return false;
    if (levelHoldPending && gridSerial == levelHoldSerial)
        return true;
    levelHoldPending = false;
    int& level = autoOctave;
    const int next = level - jump;
    if (next < -1 || next > 1)
        return true;

    level = next;
    autoWant = autoOctave;
    autoHoldSamples = 0;
    neural.setUserOctave (level);
    levelHoldSerial = gridSerial;
    levelHoldPending = true;
    return true;
}

void BeatTracker::nudgeBar (int beats) noexcept
{
    follower.rotateBarIndex (beats);
    holdBarDecision();
}

void BeatTracker::setBeatsPerBar (int n) noexcept
{
    n = n == 3 ? 3 : 4;
    if (n == follower.getBeatsPerBar())
        return;
    follower.setBeatsPerBar (n);
    std::fill (downbeatVotes, downbeatVotes + 4, 0.0f);
    voteBeats = 0.0f;
    std::fill (harmonyVotes, harmonyVotes + 4, 0.0f);
    harmonyVoteCount = 0.0f;
    halfBarStreak = 0;
    if (! barLocked)
        barTrustEstablished = false;
}

void BeatTracker::declareBarHere() noexcept
{
    // The press names the one. Writing phase to 0, the way TAP's first
    // tap does, shortens or stretches the beat under a part that is
    // already playing: half a beat of that is a quarter-note hole or a
    // doubled stroke, and it is heard as the tempo jumping. The one is
    // the nearest beat already on the clock. phase in (0.5, 1) belongs
    // to the beat about to land, so that beat — not the one just
    // played — is beat zero. Nothing here touches tempo, trim, or the
    // phase servo. tapHold still blocks setGridPhase for 0.70 s so the
    // worker's publish of the same lattice cannot be read as a new
    // grid. Automatic hats never take this path.
    //
    // The exception is a press in the middle of the beat: the listener hears
    // the part on the levare and is pressing on the one, half a beat from
    // any beat the clock has. Then the half moves, here and in the decoder.
    // The clock glides there over one beat (half or one and a half speed:
    // no sixteenth skipped or doubled) - the count rule below still names
    // the right beat, since retarding by p keeps the current beat and
    // advancing by 1-p reaches the next one. A press 0.30 beat late on a
    // right grid (150 ms at 120 BPM, 105 at 170) flips it wrongly; that is
    // undone by pressing again on the one, which then lands mid-beat again. The hold covers the
    // glide so the servo does not chase the old grid meanwhile.
    const float p = follower.beatPhase();
    const bool levare = p >= kLevarePressFrom && p < kLevarePressTo;
    const int bar = follower.beatInBarIndex();
    if (p <= 0.5f)
        follower.rotateBarIndex (-bar);
    else
        follower.rotateBarIndex (follower.getBeatsPerBar() - 1 - bar);
    if (levare)
        follower.glidePhase (wrapCentered (-p), 1.0f);
    holdBarDecision();
    barDeclaredSamples = static_cast<int> (sampleRate * kBarDeclaredFlashSeconds);
    tapHold = true;
    const double beatSec = 60.0 / std::max (40.0, static_cast<double> (follower.currentTempo()));
    tapHoldSamples = levare ? std::min (0, static_cast<int> (sampleRate * (0.70 - 1.25 * beatSec))) : 0;
    neural.declarePulseHere (levare);
}

void BeatTracker::notifyBarReentry (bool fromPause) noexcept
{
    // The listener has placed the one. A cut does not overrule that.
    if (barLocked)
        return;

    // A pause does not renumber the bar: the clock kept counting. The
    // cheap window used to take whichever quarter won the next eight
    // beats, and on a real mix that winner is as often the three or the
    // levare as the one. A seek still may land anywhere.
    barReentryHalfOnly = fromPause && barTrustEstablished;

    // Pre-cut votes cannot describe the first new accents after a cut.
    // Clear their histogram, but preserve an already trusted count across an
    // ordinary pause. Clearing that latch used to reopen quarter rotations
    // as soon as the short reentry window expired, even though nothing had
    // established that the one had changed. A seek starts a new count.
    std::fill (downbeatVotes, downbeatVotes + 4, 0.0f);
    voteBeats = 0.0f;
    if (! fromPause)
        barTrustEstablished = false;
    std::fill (harmonyVotes, harmonyVotes + 4, 0.0f);
    harmonyVoteCount = 0.0f;
    downbeatHoldSamples = 0;
    // Hyps published for audio from before the cut would refill the
    // histogram we just cleared, and a seek has no silence for them to
    // drain through.
    neural.invalidatePublicationsBeforeNow();

    const float bpm = std::max (50.0f, heldBpm > 40.0f ? heldBpm : 120.0f);
    const double barSec = static_cast<double> (follower.getBeatsPerBar()) * 60.0 / static_cast<double> (bpm);
    barReentrySamples = static_cast<int> (sampleRate * barSec * kBarReentryBars);
}

bool BeatTracker::barIsTrustedNow() noexcept
{
    if (barLocked)
        return true;
    if (barReentrySamples > 0)
        return false;

    const int nb = follower.getBeatsPerBar();
    float total = 0.0f;
    for (int i = 0; i < nb; ++i)
        total += downbeatVotes[i];
    if (total <= 1.0e-6f || voteBeats < kBeatsToTrustReentry)
        return barTrustEstablished;

    int best = 0;
    float bestVotes = 0.0f, runnerUp = 0.0f;
    for (int i = 0; i < nb; ++i)
    {
        const float s = downbeatVotes[i] / total;
        if (s > bestVotes)
        {
            runnerUp = bestVotes;
            bestVotes = s;
            best = i;
        }
        else if (s > runnerUp)
        {
            runnerUp = s;
        }
    }
    // A trusted count is a property of the current song, not a continuously
    // sampled confidence meter. The old return value went false whenever a
    // passing fill made another quarter narrowly win the decayed vote, even
    // though alignBarFromVotes correctly kept the bar in place. On the real
    // file probe this silenced the clap for 72 of 179 sampled seconds while
    // the clock stayed near 123 BPM. Keep playing that established count;
    // only an explicit new source/seek/STOP asks it to earn the one again.
    if (best == 0 && bestVotes >= runnerUp + kBarWinMargin)
        barTrustEstablished = true;
    return barTrustEstablished;
}

void BeatTracker::recordDownbeatVote (int at, float strength, int elapsedBeats) noexcept
{
    if (elapsedBeats <= 0)
        return;
    // A skipped publication carries no downbeat opinion, but time still passed.
    const float decay = elapsedBeats == 1 ? kVoteDecay
                        : std::pow (kVoteDecay, static_cast<float> (elapsedBeats));
    for (float& v : downbeatVotes)
        v *= decay;
    voteBeats = voteBeats * decay + 1.0f;
    downbeatVotes[at] += std::clamp (strength, 0.0f, 1.0f);
    if (elapsedBeats != 1)
        halfBarStreak = 0;
}

void BeatTracker::alignBarFromVotes (bool comingIn) noexcept
{
    // The listener has placed the one. Nothing here moves it - not a plurality,
    // not a certainty, not a new song. The histogram carries on being built, so
    // that the moment the lock comes off the answer is already there rather
    // than three bars away.
    if (barLocked)
        return;
    halfCandidateThisBeat = false;
    struct StreakReset
    {
        BeatTracker& t;
        ~StreakReset() { if (! t.halfCandidateThisBeat) t.halfBarStreak = 0; }
    } streakReset { *this };

    // Two sources, asked in order, and the order is the whole design.
    //
    // The network answers first wherever it has a clear opinion: it is being
    // asked the question directly, and where it can answer it is the better
    // source. The harmony is asked only when the network could not - always on
    // material with no drums in it, where there is nothing for it to vote on.
    //
    // Neither is folded into the other. They are different quantities of
    // different quality, and adding them would hide which one answered - the
    // debug panel says `BATTUTA DALL'ARMONIA` when it was the second.
    //
    // The iPad microphone too. Its network vote used to be shut out here and
    // in `corroborated` below - measured at chance through the speaker path,
    // with the network of the time - which left the harmony, held to a near-
    // unanimous bar, as the only automatic source: the one was right 19.5% of
    // the --speaker bench, below a guess. With the fine-tuned network (phase 2)
    // and the vote back: 72.7% (title halves 19 -> 73 and 29 -> 82), and
    // through the probe room (--room: nothing under 260 Hz, reflections)
    // 18.3 -> 35.9% (19 -> 43, 20 -> 38); tempo and phase identical to the
    // decimal. Reported live (2026-10-21): "non riconosce da solo l'1".
    // docs/TODO.md item 134.
    if (tryAlignFrom (downbeatVotes, voteBeats, comingIn, 0.0f))
    {
        barFromHarmony = false;
        return;
    }
    // And the harmony is allowed to *answer*, never to overrule. It is asked
    // second, and it is held to a far higher bar than the network - not because
    // it is worse but because it is the fallback, and a fallback that acts on a
    // plurality is a fallback that moves the count on material it has nothing
    // to say about. Measured on a kit track, where the chroma finds changes
    // that are drums rather than chords, a plurality was enough to have it
    // rotating the bar five times and settling on none; near-unanimity is not.
    // On the material it is for - a band with no drummer - the winner takes
    // every vote, so the stricter line costs nothing there.
    if (harmonicShare > kHarmonicShareToTrust
        && harmonyVoteCount >= kChangesToTrustTheBar
        && tryAlignFrom (harmonyVotes, harmonyVoteCount * static_cast<float> (follower.getBeatsPerBar()), comingIn,
                         kHarmonyExtraMargin))
    {
        barFromHarmony = true;
        return;
    }
}

bool BeatTracker::tryAlignFrom (const float* votes, float beatsOfEvidence,
                                bool comingIn, float extraMargin) noexcept
{
    // Quarters to the bar (METRO). In 3/4 there is no half bar: every move is
    // by a quarter, so on a trusted count every one needs both sources.
    const int nb = follower.getBeatsPerBar();
    float score[4] {};
    float totalVotes = 0.0f;
    for (int i = 0; i < nb; ++i)
        totalVotes += votes[i];

    for (int i = 0; i < nb; ++i)
        score[i] = totalVotes > 1.0e-6f ? votes[i] / totalVotes : 1.0f / static_cast<float> (nb);

    int best = 0;
    float bestVotes = 0.0f, runnerUp = 0.0f;
    for (int i = 0; i < nb; ++i)
    {
        if (score[i] > bestVotes)
        {
            runnerUp = bestVotes;
            bestVotes = score[i];
            best = i;
        }
        else if (score[i] > runnerUp)
        {
            runnerUp = score[i];
        }
    }

    // How much evidence there is, counted in beats rather than in activation:
    // a network that is loud about everything must not look better supported
    // than one that is quiet about everything, and the shares above already
    // carry how loud it was.
    if (beatsOfEvidence < (comingIn
            ? (barReentrySamples > 0 ? kBeatsToTrustReentry : kBeatsToTrustTheBar)
            : kBeatsToMoveTheBar))
        return false;

    // Waiting to come in, a plurality is enough: nothing is playing yet, so a
    // rotation costs nothing and the alternative is entering on the wrong beat.
    // Once the part is playing the bar is audible, and moving it is only worth
    // doing on evidence that is not close - so the leader must also be clear of
    // whoever is second.
    // Scores are normalised now, so a clear win is a margin over the runner-up
    // rather than a share of a total.
    if (bestVotes < runnerUp + kBarWinMargin + extraMargin)
        return false;
    // A clear vote for the current one is an answer too: do not let the
    // harmony fallback overrule the network merely because no rotation is due.
    if (best == 0)
        return ! speakerFollow
               && (comingIn || bestVotes >= runnerUp + kBarWinMarginPlaying + extraMargin);
    // A pause under a bar that was already the one. Half a bar is the
    // 1-vs-3 the hole was built for; one quarter is the battere and the
    // levare trading places. The playing margin is what a clear relocation
    // clears and a split vote does not.
    const bool halfBar = nb == 4 && best == 2;
    if (comingIn && barReentryHalfOnly)
    {
        if (! halfBar)
            return false;
        if (bestVotes < runnerUp + kBarWinMarginPlaying + extraMargin)
            return false;
    }
    if (! comingIn)
    {
        // Stricter once the part is playing, because a bar the listener can
        // hear is being moved under them. It no longer has to be *far*
        // stricter: the histogram is built from every beat rather than from
        // the handful the network was confident enough to call, so the same
        // margin now stands on four times the evidence and stops being a
        // reading of the noise. A bar that is consistently wrong can be
        // corrected with one tap; one that keeps moving cannot.
        if (bestVotes < runnerUp + kBarWinMarginPlaying + extraMargin
            || downbeatHoldSamples > 0)
            return false;
        // Once the one is trusted, neither automatic source may move it by a
        // quarter while the part is playing. The old exception for harmony
        // let a chord change renumber 1 as 2 even though the network was
        // forbidden to make that same move. A half-bar correction still has
        // to clear the playing margin; the listener can place any quarter
        // explicitly with the bar button.
        //
        // Unless the other source names the same quarter, each clearing its
        // own ordinary line: the network with a playing margin over a full
        // count of beats, the harmony with the plain margin over eight chord
        // changes on tonal material. Trust is established on eight beats, and
        // the first eight beats are the least reliable of the song (placing
        // the one from them right after the part came in was right 4 times and
        // wrong 6 on the song bench), so a count trusted on the wrong quarter
        // used to stay there for the whole song: at the end of FEEL, INFINITO
        // and SPLENDIDA GIORNATA both sources agreed the one was a quarter away
        // and nothing could move it. A fill or a pause moves one source, not
        // two independent ones. docs/TODO.md item 61. The converse - a clear
        // harmony vetoing the network's half-bar move - was measured and
        // rejected: mid-song harmony can be clear and wrong (LET ME LOVE YOU
        // 44.1k, 70 -> 152 s off the one).
        bool corroborated = false;
        if (barTrustEstablished && ! halfBar)
        {
            auto winner = [nb] (const float* v, float& margin) noexcept
            {
                float total = 0.0f;
                for (int i = 0; i < nb; ++i)
                    total += v[i];
                int b = 0;
                float first = 0.0f, second = 0.0f;
                for (int i = 0; i < nb; ++i)
                {
                    const float s = total > 1.0e-6f ? v[i] / total : 1.0f / static_cast<float> (nb);
                    if (s > first) { second = first; first = s; b = i; }
                    else if (s > second) second = s;
                }
                margin = first - second;
                return b;
            };
            float margin = 0.0f;
            if (votes == downbeatVotes)
                corroborated = (harmonicShare > kHarmonicShareToTrust
                                && harmonyVoteCount >= kChangesToTrustTheBar
                                && winner (harmonyVotes, margin) == best
                                && margin >= kBarWinMargin)
                               || bestVotes >= runnerUp + kBarNetAloneMargin;
            else
                corroborated = voteBeats >= kBeatsToMoveTheBar
                               && winner (downbeatVotes, margin) == best
                               && margin >= kBarWinMarginPlaying;
        }
        if (barTrustEstablished && ! halfBar && ! corroborated)
            return false;
        // Half a bar must keep winning for kHalfBarPersistBeats in a row. A
        // passage where the 3 sounds like a 1 (a stop, a crash, a chord change
        // or a phrase restarting mid-bar) wins the short vote memory for a few
        // bars and then lets go: on the bench those moves broke a right one
        // 11 (MIXER 15) times against 21 (23) corrections. Two bars of
        // persistence: 6 (5) breaks, 20 (21) corrections, right one within
        // half a point on both halves; four bars stopped the breaks but lost
        // corrections and a point of the one. docs/TODO.md item 121.
        constexpr int kHalfBarPersistBeats = 8;
        if (halfBar)
        {
            halfCandidateThisBeat = true;
            if (++halfBarStreak < kHalfBarPersistBeats)
                return false;
        }
        halfBarStreak = 0;
        downbeatHoldSamples = static_cast<int> (sampleRate * kBarMoveHoldSeconds);
    }

    follower.rotateBarIndex (-best);
    ++barRotations;
    if (best % 2 != 0)
        ++barOddRotations;
    // The same evidence that was strong enough to place the one establishes
    // it, including when harmony answered because the network could not.
    // Otherwise the next chord change could move that newly placed one by
    // another quarter before neural votes ever happened to trust it.
    barTrustEstablished = true;
    // One rotation per return. Leaving the window open would let a second
    // plurality in the same four bars trade the one back.
    if (barReentrySamples > 0)
        barReentrySamples = 0;

    // Rotating renumbers the beats, so the tally rotates with them rather than
    // being thrown away: the evidence is still good, it is just about different
    // indices now. Clearing it instead meant every correction started the
    // argument again from nothing.
    // Both histograms rotate, whichever answered: they are two opinions about
    // the same count, and leaving one un-rotated would have it argue for the
    // position the bar has just been moved off.
    float rotated[4] {};
    for (int i = 0; i < nb; ++i)
        rotated[i] = downbeatVotes[(i + best) % nb];
    for (int i = 0; i < nb; ++i)
        downbeatVotes[i] = rotated[i];
    for (int i = 0; i < nb; ++i)
        rotated[i] = harmonyVotes[(i + best) % nb];
    for (int i = 0; i < nb; ++i)
        harmonyVotes[i] = rotated[i];
    return true;
}

void BeatTracker::notifyKickOnset (int sampleOffset, float strength) noexcept
{
    if (pendingKicks >= kMaxPendingKicks || ! std::isfinite (strength))
        return;
    pendingKickOffset[pendingKicks] = sampleOffset;
    pendingKickStrength[pendingKicks] = std::clamp (strength, 0.0f, 1.0f);
    ++pendingKicks;
}

void BeatTracker::notifyHarmonicChange (int sampleOffset, float strength) noexcept
{
    if (! std::isfinite (strength))
        return;
    // Two things read a chord change, and they ask it different questions. The
    // histogram below asks *which quarter*, and needs the change placed against
    // the clock's own count. This one asks *how long a beat is*, needs nothing
    // but the times, and is fed here rather than from the queue so that a run
    // of changes arriving in one block is not truncated by the queue's depth.
    harmonicTempo.addChange (sampleOffset, std::clamp (strength, 0.0f, 1.0f));

    if (pendingHarmony >= kMaxPendingHarmony)
        return;
    pendingHarmonyOffset[pendingHarmony] = sampleOffset;
    pendingHarmonyStrength[pendingHarmony] = std::clamp (strength, 0.0f, 1.0f);
    ++pendingHarmony;
}

void BeatTracker::setKickChannelState (bool assigned, float quietSeconds) noexcept
{
    if (! assigned && kickAssigned)
    {
        // The channel has been taken away. Everything the kick path decided
        // goes with it, including the verdict on whether it was a kick at all:
        // the next channel assigned has to earn that again from nothing.
        kickTrusted = false;
        kickOnGrid = 0.0f;
        kickSeen = 0.0f;
        pendingKicks = 0;
    }
    kickAssigned = assigned;
    kickQuietSec = std::isfinite (quietSeconds) ? quietSeconds : 0.0f;
}

void BeatTracker::updateKickTrust (float phaseErr) noexcept
{
    // Is this channel actually a kick?
    //
    // Nothing stops somebody routing the app the full mix, or the vocal, on the
    // channel they told it was the kick - and a detector pointed at a full mix
    // fires on everything, which would hand the clock a stream of confident and
    // meaningless beat times. The test is the one thing that separates them
    // without knowing anything about the sound: a kick lands on the beat, and
    // whatever else is on that channel does not.
    //
    // Decayed rather than counted, so a channel that stops being a kick - a
    // desk re-patched between songs - stops being believed inside a phrase
    // rather than on the strength of what it did five minutes ago.
    constexpr float kDecay = 0.94f;
    constexpr float kNearBeat = 0.15f;      // beats
    constexpr float kSeenEnough = 6.0f;     // strikes before an opinion
    constexpr float kTrustAbove = 0.55f;    // and the share that has to land
    constexpr float kDropBelow = 0.40f;     // with hysteresis on the way out

    kickOnGrid *= kDecay;
    kickSeen = kickSeen * kDecay + 1.0f;
    if (std::fabs (phaseErr) < kNearBeat)
        kickOnGrid += 1.0f;

    if (kickSeen < kSeenEnough)
        return;
    const float share = kickOnGrid / kickSeen;
    if (! kickTrusted && share > kTrustAbove)
        kickTrusted = true;
    else if (kickTrusted && share < kDropBelow)
        kickTrusted = false;
}

void BeatTracker::resetHarmonicReserve() noexcept
{
    // The fast reader is left as it is. Dropping the reserve must not move
    // the clock: a rate change is not a new grid.
    if (harmonicReader == 2)
    {
        seenSerials = false;
        harmonicBeatIndex = -1;
        evidence.restart();
        follower.cancelPhaseRecovery();
        harmonicSourceActive = false;
        harmonicReader = 0;
    }
    harmonicReserve.reset();
    harmonicFloor.reset();
    harmonicFloor.setSlowMedian (true);
    reserveListening = false;
}

void BeatTracker::resetHarmonicListening() noexcept
{
    if (harmonicReader != 0)
    {
        seenSerials = false;
        harmonicBeatIndex = -1;
        evidence.restart();
        follower.cancelPhaseRecovery();
    }
    harmonicTempo.reset();
    harmonicReserve.reset();
    harmonicFloor.reset();
    harmonicFloor.setSlowMedian (true);
    harmonicSourceActive = false;
    harmonicReader = 0;
    reserveListening = false;
}

bool BeatTracker::selectHarmonicSource (BeatHypothesis& hyp, bool haveHyp, int numSamples) noexcept
{
    harmonicTempo.process (numSamples);
    if (harmonicReserve.isPrepared())
        harmonicReserve.process (numSamples);
    const bool neuralHasTempo = haveHyp && hyp.valid && hyp.bpm >= 50.0f;
    noNetworkTempoSamples = neuralHasTempo ? 0 : std::min (
        noNetworkTempoSamples + numSamples, static_cast<int> (sampleRate * 30));
    // A cold start has no prior grid to protect from a fill. Once playing,
    // keep the six-second quarantine measured by the existing fill probe.
    const bool eligible = !lockedOnce || noNetworkTempoSamples > sampleRate * kNoNetworkTempoSec;
    // phaseValid needs eight changes or six tightly spaced consecutive bars.
    // Requiring the slow fifteen-second tonal-share meter as well made
    // that evidence unusable on a real bass/lead stem: measured, phase was
    // valid at 17.317 s while the share peaked at 0.313. Tonal share still
    // protects the separate bar-vote path; source acquisition is protected by
    // phase coherence itself and by immediate priority for any neural tempo.
    const bool primary = !neuralHasTempo && eligible && !speakerFollow && tempoFollow
        && !tapEstablished && harmonicTempo.phaseValid();
    // The slow median is a reserve for a direct feed with no drums. It does
    // not vote on the bar, and it stays quiet while the fast estimate or the
    // network already has a tempo.
    const bool reserve = !primary && !neuralHasTempo && eligible && !speakerFollow && tempoFollow
        && !tapEstablished && harmonicReserve.phaseValid();
    const int reader = primary ? 1 : reserve ? 2 : 0;
    // Fast and reserve do not share a beat index or a serial baseline. The
    // first block of a new reader is adopted, not counted as beats crossed,
    // and the clock is not restarted.
    if (reader != harmonicReader)
    {
        seenSerials = false;
        evidence.restart();
        follower.cancelPhaseRecovery();
        harmonicBeatIndex = -1;
    }
    harmonicReader = reader;
    harmonicSourceActive = reader != 0;
    if (reader == 0) return haveHyp;

    HarmonicTempo& source = primary ? harmonicTempo : harmonicReserve;
    const double position = source.beatPosition (numSamples);
    const auto index = static_cast<int64_t> (std::floor (position));
    if (harmonicBeatIndex >= 0 && index > harmonicBeatIndex)
        ++harmonicBeatSerial;
    harmonicBeatIndex = index;
    hyp = {};
    hyp.valid = true;
    hyp.bpm = source.bpm();
    hyp.periodSec = 60.0f / hyp.bpm;
    hyp.beatPhase = static_cast<float> (position - std::floor (position));
    const double barBeats = static_cast<double> (follower.getBeatsPerBar());
    hyp.barPhase = static_cast<float> (position / barBeats - std::floor (position / barBeats));
    hyp.confidence = 0.65f * source.coherence();
    hyp.beatSerial = harmonicBeatSerial;
    // Predicted quarters are not fresh observed attacks: they must not arm
    // rapid recovery or masquerade as neural downbeat votes.
    hyp.analysisSample = neural.samplesFed() - numSamples;
    return true;
}

BeatTracker::Output BeatTracker::process (const float* mono, int numSamples) noexcept
{
    Output out;

    if (currentState == TrackingState::idle || currentState == TrackingState::stopped)
        currentState = TrackingState::listening;

    if (mono != nullptr && numSamples > 0)
        neural.feed (mono, numSamples);

    // Bass attacks are collected from the first sample, before the network
    // has a tempo. Only while AUTO can still choose, and never for a part
    // that is already playing, a manual level, FISSO, a tap or a speaker.
    const bool collectBass = octaveAuto && tempoFollow && ! speakerFollow
                          && ! tapEstablished && ! startImmediately
                          && ! sounding && ! hadPlayed
                          && mono != nullptr && numSamples > 0;
    if (collectBass)
        bassLevel.process (mono, numSamples);

    float blockPeak = 0.0f;
    if (mono != nullptr)
    {
        for (int i = 0; i < numSamples; ++i)
            blockPeak = std::max (blockPeak, std::abs (mono[i]));
    }

    const float tau = static_cast<float> (sampleRate * 0.55);
    const float release = 1.0f - std::exp (-static_cast<float> (numSamples) / std::max (1.0f, tau));
    if (blockPeak > inputPeakEnv)
        inputPeakEnv = blockPeak;
    else
        inputPeakEnv += (blockPeak - inputPeakEnv) * release;
    const bool loudEnough = inputPeakEnv > (speakerFollow ? 0.0010f : 0.0020f);
    // A rest longer than a bass-note gap. The five attacks from the phrase
    // that ended must not still choose the level when the next one starts,
    // and the entry lock must not keep AUTO off across that rest.
    if (! loudEnough)
    {
        const int cap = static_cast<int> (std::min (sampleRate * 2.0,
                                                    static_cast<double> (std::numeric_limits<int>::max() / 4)));
        if (bassQuietSamples < cap)
        {
            const int room = cap - bassQuietSamples;
            bassQuietSamples += numSamples < room ? numSamples : room;
        }
    }
    else
        bassQuietSamples = 0;
    if (bassQuietSamples > static_cast<int> (sampleRate * 1.5)
        && (bassLevelHold || bassLevel.storedOnsets() > 0))
        clearBassHint();
    BeatHypothesis hyp;
    // FISSO listens to nothing (the listener's call, 2026-10-23): no network
    // or harmony hypothesis reaches the clock, so no phase pull, no snap, no
    // bar rotation, no tempo step - it runs free at the typed (or tapped)
    // tempo. The network is still fed, so SEGUI comes back warm. Every phase
    // or bar move below is gated on a hypothesis; the kick and onset paths
    // are gated on tempoFollow already.
    const bool neuralHaveHyp = tempoFollow && neural.tryLoad (hyp);
    const bool modelUnavailable = neural.modelFailed();
    const bool neuralHasTempo = neuralHaveHyp && hyp.valid && hyp.bpm >= 50.0f;
    const bool ownsTempo = (tapEstablished && heldBpm > 50.0f)
                            || (! tempoFollow && heldBpm > 50.0f);
    // Second Goertzel only while the reserve can still be selected. The
    // fixtures never prepare this instance. Leaving the listening state
    // resets it once, not on every later block.
    const bool feedReserve = harmonicFloor.isPrepared() && harmonicReserve.isPrepared()
                             && tempoFollow && ! speakerFollow && ! tapEstablished && ! ownsTempo
                             && ! neuralHasTempo && ! modelUnavailable
                             && mono != nullptr && numSamples > 0;
    if (feedReserve)
    {
        HarmonicChange::Change ev[HarmonicChange::kMaxChanges];
        const int got = harmonicFloor.process (mono, numSamples, ev, HarmonicChange::kMaxChanges);
        for (int i = 0; i < got; ++i)
            harmonicReserve.addChange (ev[i].offset, ev[i].strength);
        reserveListening = true;
    }
    else if (reserveListening)
        resetHarmonicReserve();
    const bool haveHyp = tempoFollow && ! modelUnavailable
                         && selectHarmonicSource (hyp, neuralHaveHyp, numSamples);
    const float nnBpm = (haveHyp && hyp.valid) ? hyp.bpm : 0.0f;
    const float nnConf = haveHyp ? hyp.confidence : 0.0f;
    const bool periodic = haveHyp && hyp.valid && nnBpm >= 50.0f;
    if (bassLevelHold && ! bassLevelAcked)
    {
        // Audio time, not "blocks that happened to carry a hypothesis".
        // A gap with no publication must still spend the wait.
        const int add = std::max (0, numSamples);
        if (bassAckSamples > std::numeric_limits<int>::max() - add)
            bassAckSamples = std::numeric_limits<int>::max();
        else
            bassAckSamples += add;
        if (bassAckSamples > static_cast<int> (sampleRate * kHalfLevelWaitSec))
            clearBassHint();
        else if (haveHyp && hyp.valid && ! harmonicSourceActive
                 && neural.publicationSequence() != bassAckSeq)
        {
            // Harmony is not the worker answering setUserOctave.
            const auto ack = classifyBassAck (nnBpm, bassExpectBpm, bassFromBpm,
                                               hyp.fitCoverage, kHalfLevelSteady);
            if (ack == BassAck::confirmed)
                bassLevelAcked = true;
            else if (ack == BassAck::moved)
                bassLevelHold = false;
        }
    }
    bool bpmJumped = false;
    if (periodic)
    {
        if (bassSteadyBpm > 1.0f
            && std::fabs (std::log2 (nnBpm / bassSteadyBpm)) > kHalfLevelSteady)
            bpmJumped = true;
        bassSteadyBpm = nnBpm;
    }
    // Only while a bass hint can still be applied. Maturing the fit after
    // FOLLOWING makes a grid that opened under the part look old enough
    // the moment collection starts again.
    if (collectBass && periodic)
    {
        // A coverage that is still stepping has not named a level. One
        // second is the smoothing already used so a single reading cannot
        // close a level wait. 76 nopad's fit climbed 0.67, 0.71, 0.75 and
        // then became 76; a halve on the way locked 81.
        // Only a rising coverage restarts the clock. A full fit that later
        // sheds a little is still the same level; 58 nopad drops 1.00 to
        // 0.86 at the moment the halve is due.
        const float coverage = hyp.fitCoverage;
        if (coverage <= 0.0f)
        {
            bassFitSamples = 0;
            bassFitCoverage = 0.0f;
        }
        else if (coverage > bassFitCoverage + 0.02f)
        {
            bassFitSamples = std::max (0, numSamples);
            bassFitCoverage = coverage;
        }
        else if (bassFitSamples < std::numeric_limits<int>::max() / 4)
        {
            bassFitSamples += std::max (0, numSamples);
            bassFitCoverage = coverage;
        }
    }

    // Remember a measured slow pulse before an octave jump. The decoder
    // can discard its fit several callbacks before publishing the new rate.
    if (collectBass && periodic && ! harmonicSourceActive && ! bpmJumped
        && nnBpm * 2.0f <= kOctaveTooFast * 1.10f
        && bassFitSamples > static_cast<int> (sampleRate * kHalfLevelSmoothSec))
        bassLevel.rememberSlowerLevel (nnBpm);

    // How well the analysis is fitting, against how well it has been fitting on
    // this song. Nothing downstream of this touches the tempo - see the note on
    // EvidenceTrust for why that is the whole point - it only decides how long
    // the clock averages the phase before steering on it.
    if (haveHyp && hyp.valid)
        evidence.observe (hyp.fitResidual, hyp.fitCoverage,
                          static_cast<double> (numSamples) / sampleRate,
                          hyp.shortFitResidual);

    // The worker publishes one hypothesis per 20 ms analysis frame into a
    // single slot, while this runs once per audio block. Reading `peak` would
    // count one beat twice on a small buffer and miss it entirely on a large
    // one, so beats arrive as monotonic serials instead.
    int newBeats = 0;
    if (haveHyp)
    {
        if (! seenSerials)
        {
            lastBeatSerial = hyp.beatSerial;
            lastGridSerial = hyp.gridSerial;
            seenSerials = true;
        }
        newBeats = static_cast<int> (hyp.beatSerial - lastBeatSerial);
        lastBeatSerial = hyp.beatSerial;
    }
    const bool hadBeat = newBeats > 0;

    // Everything the analysis reports describes audio that arrived a while ago:
    // a 64 ms window, the FIFO backlog, and whenever the worker last ran. The
    // gap between what has been fed and what the hypothesis covers measures all
    // of it at once. Add the device round trip so what is played now is heard
    // in time rather than merely computed in time.
    const float beatSeconds = hyp.periodSec > 0.01f
                                  ? hyp.periodSec
                                  : 60.0f / std::max (50.0f, heldBpm > 50.0f ? heldBpm : 120.0f);
    float leadBeats = 0.0f;
    if (harmonicSourceActive)
    {
        // Harmonic phase is evaluated at this callback's start. It has no
        // neural FIFO/response delay; only the output/attack lead applies.
        lastLeadMs = reportedLatencyMs;
        leadBeats = reportedLatencyMs * 0.001f / beatSeconds;
    }
    else if (haveHyp && hyp.analysisSample > 0)
    {
        const double pipelineSec = static_cast<double> (neural.samplesFed() - hyp.analysisSample)
                                   / sampleRate;
        // Clamp last: the trim can take a short startup pipeline below zero, and
        // a negative lead would drag the phase target backwards.
        //
        // There is no ceiling short of the FIFO. A 0.60 s ceiling stood here
        // from the first commit with no measurement behind it, and a worker
        // that falls behind - a long set on a warm iPad - is exactly when the
        // backlog passes it: the projection then stops short and the part
        // plays late by the excess, with the confidence still full. Held one
        // second behind (`VPTrack --lag 1`), VITA and INFINITO lost every
        // verified second of phase and their kick/snare strokes outside 25 ms
        // went 5.5 -> 15.7% and 1.4 -> 27.4%. Projecting further is the same
        // arithmetic at the same tempo.
        const float leadSec = std::clamp (static_cast<float> (pipelineSec) - kAnalysisLeadTrimSec
                                              + reportedLatencyMs * 0.001f,
                                          0.0f, kMaxProjectionSec);
        leadBeats = leadSec / beatSeconds;
        lastLeadMs = leadSec * 1000.0f;
    }
    // Where the song's pulse is *now*, rather than where it was when the worker
    // last looked at it.
    float songPhase = wrap01 (hyp.beatPhase + leadBeats);

    // TAP is the same button in both modes and means the same thing in both:
    // the listener knows the tempo better than the analysis does. It used to be
    // honoured only while following the iPad's own speaker - the case the tap
    // flow was designed around - so on a mixer feed four taps set the tempo and
    // the network took it straight back. Measured on a 100 BPM track tapped at
    // 132: held 100% of the time in IPAD, 0% in MIXER.
    const bool tapOwnsTempo = tapEstablished && heldBpm > 50.0f;
    const bool userOwnsTempo = ! tempoFollow && heldBpm > 50.0f;
    const bool tempoOwned = tapOwnsTempo || userOwnsTempo;
    const bool holding = tapHold || tempoOwned
                      || currentState == TrackingState::following
                      || currentState == TrackingState::lowConfidence
                      || currentState == TrackingState::recovering;

    // The clock's lead is applied where it is measured - in `songPhase` above,
    // from the pipeline delay plus the device round trip. The follower used to
    // be handed a latency figure of its own as well, which it stored and never
    // used: two names for one correction, one of them doing nothing.
    follower.setLocked (holding && currentState != TrackingState::listening);

    // And how fast it should adopt the tempo it is handed. Full trust - which
    // is everything the analysis fits as well as it has been fitting this song,
    // an accelerando included - is the glide the clock has always had; a
    // passage whose beats are worse placed than the song's own is averaged
    // instead of followed. A tempo the listener owns is not the analysis's to
    // slow down.
    follower.setTempoTrust (tempoOwned ? 1.0f : evidence.trust());
    // Serial identity belongs to the neural beat, never the audio callback.
    // Reject a backlog older than one beat instead of confirming stale audio.
    const bool stableDirectFeed = haveHyp && hyp.valid && ! speakerFollow
                                  && hyp.transitionState
                                         == TempoTransitionState::stable
                                  && hyp.transitionRefitBeats == 0;
    const bool directLivePhaseFollow = stableDirectFeed
                                       && hyp.regime == TempoRegime::live;
    follower.setDirectLivePhaseFollow (
        directLivePhaseFollow && ! tempoOwned && tempoFollow
        && ! harmonicSourceActive && periodic && ! tapHold);
    // Only a FISSO that has stood on one grid for a while. Right after a seek,
    // a new file or a rebuilt grid the target really is somewhere else and
    // must be taken at once: with the regime alone `VPTests --bar` lost
    // "seek re-aligns the one" two runs in eight on a stale hypothesis.
    const bool fixedNow = stableDirectFeed && hyp.regime == TempoRegime::fixed
                          && sounding && ! needsResync;
    if (fixedNow && hyp.gridSerial == fixedGridSerial)
        fixedGridSamples = std::min (fixedGridSamples + numSamples,
                                     static_cast<int> (sampleRate * 60.0));
    else
    {
        fixedGridSamples = 0;
        fixedGridSerial = haveHyp ? hyp.gridSerial : 0;
    }
    follower.setFixedDirectFeed (
        fixedNow && fixedGridSamples > static_cast<int> (sampleRate * 8.0)
        && ! tempoOwned && tempoFollow && ! harmonicSourceActive && periodic && ! tapHold);
    out.projectedPulse = stablePulse.project (hyp,
        armed && sounding && periodic && ! speakerFollow && ! harmonicSourceActive
        && ! tempoOwned && ! tapHold && ! needsResync && ! waitForQuantize
        && currentState == TrackingState::following && loudEnough
        && ! follower.tempoTransitionActive(),
        follower.beatPhase(), numSamples / sampleRate, songPhase);
    follower.setBeatGapHold (! tempoOwned && haveHyp && hyp.valid && hyp.beatGap);
    if (tempoOwned || ! tempoFollow || ! haveHyp || ! hyp.valid)
        follower.cancelPhaseRecovery();
    else if (!harmonicSourceActive && hadBeat
             && (hyp.confidence > 0.40f || directLivePhaseFollow)
             && hyp.analysisSample > 0
             && neural.samplesFed() - hyp.analysisSample < sampleRate * beatSeconds)
    {
        // A stable file/mixer feed is corrected by the normal monotonic phase
        // servo. Low fit trust alone must not add a second controller: the iPad
        // trace measured one-shot rate lurches of 108.56 -> 101.71 and 107.54
        // -> 120.13 BPM. Re-enable the one-shot only when the tracker itself is
        // recovering from a real loss. Abrupt changes retain their dedicated
        // path and refit quarantine.
        follower.observeRecoveryBeat (
            wrapCentered (follower.beatPhase() - songPhase), hyp.beatSerial,
            ! speakerFollow,
            directLivePhaseFollow,
            ! stableDirectFeed || currentState == TrackingState::recovering);
    }

    // Trim exists to close a standing rate error the tempo source cannot see.
    // Under TAP there is no source at all. On a fixed tempo the decoder has
    // stopped moving, so any residual drift is ours to correct.
    //
    // It used to stop there - `regime == fixed` was a condition here - on the
    // reasoning that while the tempo is genuinely live the decoder is already
    // chasing it and a second controller would only fight the first. That is
    // exactly backwards, and measuring the right quantity is what showed it. A
    // proportional loop cannot be inside a ramp: it corrects by leaning, so it
    // needs a standing error to lean at all, and it settles at whatever lag
    // produces the lean the ramp needs. Measured with `VPAlign` against the
    // notated grid, a band going 100 -> 110 over half a minute left the clock
    // 20 ms behind at the end of it and a band slowing down left it 12 ms
    // ahead - the sign following the direction of the ramp, which is what a
    // steady-state error to a ramp looks like. The trim is the only term that
    // can cancel it, and it was switched off in precisely the regime that has
    // one. Turning it on there: 30.6 -> 22.9 ms mean and the standing lag
    // -20.3 -> -0.7.
    //
    // None of that showed in section 6 of that bench, which measures tempo in
    // percent: 10 BPM in 30 s is 0.33 BPM a second, so a clock a whole second
    // behind still reads inside 0.3%.
    //
    // Two guards make it safe to leave on, and both live in TempoFollower: the
    // trim is scaled by how well the analysis is fitting this song, so a
    // passage without a drummer - which is *late* rather than noisy, and whose
    // lateness is acoustic and not musical - cannot write itself into the rate;
    // and by whether the drift is going anywhere at all, so the jitter of one
    // beat against the next is not integrated as a ramp. Measured cost, over
    // eight songs: the passage 19.4 -> 22.1 ms, a gentle accelerando
    // 18.9 -> 20.0.
    //
    // A line feed has one stable propagation path, so a sustained phase slope
    // is useful evidence that the band is moving. Through the iPad speaker and
    // microphone it is not: room reflections, auto gain and our own returned
    // part move the apparent onset while BeatNet's committed period remains
    // fixed. Integrating that motion made a steady record drift several BPM
    // away from the decoder. Keep phase steering in both modes, but derive a
    // rate correction from it only on MIXER.
    const bool trimTempo = tapOwnsTempo
                           || (! speakerFollow && !harmonicSourceActive && periodic
                               && ! tapHold && tempoFollow);
    follower.setTempoTrimEnabled (trimTempo);
    follower.setDirectTempoDirectionGuard (
        ! tapOwnsTempo && ! tempoOwned && ! speakerFollow
        && ! harmonicSourceActive && periodic && ! tapHold && tempoFollow);
    // This hint must obey the same ownership rules as the trim it accelerates.
    // In particular, analysis may still see a moving band while TAP or manual
    // tempo owns the clock; it is evidence then, not authority.
    const bool cleanTempoMotion = trimTempo && ! tapOwnsTempo && ! tempoOwned
                                  && ! speakerFollow && ! harmonicSourceActive
                                  && periodic && ! tapHold && tempoFollow && haveHyp
                                  && directTempoMotionHint (hyp.regime,
                                                            hyp.fastTempoDeviation,
                                                            hyp.shortFitResidual,
                                                            hyp.fastTempoEvidence,
                                                            hyp.motionFitImprovement,
                                                            hyp.ioiLead);
    follower.setTempoMotionHint (cleanTempoMotion, hyp.ioiLead);

    if (haveHyp && transitionConsumer.consume (hyp, tempoOwned))
    {
        // The independent pulse proof starts a new pulse: later grid
        // nudges and returns from a pause must stay continuous too.
        if (hyp.transitionIntervals >= 7)
            glideRebuiltGrid = true;
        // The jump - tempo set at once, phase spent inside a beat - is for a
        // step the decoder is sure of. On a direct feed a step confirmed on
        // intervals that barely agree is wrong too often to be played as
        // one: on the song bench INFINITO (91, steady) was handed 84.9 at
        // confidence 0.42, FEEL (104.5) 100.9 at 0.54, BLUE SKY 84.3 at 0.42,
        // and each set the clock there and lurched 10-13%. Under the line the
        // new tempo is an ordinary target: the glide takes it in a few tenths
        // and the phase closes on the ordinary lean. Treating every step
        // under 9.5% that way instead failed VPAlign's five protected steps
        // (47-87 ms at the third beat); by confidence they are unchanged
        // (docs/TODO.md item 69).
        if (speakerFollow || hyp.transitionConfidence >= kTransitionJumpConfidence)
            follower.beginTempoTransition (hyp.transitionBpm);
    }

    // An exact octave of the tempo being played is not a tempo for the clock.
    const bool octaveAway = haveHyp && periodic && ! harmonicSourceActive
                            && holdSoundingLevel (nnBpm, hyp.gridSerial);

    // Under a blind START SUBITO the clock is heard before anything is found,
    // so it takes a tempo only once the tracker has left LISTENING - sustained
    // evidence, not one block - and on the same evidence the phase needs
    // (below). On digital silence the decoder still publishes a number, 137.9
    // BPM at 0.02 confidence after 15 s, and the part would wander onto it.
    const bool blindUnsure = startImmediately && armed && ! sounding
                             && (currentState == TrackingState::listening
                                 || ! (periodic && nnConf > 0.28f));
    if (tempoOwned)
        follower.setTargetTempo (heldBpm, 0.95f);
    else if (nnBpm > 50.0f && ! octaveAway && ! blindUnsure)
    {
        // The decoder now guards its own metrical level and decides for itself
        // whether the tempo is fixed or moving, so there is nothing left for a
        // second gate here to protect against. The percentage window this used
        // to apply is what made a real tempo change take twenty seconds to
        // arrive, because the clock refused every estimate that differed from
        // the one it was already wrong about.
        // Keep using the approved payload for the bounded transition window.
        // On its first frame the ordinary fit may still report the old BPM.
        const bool useTransitionPayload =
            follower.tempoTransitionActive()
            && hyp.transitionState == TempoTransitionState::rapid;
        follower.setTargetTempo (useTransitionPayload ? hyp.transitionBpm : nnBpm,
                                 useTransitionPayload ? hyp.transitionConfidence : nnConf);
    }

    // The clock always runs on sixteenths, whatever the part is playing. The
    // loud strokes of a marcha sit on eighths, but the quiet half of it - the
    // heel and toe filling the gaps - is on sixteenths, and that half is what a
    // listener hears as a player rather than as a pattern. What the user's
    // subdivision setting selects is how dense the synthesized shaker and
    // congas are, which is a question for GrooveEngine, not for the clock.
    effectiveSubdivision = userSubdivision == Subdivision::autoDetect
                               ? Subdivision::eighth
                               : userSubdivision;
    follower.setPulsesPerBeat (kClockPulsesPerBeat);

    if (downbeatHoldSamples > 0)
        downbeatHoldSamples -= numSamples;
    if (barReentrySamples > 0)
    {
        barReentrySamples = std::max (0, barReentrySamples - numSamples);
        if (barReentrySamples == 0)
            barReentryHalfOnly = false;
    }
    // The bar has to be alignable *while* waiting to come in - that is the one
    // moment it matters most. It used to be excluded here, so through the whole
    // wait the bar was never corrected and "the first quarter" meant whichever
    // beat the clock happened to start counting on. Measured over eight tracks,
    // the percussion came in on the one twice, and the misses were off by very
    // nearly a whole beat: the clock was on the beat and the bar was rotated.
    //
    // Every beat files an opinion about whether it was the one, and the bar is
    // the quarter those opinions add up on - a histogram over the bar, not a
    // tally of the events that happened to clear a threshold. The gated events
    // are the loud half of the evidence and also the rare half: through an iPad
    // speaker only 63% of beats clear the gate at all and on quieter material
    // far fewer, and a vote taken over a handful of samples shows a wide margin
    // on noise alone. Over every beat, the same margin is a measurement: 0.34
    // where the network really has found the one, 0.014 where it has not.
    if (hadBeat && ! tapHold && !harmonicSourceActive)
    {
        // Which quarter of the bar this beat fell on, in the clock's own count.
        //
        // Not the clock's phase *now*: what the analysis has just reported
        // happened a measured while ago - up to 0.6 s of pipeline and device
        // delay - and `hyp.beatPhase + leadBeats` is exactly how far the song
        // has moved since. Taking that off the clock's position gives the
        // position the clock was at when the beat actually sounded, and the
        // beat belongs to the quarter nearest it. The old test read the phase
        // now and called anything past the half "the next quarter", which files
        // a beat one quarter late whenever the lead runs over half a beat.
        //
        // Unwrapped on purpose, which `songPhase` a few lines up is not: at
        // 100 BPM the delay ceiling is a whole beat, and folded into one beat a
        // lead of 1.2 reads as 0.2 and loses the beat it crossed.
        const float posNow = static_cast<float> (follower.beatInBarIndex())
                             + follower.beatPhase();
        const float sinceBeat = hyp.beatPhase + leadBeats;
        const int nearest = static_cast<int> (std::lround (posNow - sinceBeat));
        const int nb = follower.getBeatsPerBar();
        const int at = ((nearest % nb) + nb) % nb;

        // Weighted by how strongly the network called this beat the one, which
        // for most beats is "not at all" and is worth counting as such. On
        // material where beats one and three carry the same kick - which is
        // most material - the network fires on both, and what separates them is
        // a difference in confidence too small to survive a threshold and quite
        // large enough to survive a phrase of adding up.
        //
        // The whole tally decays as it goes. Without that, the first bars of a
        // track keep their say forever and a section change can never be heard;
        // with it the vote is always about the recent past.
        recordDownbeatVote (at, hyp.beatDownbeat, newBeats);

        // While playing, the bar is corrected from the whole histogram - never
        // from the single beat that just arrived.
        //
        // It used to snap on one downbeat, which is what a listener hears as
        // "one, two, one": the network puts a plurality of its downbeats on the
        // true one and scatters the rest, so every stray one restarted the bar
        // in the middle of it. Worse, it snapped the *phase* to do it, which
        // threw away the clock's whole loop state - its phase error, its
        // measured trim - for a correction that only ever concerned the count.
        // Rotating the index moves no phase and drops no pulse.
        // Through the iPad's own speaker the network's downbeat vote is near
        // chance, so the bar is normally left alone there. The harmony is a
        // different source and the speaker does not take it away - a tablet
        // speaker has no low end, but chords are not low end - so when the
        // harmony is answering, the bar can be placed in either mode.
        if (! waitForQuantize)
            alignBarFromVotes (barReentrySamples > 0);
    }

    if (hadBeat)
    {
        samplesSinceBeat = 0;
        quietSamples = 0;
        beatCount += newBeats;
        if (!harmonicSourceActive && ! tapHold && tempoFollow && hyp.confidence > 0.25f)
        {
            // observeOnsetPhase wants the clock's own phase at the instant the
            // song's beat happened, which is what makes its error term mean
            // "the clock is early/late". Feeding it the analysis phase instead
            // reported a near-zero error on every beat, so the loop was being
            // told it was already in sync no matter where it actually was.
            follower.observeOnsetPhase (wrap01 (follower.beatPhase() - songPhase),
                                        hyp.confidence, 1);
        }
    }
    else
    {
        samplesSinceBeat += numSamples;
        quietSamples += numSamples;
    }

    // ---------------------------------------------------------------- kick
    //
    // Strikes on a channel that carries one drum, timed on the audio. Two
    // separate things come out of it, and neither replaces what the neural path
    // is doing - see notifyKickOnset and Tracking/KickOnsetDetector.h.
    {
        const float bpmNow = std::max (50.0f, heldBpm > 50.0f ? heldBpm : 120.0f);
        const double barSec = 4.0 * 60.0 / static_cast<double> (bpmNow);

        for (int k = 0; k < pendingKicks; ++k)
        {
            // Where the song's pulse is *now* if a beat physically arrived at
            // the input `numSamples - offset` samples ago. This is the same
            // projection the neural path makes a few lines above, with the same
            // output-side term and without the network's own response trim,
            // which is a property of the network and not of a drum.
            const float kickLeadSec = static_cast<float> (numSamples - pendingKickOffset[k])
                                          / static_cast<float> (sampleRate)
                                      + reportedLatencyMs * 0.001f;
            const float kickPhase = wrap01 (kickLeadSec / beatSeconds);
            const float err = wrapCentered (follower.beatPhase() - kickPhase);

            ++kickOnsetCount;
            updateKickTrust (err);

            // A strike is worth more than a frame-quantised beat, so it is
            // handed over at a strength the neural path never reaches - but
            // only once the channel has shown it really is a kick, and never
            // while somebody is tapping or holding the tempo by hand.
            if (kickTrusted && ! tapHold && tempoFollow && ! tempoOwned)
                follower.observeOnsetPhase (wrap01 (follower.beatPhase() - kickPhase),
                                            std::max (0.75f, pendingKickStrength[k]), 1);
        }
        pendingKicks = 0;

        // ----------------------------------------------------------- harmony
        //
        // Where the chords moved, filed against the quarter they moved on. Same
        // unwrapped arithmetic as the kick and the network, and for the same
        // reason: the change is already this old by the time the clock is asked
        // where it is, and folded into one beat a lead over a beat long files
        // it against the wrong quarter.
        for (int h = 0; h < pendingHarmony; ++h)
        {
            const float leadSec = static_cast<float> (numSamples - pendingHarmonyOffset[h])
                                      / static_cast<float> (sampleRate)
                                  + reportedLatencyMs * 0.001f;
            const float posNow = static_cast<float> (follower.beatInBarIndex())
                                 + follower.beatPhase();
            const int nearest = static_cast<int> (std::lround (posNow - leadSec / beatSeconds));
            const int nb = follower.getBeatsPerBar();
            const int at = ((nearest % nb) + nb) % nb;
            for (float& v : harmonyVotes)
                v *= kHarmonyVoteDecay;
            harmonyVoteCount = harmonyVoteCount * kHarmonyVoteDecay + 1.0f;
            harmonyVotes[at] += pendingHarmonyStrength[h];
            ++harmonicChangeCount;
        }
        pendingHarmony = 0;

        // And the passage with the drummer out, which on this channel is not an
        // inference. Long enough not to fire on the ordinary gap between two
        // kicks: a pattern with a kick only on the one leaves a whole bar of
        // silence, so the line is a bar and a quarter. The mix still has to be
        // loud, or this is the song ending rather than the kit dropping out.
        const bool quietLongEnough = kickQuietSec
                                     > static_cast<float> (std::max (1.2, barSec * 1.25));
        evidence.setDrumsOut (kickAssigned && kickTrusted && quietLongEnough && loudEnough);
    }

    if (needsResync && armed && waitForQuantize && ! tapEstablished
        && tempoFollow && periodic
        && (! resyncGridArmed || hyp.gridSerial != resyncGridSerial))
    {
        resyncGridArmed = false;
        follower.setTargetTempo (nnBpm, std::max (nnConf, 0.75f));
        heldBpm = nnBpm;
        // A fresh grid must still clear the source's pending pulse-level check.
        // A replacement grid can be valid before it has measured any intervals.
        // Let normal entry evaluate it instead of latching a provisional octave.
        const bool unmeasured = ! speakerFollow && octaveAuto && ! startImmediately && ! tempoOwned
                                && ! harmonicSourceActive && hyp.fitCoverage <= 0.0f;
        if (! newFileEntryPending || (! unmeasured && ! holdEntryForLevel (0)))
        {
            currentState = TrackingState::following;
            lockedOnce = true;
        }
        waitForSongBeat = true;
        needsResync = false;
    }

    // Five bass attacks are enough. Applying on that block, rather than after
    // the 2.5 s range hold, is what fits before an entry that would otherwise
    // lock the doubled grid (72 nopad: the fifth attack is near 6.7 s and the
    // part enters near 9 s).
    if (collectBass && periodic && ! harmonicSourceActive && ! bassLevelHold)
    {
        int dir = bassLevel.suggest (nnBpm);
        double spacing = 0.0, age = 0.0;
        if (dir == 0 && nnBpm >= 2.0f * kOctaveTooSlow
            && bassLevel.alternatingPairs (nnBpm, spacing, age)
            && harmonicTempo.supportsBassPairs (spacing, age))
            dir = -1;
        const float shifted = dir < 0 ? nnBpm * 0.5f : nnBpm * 2.0f;
        const int want = std::clamp (autoOctave + dir, -1, 1);
        // Same floor as the range rule. The ceiling is that bound plus the
        // fraction by which a half-reading of a tempo sitting on it comes
        // out high (84.3 -> 168.7). 215 is not the bound.
        // A halve of a tempo the worker has not measured is a number still
        // in transit: 76 nopad sat on 163 with an empty fit, the halve
        // locked 81, and the real 76 arrived late and out of phase.
        // A step of nnBpm, or a transition already open, is the same refusal.
        const bool halveUnmeasured = dir < 0
            && bassFitSamples <= static_cast<int> (sampleRate * kHalfLevelSmoothSec);
        const bool octaveMoving = bpmJumped
            || hyp.transitionState != TempoTransitionState::stable;
        if (dir != 0 && want != autoOctave && ! halveUnmeasured && ! octaveMoving
            && shifted >= kOctaveTooSlow && shifted <= kOctaveTooFast * 1.02f)
        {
            requestBassLevel (want, nnBpm, shifted);
        }
    }

    if (octaveAuto && tempoFollow && !harmonicSourceActive)
        updateAutoOctave (nnBpm, periodic, numSamples,
                          hyp.metricalOctaveHintValid,
                          hyp.metricalOctaveHint);

    // The analysis has thrown its grid away and built another one.
    //
    // This used to be inferred here, from the network's BPM disagreeing with
    // `heldBpm` by 8% for a second - and `heldBpm` is the follower's own tempo
    // five lines below, which is already chasing the network with a time
    // constant of half a second. Measured over steps from 100 BPM, nothing up
    // to and including a doubling ever accumulated the second it needed: the
    // most any of them managed was 1.12 s at 100 -> 60, and the octaves scored
    // zero because the clock takes those in one block. The state it set was
    // therefore never entered, and with it neither was the phase snap for a new
    // song nor the clearing of the bar.
    //
    // Anything the clock can measure for itself, the clock is also busy
    // closing, so it will always be outrun. The decoder is the one that knows:
    // it says so directly when it drops a grid, and that is the only moment at
    // which the bar count is worth nothing rather than merely stale.
    if (haveHyp && seenSerials && hyp.gridSerial != lastGridSerial)
    {
        lastGridSerial = hyp.gridSerial;
        // What this song was giving belonged to the grid that has just gone.
        // Carried across, a song that fits worse than the last one would read
        // as poor evidence on every hypothesis, and the clock would be at its
        // slowest exactly where it has the furthest to go.
        evidence.restart();
        follower.cancelPhaseRecovery();
        // Not over a bar the listener placed by hand, and not over one that was
        // moved a moment ago: those are the two cases where somebody already
        // answered this question.
        if (! tapEstablished && tempoFollow && downbeatHoldSamples <= 0)
        {
            std::fill (downbeatVotes, downbeatVotes + 4, 0.0f);
            voteBeats = 0.0f;
        }

        // A rebuilt decoder grid can be a genuinely different pulse, not the
        // few milliseconds of uncertainty the live loop is meant to smooth.
        // Previously a sounding part only leaned towards it, while Stop/Start
        // made the same grid exact immediately; that is why the manual Stop
        // sometimes appeared necessary. For a large, confident displacement,
        // rejoin the accepted beat now. This is causal: songPhase describes a
        // beat already observed and latency-projected to the present. The tick
        // marks the re-anchor so PercussionEngine can discard only not-yet-heard
        // strokes from the old grid.
        const float rebuiltGridError = wrapCentered (follower.beatPhase() - songPhase);
        // Two different events arrive here wearing the same clothes, and until
        // this was measured on a live band they got the same answer.
        //
        // `gridSerial` moves for a genuinely new pulse - the octave snap, the
        // stale-grid watchdog - and it *also* moves for `checkGridPhase`, which
        // only slides the decoder's anchor onto the fold's phase. That second
        // one is a phase nudge, not a new song, and it is by far the commoner:
        // measured on the reference live recording (docs/TODO.md item 35), all
        // seven grid drops in one four-minute song came from `checkGridPhase`,
        // and `checkGridPhase` folds its shift onto the nearest grid, so it can
        // legitimately be anything up to **half a beat**.
        //
        // The response here was written for the first case: stop the part, put
        // the grid exactly on the accepted beat, come back in quantised. On a
        // real band that fired seven times in four and a half minutes - the
        // part stopping and re-entering seven times, with grid jumps of 0.44,
        // 0.38, 0.38, 0.37, 0.31, 0.23 and 0.22 of a beat. The listener
        // reported it as the app going out constantly and lurching.
        //
        // So the response is now graded the way a player's is. Past a third of
        // a beat the grid really is somewhere else and stopping to rejoin is
        // right. Between an eighth and a third it is a lean: move part of the
        // way (a glide after an independent pulse recovery), cap that move,
        // and leave the rest to the phase loop -
        // without stopping, because a percussionist who is a fifth of a beat
        // out does not drop out, they lean.
        constexpr float kRegrabBeats = 0.33f;    // stop and rejoin above this
        constexpr float kNudgeCeiling = 0.20f;   // and never move more than this while playing
        if (armed && sounding && periodic && nnConf > 0.40f
            && std::fabs (rebuiltGridError) > 0.12f)
        {
            if (std::fabs (rebuiltGridError) > kRegrabBeats)
            {
                waitForQuantize = true;
                quantizeWaitSamples = 0;
                waitForSongBeat = true;
                sounding = false;
                follower.snapPhase (songPhase, true);
            }
            else
            {
                const float move = std::clamp (rebuiltGridError, -kNudgeCeiling, kNudgeCeiling);
                if (glideRebuiltGrid)
                    follower.glidePhase (-move, 1.0f);
                else
                    follower.snapPhase (wrap01 (follower.beatPhase() - move), true);
            }
        }
    }

    if (gridMuteSamples > 0)
        gridMuteSamples -= numSamples;
    else if (! tapHold && tempoFollow && periodic && loudEnough && nnConf > 0.28f
             && currentState != TrackingState::listening
             && currentState != TrackingState::idle
             && ! tapEstablished)
    {
        // With nothing on the grid, put the grid where the song is.
        //
        // The loop corrects phase by bending the rate, because moving the grid
        // under a part that is already playing doubles a stroke or drops one.
        // That reasoning does not apply when no stroke is being played: there
        // the correction is free and exact, and leaning into it instead costs
        // the seconds measured in docs/CORE_TIMING_AUDIT.md - which is exactly
        // the wait between arming the shaker and it being in the right place.
        // This is also the whole of the time the part spends waiting to come
        // in, which used to be excluded here altogether: through the entire
        // wait the phase was never corrected at all.
        // The bar hold used to gate this whole block, and it is a hold on the
        // *count*: `alignBarFromVotes` sets it after rotating the bar so that
        // two disagreeing votes cannot trade the one back and forth inside a
        // phrase. Rotating the index moves no phase - the comment where it
        // happens says so - so there was nothing here for it to protect, and
        // for 9.6 seconds after every automatic bar move the better of the two
        // phase sources was switched off for no reason. Only on a line feed:
        // through a speaker the downbeat vote is near chance and the bar is
        // never rotated automatically, so it never fired there at all.
        //
        // Not an outage, and worth being exact about it: `observeOnsetPhase`
        // above is outside the gate and keeps steering the loop on every beat
        // throughout, so what those 9.6 seconds cost was the averaged target
        // and not the correction. It is the quieter of the two - it is what the
        // whole of setGridPhase's time constant exists to produce - and having
        // it switched off by a decision about the count is still wrong.
        //
        // The hold stays on the snap below, which is a different thing: that
        // one carries the count over the beat boundary it crosses, so it can
        // move the bar the vote has just placed.
        const float gridErr = wrapCentered (follower.beatPhase() - songPhase);
        if (! sounding && downbeatHoldSamples <= 0 && std::fabs (gridErr) > 0.04f)
        {
            // Nothing is playing, so the count goes over the boundary with the
            // grid: the bar the part will come in on has to be the song's bar,
            // and this is where that is decided.
            lastSilentSnapBeats = gridErr;
            ++silentSnapCount;
            follower.snapPhase (songPhase, true);
        }
        else
        {
            // Seconds, not a per-block blend. While holding, long enough to
            // average several hypotheses - the analysis refreshes about six
            // times a second and each one carries its own phase error - so the
            // clock follows the band and not the decoder. While still acquiring
            // it is worth being wrong quickly.
            //
            // How long is not one number any more: it opens up while the
            // beats being fitted are worse placed than this song's own, which
            // is what a passage without a drummer looks like from inside the
            // fit. See Tracking/PhaseTrust.h - including the shorter constant
            // for a line feed that was tried there and measured as noise.
            // FISSO refit only. The same 0.30 while a live refit was still
            // on the holding tau moved 169090 p95 167.8→169.9. Fixed-only
            // leaves fisso and continuo hashes identical; 305495 p95
            // 113.9→100.1.
            const float phaseTau =
                follower.tempoTransitionActive()
                    ? kGridTauRapid
                    : directLivePhaseFollow ? kGridTauMotion
                    : (haveHyp && hyp.regime == TempoRegime::fixed
                       && hyp.transitionRefitBeats > 0) ? kGridTauMotion
                    : gridPhaseTau (hyp.ioiLead ? kGridTauIoiLead
                                         : cleanTempoMotion ? kGridTauMotion
                                                            : kGridTauHolding,
                                    holding, evidence.trust());
            follower.setGridPhase (songPhase, phaseTau);
            // A sounding clock that has stayed off the published grid on one
            // side is re-placed (once a snap like STOP/START, now a glide) by at most
            // a fifth of a beat. Against each song's kick and snare the grid
            // is the better of the two by far (strokes outside 25 ms: 4.2%
            // grid, 9.9% clock, 30 bench runs; 3.7 / 10.9% over the 97-minute
            // Flamingo set), and the clock sat 0.08 beat or more off it for
            // 807 s of that set, bending its rate too slowly to come back.
            // Song bench, 0.06 beat for two beats: strokes outside 25 ms
            // 9.9 -> 9.0%, exits 3.82 -> 3.53 /min, surges 0.84 -> 0.75 /min,
            // 443 re-placements in 30 runs (docs/TODO.md item 77). Listening
            // candidate: whether the re-placements are heard is the open part.
            // Since 2026-10-02 the re-placement is a glide, not a snap: the move
            // is spent over a quarter of a beat as a bend in the rate
            // (TempoFollower::glidePhase), so no sixteenth is skipped or played
            // twice. The snap was the "crack" the listener heard: 1000 GIORNI
            // took 35 of them in 281 s, 31-179 ms each. Being inaudible, it can
            // act earlier and smaller: 15 ms for half a second. Song bench
            // against the offline truth (docs/TODO.md item 87): clock scatter
            // 14.8 -> 11.8 ms, beats outside 25 ms 26.3 -> 18.7%; against the
            // drums 6.20 -> 4.05%, exits 3.16 -> 2.10 /min, surges 0.58 ->
            // 0.33 /min, skipped strokes 254 -> 7; 42 files better, none worse.
            // 10 ms was a little better on average with two files worse; a
            // 0.3 s wait made the published grid itself worse.
            constexpr float kNudgeAboveSec = 0.015f;
            constexpr float kNudgeWaitSec = 0.5f;
            constexpr float kNudgeGlideBeats = 0.25f;
            constexpr float nudgeMax = 0.20f;
            // Heard in milliseconds, so measured in them: 0.06 beat for two
            // beats is 21 ms for 0.7 s at 168 and 43 ms for 1.4 s at 84 (a
            // 168 song played with ÷2), so slow songs drifted further and
            // longer before the re-placement. 30 ms for 1 s is the old rule
            // at 120. Song bench: strokes outside 25 ms 8.44 -> 8.18%, time
            // more than 30 ms off the grid 867 -> 755 s, 1000 GIORNI at ÷2
            // 84/80 -> 57/67 s; exits 3.28 -> 3.33 /min (UNA CANZONE 44k
            // 5.5 -> 6.5), skipped strokes 94 -> 104 (docs/TODO.md item 82).
            const float aboveBeats = kNudgeAboveSec / beatSeconds;
            const float waitBeats = kNudgeWaitSec / beatSeconds;
            if (sounding && ! speakerFollow && ! follower.tempoTransitionActive()
                && std::fabs (gridErr) > aboveBeats)
            {
                const int side = gridErr > 0.0f ? 1 : -1;
                nudgeSamples = side == nudgeSide ? nudgeSamples + numSamples : numSamples;
                nudgeSide = side;
                if (static_cast<float> (nudgeSamples) > waitBeats * beatSeconds * static_cast<float> (sampleRate))
                {
                    follower.glidePhase (-std::clamp (gridErr, -nudgeMax, nudgeMax), kNudgeGlideBeats);
                    nudgeSamples = 0;
                    nudgeSide = 0;
                    ++phaseNudgeCount;
                }
            }
            else
            {
                nudgeSamples = 0;
                nudgeSide = 0;
            }
        }
    }

    if (tapHold)
    {
        tapHoldSamples += numSamples;
        if (tapHoldSamples > static_cast<int> (sampleRate * 0.70))
            tapHold = false;
    }

    out.clock = follower.advance (numSamples);

    // Preserve the old 256/48k response, with the same wall time on all buffers.
    const float confidenceDecay = std::pow (0.85f, static_cast<float> (
        numSamples * 48000.0 / (sampleRate * 256.0)));
    smoothedConf = smoothedConf * confidenceDecay + nnConf * (1.0f - confidenceDecay);
    if (hadBeat && nnConf > 0.35f)
        smoothedConf = std::min (1.0f, smoothedConf + 0.025f);

    if (currentState == TrackingState::listening)
        listeningSamples += numSamples;
    if (currentState == TrackingState::locking)
        lockHoldSamples += numSamples;

    if (! tempoOwned)
    {
        if (lockedOnce && follower.currentTempo() > 50.0f)
            heldBpm = follower.currentTempo();
        else if (tapEstablished && follower.currentTempo() > 50.0f)
            heldBpm = follower.currentTempo();
        else if (nnBpm > 50.0f)
            heldBpm = nnBpm;
        else if (quietSamples > static_cast<int> (sampleRate * 2.5f))
            heldBpm = 0.0f;
    }

    // A band with no drummer enters on the harmony's tempo, which has no comb.
    entryTempoAgrees = tempoOwned || tapEstablished || ! tempoFollow || harmonicSourceActive;
    entryTempoAgrees = entryTempoAgrees || startImmediately;
    // Same exemptions for the settled confidence: a tempo somebody gave the
    // app is not waiting for the network to be sure of it.
    entryConfExempt = tempoOwned || tapEstablished || ! tempoFollow || harmonicSourceActive
                      || startImmediately;
    if (haveHyp)
        halfLevel.observe (std::max (0, numSamples) / sampleRate, hyp.halfBeatContrast);
    if (! entryTempoAgrees && haveHyp && hyp.combBpm > 0.0f && hyp.bpm > 0.0f)
        for (const float octave : { 0.5f, 1.0f, 2.0f })
            if (std::fabs (hyp.bpm / hyp.combBpm / octave - 1.0f) < kEntryCombAgree)
                entryTempoAgrees = true;
    const TrackingState prevState = currentState;
    updateState (smoothedConf, hadBeat, loudEnough, periodic, numSamples);

    // During proof the silent follower can still be gliding from a rejected
    // estimate. Adopt the agreed level immediately, only on the first entry.
    // Agreement at half/double time is deliberately insufficient here.
    if (newFileEntryPending && ! speakerFollow && ! hadPlayed && ! sounding && octaveAuto
        && periodic && ! entryConfExempt && entryTempoAgrees && hyp.combBpm > 0.0f
        && std::abs (nnBpm / hyp.combBpm - 1.0f) < kEntryCombAgree
        && currentState == TrackingState::following && prevState == TrackingState::listening
        && std::abs (follower.currentTempo() / nnBpm - 1.0f) > kEntryCombAgree)
        follower.forceTempo (nnBpm);

    if (speakerFollow && ! armed && ! lockedOnce && ! tapEstablished && ! heardMusic && ! loudEnough
        && currentState == TrackingState::locking)
    {
        ghostLockSamples += numSamples;
        if (ghostLockSamples > static_cast<int> (sampleRate * 0.85))
        {
            currentState = TrackingState::listening;
            lockedOnce = false;
            heldBpm = 0.0f;
            listeningSamples = 0;
            lockHoldSamples = 0;
            ghostLockSamples = 0;
        }
    }
    else
    {
        ghostLockSamples = 0;
    }

    if (currentState == TrackingState::following && prevState != TrackingState::following)
    {
        if (tapAligned)
            tapAligned = false;
        else if (! tapHold && nnBpm > 50.0f && gridMuteSamples <= 0 && haveHyp)
        {
            // Silent, the grid is simply placed. Sounding, a snap is a stroke:
            // `snapPhase` re-anchors and puts a pulse on the new phase, which
            // for a correction of a hundredth of a beat is a flam bought for
            // nothing. Above the size the steering loop would take seconds
            // over, it is worth the stroke - which is the same threshold the
            // re-tune path beside this one already used, and this one did not.
            //
            // Two ceilings on that stroke, both measured on a live band from a
            // desk send (docs/TODO.md item 35), and both about what the snap
            // does to somebody who is already playing along with it.
            //
            // **How far it may move.** Unbounded, this reached 0.438 of a beat
            // - 275 ms at 95 BPM - inside a single 2.6 ms block, four times in
            // one song. The reasoning above holds for a fifth of a beat: past
            // that it is not a flam, it is the part moving a quarter beat under
            // the player's hands, and the listener reported exactly that
            // ("accelera talmente tanto"). So the snap is capped and the
            // remainder is left to the ordinary phase loop, which spends it
            // through the rate instead of in one block.
            //
            // **What happens to the count.** This passed `! sounding`, so while
            // playing the bar was deliberately not carried across a boundary
            // the snap crossed. `snapPhase`'s own comment says what that costs:
            // "the count is silently rotated by a quarter, and nothing
            // downstream can tell that from the song genuinely being counted
            // from somewhere else". Measured at 264.60 s of the reference song,
            // phase 0.948 -> 0.326 the short way is +0.378 and crosses 1.0:
            // the bar rotated by a quarter in one block, and the clap moved to
            // the offbeat. That is the listener's report, and it is a single
            // event rather than an accumulation.
            //
            // Between renumbering the count audibly and playing the accents on
            // the wrong quarter silently, the renumber is the lesser harm - and
            // it is the same conclusion the silent case reached, with the bar
            // entry going from 4 in 25 to 8 in 25 through a room when it was
            // fixed there. So the count is carried in both cases now.
            const float snapErr = wrapCentered (follower.beatPhase() - songPhase);
            if (! sounding || std::fabs (snapErr) > 0.12f)
            {
                constexpr float kSoundingSnapCeiling = 0.20f;
                const float move = sounding
                                       ? std::clamp (snapErr, -kSoundingSnapCeiling,
                                                     kSoundingSnapCeiling)
                                       : snapErr;
                if (sounding && glideRebuiltGrid)
                    follower.glidePhase (-move, 1.0f);
                else
                    follower.snapPhase (wrap01 (follower.beatPhase() - move), true);
            }
        }
    }

    if (tempoOwned)
        currentState = TrackingState::following;

    if (currentState == TrackingState::following)
    {
        lockedOnce = true;
        newFileEntryPending = false;
    }

    out.state = currentState;
    out.subdivision = effectiveSubdivision;
    out.clockPulsesPerBeat = kClockPulsesPerBeat;
    const bool showBpm = heldBpm > 40.0f
                         && (lockedOnce || tapEstablished || periodic || userOwnsTempo);
    out.bpm = showBpm ? (tempoOwned ? follower.currentTempo() : heldBpm) : 0.0f;
    out.targetBpm = follower.targetTempo() + follower.tempoTrimBpm();
    out.tempoTrimBpm = follower.tempoTrimBpm();
    out.observedPhaseErrorBeats = follower.observedPhaseErrorBeats();
    out.phaseRecoveryEvents = follower.phaseRecoveryEvents();
    out.silentSnapBeats = lastSilentSnapBeats;
    out.silentSnapCount = silentSnapCount;
    out.phaseNudgeCount = phaseNudgeCount;
    out.confidence = smoothedConf;
    out.tempoOctave = octaveAuto ? autoOctave : userOctave;
    out.beatPhase = follower.beatPhase();
    out.barPhase = follower.barPhase();
    barDeclaredSamples = std::max (0, barDeclaredSamples - numSamples);
    out.barDeclared = barDeclaredSamples > 0;
    out.barLocked = barLocked;
    out.analysisGaps = neural.discontinuities();
    out.analysisBacklog = neural.backlog();
    out.beatsElapsed = follower.beatsElapsed();
    out.barRotations = barRotations;
    out.barOddRotations = barOddRotations;
    out.barTrusted = barIsTrustedNow();
    out.barReentry = barReentrySamples > 0;
    out.harmonicChanges = harmonicChangeCount;
    out.barFromHarmony = barFromHarmony;
    {
        float total = 1.0e-9f, best = 0.0f, second = 0.0f;
        for (float v : harmonyVotes)
            total += v;
        for (float v : harmonyVotes)
        {
            const float s = v / total;
            if (s > best) { second = best; best = s; }
            else if (s > second) second = s;
        }
        out.harmonyMargin = best - second;
    }
    out.kickOnsets = kickOnsetCount;
    out.kickTrusted = kickTrusted;
    out.drumsOut = evidence.drumsAreOut();
    out.evidenceTrust = evidence.trust();
    out.gridTauSec = gridPhaseTau (hyp.ioiLead ? kGridTauIoiLead
                                                    : cleanTempoMotion ? kGridTauMotion
                                                                       : kGridTauHolding,
                                       holding, evidence.trust());

    // Whether what the clock is following is known to be somebody playing.
    //
    // The app listens from the moment it is opened, so before anyone plays it
    // is analysing a room - and it locks to one: measured through the engine,
    // FOLLOWING at 99 BPM with a confidence of 0.91 in front of a microphone
    // that hears nobody, held that still for half a minute. Nothing in the
    // signal separates that from a band: the quietest band the host tests
    // insist must lock is *quieter* than the room that fools the tracker, so no
    // level can decide it, and the activation's floor - the one statistic that
    // does separate them on a line feed - closes up in a room, where the
    // reflections fill the gaps between beats. See scripts/probe_room.cpp.
    //
    // What can be known is whether this input has ever *changed* since the app
    // was opened, which is what an empty room turning into a band looks like
    // and is the one thing a room alone never does. Until that has happened the
    // percussion is armed and silent rather than playing to nobody.
    //
    // A track may already be playing when START is pressed - Spotify on the
    // iPad is the ordinary case. Such a signal has no quiet-to-loud edge for
    // the epoch watcher to report, but it has crossed the separate `heardMusic`
    // level and the decoder has a periodic grid. Refusing that case leaves a
    // perfectly locked clock permanently mute until STOP/START or TAP. START is
    // enough authorisation once those two independent facts agree. A room that
    // merely fooled the decoder remains below the higher heardMusic threshold,
    // so pressing START before the band still waits as intended.
    // On a direct feed (mixer send, loaded file - never the iPad's own mic) a
    // lock the decoder has held, confident and with the comb agreeing, for
    // kLineLockSec is the same fact. Reported live (2026-10-05): START pressed
    // with the band already playing, the part never came in until the app was
    // reopened before a pause. Reproduced: a live mixer send started without
    // the silence the bench always has never entered (GARDEN 3300 at full
    // level, FLAMINGO 4500 below -12 dB) while locked at 118 BPM with
    // confidence 1.0 - the send's low-band share is 0.13-0.24 against the
    // 0.30 that rhythmSeen asks for, and its level is judged before the input
    // gain the listener raises.
    // The iPad microphone gets the same rule over kSpeakerLockSec. There the
    // low-band test is what keeps a room out, and an iPad speaker or a phone
    // playing YouTube has almost no low end (plus the 80 Hz high-pass), so a
    // song already playing at START could stay in waitStart for good: reported
    // live (2026-10-21, "spesso non suona"), and on the --speaker bench 4 of 54
    // (UMBRELLA, SPLENDIDA GIORNATA) never entered while locked with
    // confidence 1.0. See kSpeakerLockSec.
    const int proofSamples = static_cast<int> (sampleRate * (speakerFollow ? kSpeakerLockSec : kLineLockSec));
    const bool tracking = armed && periodic && currentState == TrackingState::following;
    // On a direct feed a tempo change can split the comb and decoder briefly.
    // Requiring first-entry confidence again silenced a playing part for 5 s
    // at 120 -> 126. Keep its proof only while recent beats support the grid.
    // Room reflections can sustain a stale pulse, so keep the mic conservative.
    const bool keepProof = ! speakerFollow && tracking && sounding && lineLockSamples > proofSamples
                        && (out.projectedPulse
                            || (loudEnough && samplesSinceBeat < 2.0 * beatSeconds * sampleRate
                                && smoothedConf >= kEntryConfSettled && ! tempoOut (currentState, hyp.shortFitResidual)));
    if (tracking && entryTempoAgrees && smoothedConf > kLineLockConf)
        lineLockSamples = std::min (lineLockSamples + numSamples,
                                    static_cast<int> (sampleRate * 60.0));
    else if (! keepProof)
        lineLockSamples = 0;
    const bool lineLocked = lineLockSamples > proofSamples;
    const bool alreadyPlaying = armed && periodic && (heardMusic || lineLocked || startImmediately);
    const bool inputIsLive = sawInputStart || alreadyPlaying
                             || tapEstablished || ! tempoFollow;
    // Pending bass ack is part of canPlay itself. holdEntryForLevel only
    // runs before FOLLOWING; once that state is reached, waitForQuantize is
    // what still keeps the part out, and it must not be consumed while the
    // worker has not measured the requested level.
    const bool bassEntryPending = bassLevelHold && ! bassLevelAcked;
    const bool canPlay = armed
                      && inputIsLive
                      && ! bassEntryPending
                      && (currentState == TrackingState::following
                          || currentState == TrackingState::lowConfidence
                          || currentState == TrackingState::recovering);
    // `needsResync` is a new file (or STOP/START) whose decoder grid is not
    // valid yet. The clock underneath is still the old one, and coming in on
    // its next quarter would set `sounding` again before the new tempo exists.
    // That is the keep that holds the previous BPM until STOP.
    if (waitForQuantize && canPlay && ! needsResync)
    {
        quantizeWaitSamples += numSamples;
        const float bpmForWait = std::max (50.0f, heldBpm > 40.0f ? heldBpm : 120.0f);
        const double barSec = 4.0 * 60.0 / static_cast<double> (bpmForWait);

        // The fallback, for when no downbeat is ever found. It has to be long
        // enough to actually contain the bars it is waiting for: the old ceiling
        // of three seconds is shorter than two bars at anything under 160 BPM,
        // so at every ordinary tempo the wait expired before a downbeat could
        // arrive and the part came in on whatever quarter was next.
        const int timeout = std::clamp (static_cast<int> (sampleRate * barSec * kBarsBeforeGivingUp),
                                        static_cast<int> (sampleRate * 2.0),
                                        static_cast<int> (sampleRate * 10.0));
        const bool timedOut = quantizeWaitSamples > timeout;

        // Before looking for the one on a line feed, put the bar where the
        // evidence says it is. Through the iPad speaker the measured downbeat
        // vote is near chance; acting on it only replaces one arbitrary count
        // with another.
        alignBarFromVotes (true);

        bool onEntryBeat = false;
        // An automatic player need not wait for the next bar line once tempo
        // and phase are known. Join on the next quarter, as a percussionist
        // does, while keeping the clock's already-estimated bar position. A
        // listener-provided count-in is different: its first tap explicitly
        // declared the one, so honour that and enter on the downbeat.
        const bool countInDeclaredTheOne = tapEstablished;
        for (int i = 0; i < out.clock.pulsesFired; ++i)
        {
            if (out.clock.pulseIndex[i] != 0)
                continue;
            if (! countInDeclaredTheOne
                || out.clock.pulseBeatInBar[i] == 0 || timedOut)
            {
                onEntryBeat = true;
                break;
            }
        }
        if (onEntryBeat)
        {
            waitForQuantize = false;
            waitForSongBeat = false;
            quantizeWaitSamples = 0;
        }
    }

    sounding = canPlay && ! waitForQuantize && (! modelUnavailable || tempoOwned);
    // START SUBITO also plays with nothing coming in: from the moment START is
    // pressed, on whatever tempo the clock holds (the last one, a tapped one,
    // or 120), until the analysis finds the band and the clock moves onto it.
    // That blind stretch is heard but is not `sounding`: the octave hold, the
    // decoder's sounding keep and the phase re-placement all mean "a part is
    // playing on a grid we found", and none of them may defend a grid that
    // was never found. Listener's request (docs/TODO.md item 88).
    // FISSO too: the tempo is the listener's, there is nothing to find before
    // playing it - the part is heard from START (2026-10-23, the listener's
    // request; it used to wait for the grid like a followed tempo).
    out.percussionShouldPlay = (sounding || ((startImmediately || ! tempoFollow) && armed))
                               && (! modelUnavailable || tempoOwned);
    // The decoder holds its own metrical level under a playing part for the
    // same reason `updateAutoOctave` holds the shift above it.
    neural.setSounding (sounding);
    neural.releaseFed();
    if (sounding)
    {
        hadPlayed = true;
        // The choice has been used for this entry. While the part plays,
        // updateAutoOctave already refuses to move. Keeping the lock after
        // that would disable AUTO on the next stand-down.
        bassLevelHold = false;
    }
    out.tapLocked = tapHold;
    out.tempoOwned = tempoOwned;
    out.aiOnnx = neural.usingOnnx();
    out.aiModelFailed = modelUnavailable;
    out.hypValid = haveHyp && hyp.valid;
    out.harmonicTempoSource = harmonicSourceActive;
    out.neuralBpm = nnBpm;
    out.analysisFrameIndex = haveHyp ? hyp.frameIndex : 0;
    out.analysisSample = haveHyp ? hyp.analysisSample : 0;
    out.analysisAgeSamples = -1;
    if (haveHyp && hyp.valid && ! harmonicSourceActive && hyp.analysisSample > 0)
        out.analysisAgeSamples = neural.samplesFed() - hyp.analysisSample;
    out.pBeat = haveHyp ? hyp.pBeat : 0.0f;
    out.pDownbeat = haveHyp ? hyp.pDownbeat : 0.0f;
    out.leadMs = lastLeadMs;
    out.regime = haveHyp ? hyp.regime : TempoRegime::unknown;
    out.combBpm = haveHyp ? hyp.combBpm : 0.0f;
    out.combRawBpm = haveHyp ? hyp.combRawBpm : 0.0f;
    out.levelSettled = haveHyp && hyp.levelSettled;
    out.fitResidual = haveHyp ? hyp.fitResidual : 1.0f;
    out.fitCoverage = haveHyp ? hyp.fitCoverage : 0.0f;
    out.shortFitBpm = haveHyp ? hyp.shortFitBpm : 0.0f;
    out.longFitBpm = haveHyp ? hyp.longFitBpm : 0.0f;
    out.shortFitResidual = haveHyp ? hyp.shortFitResidual : 1.0f;
    out.setTempoTransitionDiagnostics (
        haveHyp && transitionConsumer.transitionDiagnosticsAllowed() ? &hyp : nullptr);
    out.setTempoMotionDiagnostics (haveHyp ? &hyp : nullptr);
    if (! armed)
        out.followBar = FollowBar::paused;
    else if (! tempoFollow)
        out.followBar = FollowBar::following;   // FISSO: playing the listener's tempo
    else if (! inputIsLive && heldBpm > 40.0f
             && (currentState == TrackingState::following
                 || currentState == TrackingState::lowConfidence
                 || currentState == TrackingState::recovering))
        out.followBar = FollowBar::waitStart;
    else if (waitForQuantize && canPlay)
        out.followBar = FollowBar::waitBeat;
    else if (tapHold)
        out.followBar = FollowBar::tapAlign;
    else
    {
        switch (currentState)
        {
            case TrackingState::listening:     out.followBar = FollowBar::listening; break;
            case TrackingState::locking:       out.followBar = FollowBar::calibrating; break;
            case TrackingState::following:
                out.followBar = smoothedConf > 0.78f ? FollowBar::following
                                                     : FollowBar::followingListen;
                break;
            case TrackingState::lowConfidence: out.followBar = FollowBar::weakFollow; break;
            case TrackingState::recovering:    out.followBar = FollowBar::recalin; break;
            case TrackingState::stopped:       out.followBar = FollowBar::paused; break;
            case TrackingState::idle:          out.followBar = FollowBar::ready; break;
        }
    }
    return out;
}

} // namespace vp
