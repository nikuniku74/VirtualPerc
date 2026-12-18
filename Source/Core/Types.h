#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>

namespace vp
{

enum class TrackingState : int
{
    idle = 0,
    listening,
    locking,
    following,
    lowConfidence,
    recovering,
    stopped
};

enum class FollowStrength : int
{
    low = 0,
    medium,
    high
};

enum class Subdivision : int
{
    autoDetect = 0,
    quarter,
    eighth,
    sixteenth
};

/** One press of the octave controls is one metrical step from what the player
    is hearing now. The stored manual value is not necessarily that level while
    AUTO is active, so callers must pass the effective snapshot value. */
constexpr int stepTempoOctave (int current, int direction) noexcept
{
    const int next = current + (direction < 0 ? -1 : 1);
    return next < -1 ? -1 : (next > 1 ? 1 : next);
}

/** Which part the percussionist plays. A player does not bring a marcha to a
    rock track, so this is not a set of variations on one pattern - each has its
    own conga figure and its own shaker. */
enum class GrooveStyle : int
{
    marcha = 0,   // latin: tumbao, the paired open tones closing the bar
    rock,         // sparse, locked to the backbeat, pushing into the one
    dance,        // busy sixteenths, syncopated, offbeat-accented
    pop,          // tasteful and out of the way
    samba,        // brazilian: weight on 2 and 4, syncopated opens
    funk,         // sixteenth ghosts, snare-side slaps off the beat
    reggae,       // one-drop: space on 1, the three, offbeat skank
    bossa,        // clave-shaped, mostly space, pulling on the ands
    // Not a genre: a shape. Two strokes on one quarter, one on the next, all
    // the way round the bar, on two drums and nothing else. It is what a
    // player reaches for when the song does not want a part so much as a
    // pulse, and it is the only style the automatic chooser will never pick -
    // "keep it simple" is a decision about the gig, not about the music.
    twoOne,
    count
};

inline const char* toString (GrooveStyle s) noexcept
{
    switch (s)
    {
        case GrooveStyle::marcha: return "MARCHA";
        case GrooveStyle::rock:   return "ROCK";
        case GrooveStyle::dance:  return "DANCE";
        case GrooveStyle::pop:    return "POP";
        case GrooveStyle::samba:  return "SAMBA";
        case GrooveStyle::funk:   return "FUNK";
        case GrooveStyle::reggae: return "REGGAE";
        case GrooveStyle::bossa:  return "BOSSA";
        case GrooveStyle::twoOne: return "DUE-UNO";
        case GrooveStyle::count:  break;
    }
    return "?";
}

/** The parts written for three quarters to the bar (METRO 3/4), twelve
    sixteenths each. Kept apart from GrooveStyle on purpose: those are
    sixteen-step bars with a backbeat, and every 4/4 style, its tests and the
    automatic chooser stay exactly as they were. No clap in 3/4 (the
    percussionist's call, 2026-10-21): there is no backbeat pair to put it on. */
enum class GrooveStyle3 : int
{
    waltz = 0,   // um-pa-pa: the one is the band's, open tones on 2 and 3
    ballad,      // slow and sparse: a low tone after the one, a lift on 3
    simple,      // pulse only, two drums, nothing that draws the ear
    count
};

inline const char* toString (GrooveStyle3 s) noexcept
{
    switch (s)
    {
        case GrooveStyle3::waltz:  return "VALZER";
        case GrooveStyle3::ballad: return "BALLAD";
        case GrooveStyle3::simple: return "SEMPLICE";
        case GrooveStyle3::count:  break;
    }
    return "?";
}

/** Which bundled instrument a FEEL knob plays. The four knobs are the four
    parts (shaker / congas / cembalo / clap patterns); this is only the
    sample family, so a hold on SHAKER can assign TRIANGOLO without rewriting
    the groove tables. Identity is the default so an upgrade does not change
    the sound. */
enum class KitSound : int
{
    shaker = 0,
    congas,
    cembalo,
    clap,
    triangle,
    count
};

inline const char* toString (KitSound s) noexcept
{
    switch (s)
    {
        case KitSound::shaker:   return "SHAKER";
        case KitSound::congas:   return "CONGAS";
        case KitSound::cembalo:  return "CEMBALO";
        case KitSound::clap:     return "CLAP";
        case KitSound::triangle: return "TRIANGOLO";
        case KitSound::count:    break;
    }
    return "?";
}

enum class FollowSource : int
{
    kitMic = 0,
    speaker = 1,
    /** A file decoded by the app and fed to the tracker before it is mixed to
        the output. There is no acoustic round trip and none of the app's own
        percussion can leak into this signal. */
    internalPlayer = 2
};

enum class InputMode : int
{
    acoustic = 0,
    midi,
    hybrid
};

inline const char* toString (TrackingState s) noexcept
{
    switch (s)
    {
        case TrackingState::idle:          return "IDLE";
        case TrackingState::listening:     return "LISTENING";
        case TrackingState::locking:       return "LOCKING";
        case TrackingState::following:     return "FOLLOWING";
        case TrackingState::lowConfidence: return "LOW CONF";
        case TrackingState::recovering:    return "RECOVERING";
        case TrackingState::stopped:       return "STOPPED";
    }
    return "?";
}

enum class FollowBar : int
{
    ready = 0,
    listening,
    calibrating,
    followingListen,
    following,
    tapAlign,
    weakFollow,
    recalin,
    waitBeat,
    /** Armed, with a tempo, and deliberately not playing: the analysis has
        never heard this input change since the app was opened, so what it is
        following may be the room rather than anybody playing. See
        BeatTracker::setInputEpoch. */
    waitStart,
    paused
};

/**
    Whether an abrupt tempo change is being argued about, and how far the
    argument has got.

    The long-term regime verdict cannot answer "did the tempo just step" inside
    the two beats a listener notices. This state is decided only from those two
    causal intervals: one is `suspected`, because a fill or flam can make one;
    two agreeing intervals are `rapid`, the first point at which a misplaced
    event can be distinguished from a new tempo.

    This definition lives in Core so the worker hypothesis, audio tracker and
    UI snapshot share one type without introducing an AI/Core dependency cycle.
*/
enum class TempoTransitionState : int
{
    stable = 0,
    suspected,
    rapid
};

/** Why the transition state last changed. Diagnostic only: it identifies which
    bounded gate turned a candidate away, and nothing in the audio path acts on
    the reason. */
enum class TempoTransitionReason : int
{
    none = 0,
    candidateStarted,
    confirmed,
    incoherent,
    outsideRange,
    metricalConflict,
    expired,
    reset
};

/** The tempo regime as it appears in a snapshot. Takes the int rather than the
    enum: TempoRegime belongs to the analysis layer, and this header is below
    it. 0 = not decided yet, 1 = held, 2 = following. */
inline const char* regimeLabel (int regime) noexcept
{
    switch (regime)
    {
        case 1:  return "FISSO";
        case 2:  return "VIVO";
        default: break;
    }
    return "CERCO";
}

inline const char* toBarString (FollowBar b) noexcept
{
    switch (b)
    {
        case FollowBar::ready:           return "PRONTO";
        case FollowBar::listening:       return "ASCOLTANDO";
        case FollowBar::calibrating:     return "CALIBRANDO";
        case FollowBar::followingListen: return "SEGUENDO E ASCOLTO";
        case FollowBar::following:       return "SEGUENDO";
        case FollowBar::tapAlign:        return "ALLINEO TAP";
        case FollowBar::weakFollow:      return "TEMPO INCERTO";
        case FollowBar::recalin:         return "RICALIBRO";
        case FollowBar::waitBeat:        return "ATTENDO BATTUTA";
        case FollowBar::waitStart:       return "ATTENDO CHE ATTACCHI";
        case FollowBar::paused:          return "IN ASCOLTO - SHAKER OFF";
    }
    return "?";
}

struct EngineSnapshot
{
    TrackingState state        = TrackingState::idle;
    Subdivision   subdivision  = Subdivision::autoDetect;
    FollowStrength follow      = FollowStrength::medium;
    FollowSource  source       = FollowSource::kitMic;
    float bpm                  = 0.0f;
    float targetBpm            = 0.0f;
    /** What the *clock* is actually running at, which is not `bpm`: the
        follower bends its rate to close a phase error, so the grid can be
        four per cent fast for a beat while the reported tempo sits still.
        The listener hears this one. See docs/TODO.md item 35. */
    float clockBpm             = 0.0f;
    /** Display-only state of the phase loop. `phaseErrorBeats` is the newest
        accepted band's beat relative to the sounding clock; `tempoTrimBpm` is
        the rate correction accumulated from successive phase observations. */
    float tempoTrimBpm         = 0.0f;
    float phaseErrorBeats      = 0.0f;
    uint32_t phaseRecoveryEvents = 0;
    /** Display-only: how far the clock was from the song's grid the last time
        it was placed there in silence (after STOP, or while waiting to come
        in), in beats, and how many times that has happened. The STOP/START
        log in the UI reads these (docs/TODO.md item 70). */
    float silentSnapBeats      = 0.0f;
    uint32_t silentSnapCount   = 0;
    /** Sounding re-placements onto a grid the clock had stayed off (item 77). */
    uint32_t phaseNudgeCount   = 0;
    float confidence           = 0.0f;
    float beatPhase            = 0.0f;
    float barPhase             = 0.0f;
    float latencyMs            = 0.0f;
    float inputPeak            = 0.0f;
    float callbackMs           = 0.0f;
    float humanization         = 0.35f;
    float reverbAmount         = 0.30f;
    bool  shakerEnabled        = true;
    bool  percussionAudible    = false;
    bool  tapLocked            = false;
    /** A tap has just said where beat one is; the UI marks the one for a moment. */
    bool  barDeclared          = false;
    /** And whether the count is now the listener's to move. A tap sets this as
        well as the on-screen control does, so the control has to read it back
        rather than remember what it last asked for. */
    bool  barLocked            = false;
    FollowBar followBar        = FollowBar::ready;
    int   bufferSize           = 0;
    int   shakerVoices         = 0;
    double sampleRate          = 0.0;
    bool  aiOnnx               = false;
    bool  aiModelFailed        = false;
    bool  hypValid             = false;
    float neuralBpm            = 0.0f;
    float pBeat                = 0.0f;
    float analysisPeak         = 0.0f;
    /** Gain the analysis signal is being held at for the network, and how many
        input samples had to be replaced because they were not finite. */
    float analysisGain         = 1.0f;
    /** User trim on the analysis bus, linear. 1 = as the device delivered it. */
    float inputGain            = 1.0f;
    /** Peak left on the analysis bus after leak subtraction, before makeup.
        The ratio of this to `inputPeak` is how much of our own part survived. */
    float leakRemain           = 0.0f;
    /** IPAD only: share of the microphone's signal that is the app's own part
        coming back, 0..1, smoothed over seconds. Past kSelfShareWarn the part
        is loud enough at the mic to drag the tempo (item 133). */
    float selfShare            = 0.0f;
    /** OctaveDoubt says the part may have come in on the wrong octave. */
    bool  octaveInDoubt        = false;
    /** What each FEEL knob played (PercussionEngine::partStrokes and
        partBarSteps): strokes so far, and the sixteenths of the last whole
        bar. For the screen only. */
    uint32_t partStrokes[4]    = {};
    uint32_t partBarSteps[4]   = {};
    /** Share of the pre-make-up analysis signal below 200 Hz. Diagnostics: it
        is what says whether the input has a rhythm section in it. */
    float lowShare             = 0.0f;
    /** Whether that share has been believed: it is a ratio, and a ratio taken
        below the audible level is a ratio of noise. The companion diagnostic
        to `lowShare`. */
    bool  rhythmSeen           = false;
    int   badInputSamples      = 0;
    /** Times the analysis lost audio because its worker fell behind. Zero on a
        healthy run; anything else is a dropout in the tracking, not the sound. */
    int   analysisGaps         = 0;
    /** Input samples fed but not yet analysed; zero means the worker is caught up. */
    int   analysisBacklog      = 0;
    /** Times the analysis has been told to start its evidence again because the
        input changed character - in practice, the room the app was listening to
        turning into a band playing. One per song is what a set looks like; one
        in the middle of a song is this watcher being fooled. */
    int   analysisRestarts     = 0;
    /** Times the automatic alignment has rotated the bar, and how well the
        analysis is fitting compared with how well it has been fitting this
        song (1 down to 0.3), with the constant the clock is therefore
        averaging its phase over. Diagnostics. */
    int   barRotations         = 0;
    int   barOddRotations      = 0;   // by one or three quarters (item 119)
    /** Whether the one is believed enough for the clap (item 2 / 10). */
    bool  barTrusted           = false;
    bool  barReentry           = false;
    float evidenceTrust        = 1.0f;
    float gridTauSec           = 0.0f;
    /** The kick channel, when one is assigned: which channel, its envelope, how
        long it has been silent, how many strikes have been counted, and whether
        the tracker is currently believing them. Negative `kickChannel` means
        none is assigned and the rest are meaningless. */
    int   kickChannel          = -1;
    float kickLevel            = 0.0f;
    float kickQuietSec         = 0.0f;
    int   kickOnsets           = 0;
    bool  kickTrusted          = false;
    /** How much the band is giving, 0..1, and whether the part has stood down
        because the passage does not want it. */
    /** Chord changes counted, and whether the bar is being placed from them
        rather than from the network. */
    int   harmonicChanges      = 0;
    bool  barFromHarmony       = false;
    float harmonyMargin        = 0.0f;
    /** What share of the recent signal carried a chord at all. */
    float harmonicShare        = 0.0f;
    float bandDynamics         = 1.0f;
    bool  dynamicsFollow       = true;
    bool  standingDown         = false;
    /** Section boundaries the band's dynamics have marked, and where the
        eight-bar sentence has got to since the last one. */
    int   sectionChanges       = 0;
    int   phraseBar            = 0;
    /** True when the kick channel says the drummer has stopped while the rest
        of the band is still playing. Not an inference: the channel is silent. */
    bool  drumsOut             = false;
    /** Measured analysis-plus-output delay the clock runs ahead by, so that what
        is played lands on the pulse the listener hears. */
    float leadMs               = 0.0f;
    /** How far ahead of the beat the clock is deliberately placing its pulses
        so that the *sound* lands on it: the slowest attack in the percussion
        bank. The clock is early by exactly this much on purpose. */
    float attackLeadMs         = 0.0f;
    /** Whether the analysis is treating the tempo as a fixed one to hold or a
        live one to follow. */
    int   tempoRegime          = 0;
    /** What the tempo fold is naming, and whether it has had enough audio for
        that to count as decided. */
    float combBpm              = 0.0f;
    bool  levelSettled         = false;
    /** How well the detected beats fit the committed grid, and how much of the
        fit's window they filled. Diagnostics only. */
    float fitResidual          = 1.0f;
    float fitCoverage          = 0.0f;
    float shortFitBpm          = 0.0f;
    float longFitBpm           = 0.0f;
    float shortFitResidual     = 1.0f;
    bool projectedPulse        = false;
    /** Display-only causal evidence behind the direct-feed FISSO release. */
    float fastTempoDeviation    = 0.0f;
    float fastIntervalDeviation = 0.0f;
    int   fastTempoEvidence     = 0;
    int   fastTempoDirection    = 0;
    TempoTransitionState tempoTransitionState = TempoTransitionState::stable;
    TempoTransitionReason tempoTransitionReason = TempoTransitionReason::none;
    float tempoTransitionBpm = 0.0f;
    float tempoTransitionConfidence = 0.0f;
    int   tempoTransitionIntervals = 0;
    /** Half or double the measured tempo: the level actually in force, whether
        the listener asked for it or AUTO settled on it. */
    int   tempoOctave          = 0;
    bool  tempoOctaveAuto      = true;
    /** False when the listener has locked a BPM (FISSO). Default true (SEGUI). */
    bool  tempoFollow          = true;
    /** The drift guard is holding the part silent (kGuardEnterSec of red, see
        VirtualPercussionEngine::processBlock). */
    bool  driftGuarded         = false;
    /** The clap may play: the one is trusted and has stood still long enough
        (VirtualPercussionEngine::processBlock, item 119). */
    bool  clapAllowed          = false;

    /** The recorded percussionist: whether a recording is what is being heard,
        how far its audio is from where the clock says it should be, and how
        many times the part has changed hands between the two engines. All
        three are zero in a build with VP_ENABLE_RECORDED_LOOPS off. */
    bool  loopPlaying          = false;
    float loopPhaseMs          = 0.0f;
    int   loopHandovers        = 0;

    int   grooveStyle          = 0;
    float grooveStyleConfidence = 0.0f;
    float styleEvenKick        = 0.0f;
    float styleBackbeat        = 0.0f;
    /** Signed: snare attacks on the clock's 2 and 4 (+) or on its 1 and 3 (-),
        and kick attacks on 1 and 3 (+) or 2 and 4 (-). Diagnostics, item 119. */
    float styleBackbeatSide    = 0.0f;
    float styleKickSide        = 0.0f;
    float styleOffHigh         = 0.0f;
    float styleSync            = 0.0f;
    float styleOccupancy       = 0.0f;
};

/**
    How far the screen vouches for the part being in time, for a player with
    no headphones (docs/TODO.md item 117). Display only: nothing in the engine
    reads it.

    The old colour was green 99.6% of the time the part played, and showed
    98.7% of the teacher's tempo errors green. No signal the app has separates
    right from wrong well (best AUC 0.75), and a wrong octave is invisible to it
    by construction, so `sure` is a likelihood, never a guarantee. Measured on
    the bench against the teacher (tempo right and within 30 ms), thresholds
    chosen on half the titles and checked on the other half:

      sure   confidence >= kTrustConf, following, for kTrustSteadySec   ~79%
      check  following, but not steady that long                        ~37%
      out    short fit not closing, or the tracker unsure                ~16%

    `steady` is kept by the caller, since it is a span of time: confidence at
    or above kTrustConf with the tracker following, without a break, for
    kTrustSteadySec. Before START (paused) it says whether START is safe, but
    not over silence, where there is nothing to be in time with.
*/
enum class TempoTrust : int { none = 0, sure, check, out };

constexpr float  kTrustConf      = 0.80f;
/** IPAD: EngineSnapshot::selfShare past this shows "SENTO ME STESSO". Probe
    room, 9 songs (item 133): 0.000 with no return, 0.000-0.015 with the part as
    loud as the song at the mic (0.039 with the song through the room too),
    0.036-0.083 at twice. A first reading - the estimate's own energy - read
    0.02+ on the iPad with no echo at all and the warning never went off. */
constexpr float  kSelfShareWarn  = 0.02f;

/** "OTTAVA?": the octave the part came in on may be the wrong one. The tempo's
    octave is never changed automatically once the part plays; this only tells
    the listener to check ÷2 / ×2. Shown when, within the first
    kOctaveDoubtWindowSec after the part comes in, the fold's raw reading has
    been an octave from the analysis tempo for kOctaveDoubtSec in all; kept for
    kOctaveDoubtShowSec, gone at once on ÷2 / ×2 or STOP. Measured on 247
    entries, bench + 37 unseen songs, MIXER / BRANO / IPAD (docs/TODO.md item
    143): measured offline 72% of the entries on the wrong octave warned
    (unseen songs 94%), 8% of the right ones falsely; in the app, through
    VPTrack, 67% / 9% (MIXER 70 / 11, BRANO 65 / 6, IPAD 67 / 8), about 6 s
    after the entry, beats bit-identical. Before the entry the same signal was
    useless (69% / 22%). */
constexpr double kOctaveDoubtWindowSec = 30.0;
constexpr double kOctaveDoubtSec       = 4.0;
constexpr double kOctaveDoubtShowSec   = 20.0;

struct OctaveDoubt
{
    /** Call once per block. `playing`: the part is sounding; `octave`: the
        listener's octave setting (a change is their answer to the prompt -
        not the level AUTO picks, which moves by itself right after an entry
        and was taken for an answer on 5 of 39 wrong entries). Returns whether
        the warning shows. */
    bool update (double dt, bool playing, float tempoBpm, float combRawBpm, int octave) noexcept
    {
        if (! playing)
        {
            *this = {};
            return false;
        }
        if (sinceEntry == 0.0)
            octaveAtEntry = octave;
        sinceEntry += dt;
        if (octave != octaveAtEntry)
            done = true;
        if (done)
            return false;
        if (shownAt < 0.0)
        {
            if (sinceEntry <= kOctaveDoubtWindowSec && tempoBpm > 30.0f && combRawBpm > 30.0f
                && std::fabs (std::fabs (std::log2 (combRawBpm / tempoBpm)) - 1.0f) < 0.15f)
                apart += dt;
            if (apart >= kOctaveDoubtSec)
                shownAt = sinceEntry;
            return shownAt >= 0.0;
        }
        if (sinceEntry - shownAt > kOctaveDoubtShowSec)
            done = true;
        return ! done;
    }

    double sinceEntry = 0.0, apart = 0.0, shownAt = -1.0;
    int    octaveAtEntry = 0;
    bool   done = false;
};

/** The first entry after STOP or a new source must not come in on half the
    pulse. The decoder publishes how high the activation folded onto its tempo
    stands half a beat from the peak (BeatHypothesis::halfBeatContrast): at
    the pulse the half-beat is near zero (median 0.01, 90th percentile 0.31,
    every second of the bench and the unseen songs in MIXER / BRANO / IPAD),
    on a tempo that is half the pulse the half-beats are beats (median 0.86,
    25th percentile 0.71). It is the "too slow" side only: a tempo double the
    pulse shows nothing here, and that is the 50/100 case no audio settles.

    Before the entry the fold holds a few seconds and reads noisily, so the
    entry waits while the reading is unknown or high, and if it stays high on
    one tempo for kHalfLevelHighSec AUTO doubles the level - before the part
    plays, which is when the level is chosen (BeatTracker::updateAutoOctave).
    Never longer than kHalfLevelWaitSec: then it enters on what there is, as
    before. Bench + 40 unseen songs (docs/TODO.md item 147), right tempo
    MIXER -12 79.6 -> 81.3%, BRANO 72.2 -> 74.4, IPAD 73.1 -> 75.7, on both
    halves of the titles, no file worse; SEX BOMB, CELEBRATION, I FEEL GOOD,
    SALLY live from half to the pulse. Cost: EVERYTIME (already right) in
    ~4 s later; the bench's first four strokes unchanged. */
constexpr float  kHalfLevelContrast  = 0.70f;
constexpr double kHalfLevelHighSec   = 3.0;
constexpr double kHalfLevelWaitSec   = 8.0;
// One second of smoothing: a single reading must not open or close the wait
// (it did: a 0.70 between 0.85s let FLAMINGO 2400 in at 83 instead of 164).
constexpr double kHalfLevelSmoothSec = 1.0;
// The high stretch must sit on one tempo (log2, about 4%): a decoder still
// moving from an intro's reading to the band's has not said which level is
// half. A guard, not a measured fix: no file of the bench or the unseen songs
// reaches it (THE MESSAGE, first blamed on it, was the wait the tracker now
// skips when the level cannot be doubled).
constexpr float  kHalfLevelSteady    = 0.06f;

struct HalfLevelCheck
{
    enum class Verdict { enter, wait, doubleLevel };

    /** Every block: the decoder's latest reading, or -1 while it cannot say. */
    void observe (double dt, float reading) noexcept
    {
        if (reading < 0.0f)
            contrast = -1.0f;
        else if (contrast < 0.0f)
            contrast = reading;
        else
            contrast += (reading - contrast)
                        * static_cast<float> (1.0 - std::exp (-dt / kHalfLevelSmoothSec));
    }

    /** Once per block while an entry is otherwise ready. `bpm` is the tempo
        the part would come in on; `canDouble` whether AUTO may move the level
        and its double stays inside AUTO's range. */
    Verdict update (double dt, float bpm, bool canDouble) noexcept
    {
        if (waited > kHalfLevelWaitSec)
            return Verdict::enter;
        waited += dt;
        if (contrast < 0.0f)
            return Verdict::wait;
        if (contrast <= kHalfLevelContrast)
        {
            high = 0.0;
            return Verdict::enter;
        }
        if (high == 0.0 || highBpm < 1.0f || std::fabs (std::log2 (bpm / highBpm)) > kHalfLevelSteady)
        {
            highBpm = bpm;
            high = 0.0;
        }
        high += dt;
        if (canDouble && ! doubled && high >= kHalfLevelHighSec)
        {
            doubled = true;
            high = 0.0;
            contrast = -1.0f;   // the next reading is the new level's
            return Verdict::doubleLevel;
        }
        return Verdict::wait;
    }

    float  contrast = -1.0f, highBpm = 0.0f;
    double waited = 0.0, high = 0.0;
    bool   doubled = false;
};
constexpr double kTrustSteadySec = 4.0;
// 5-9% of the time above it, and in time there 16%; the same at 0.08, so the
// line sits in a flat stretch rather than on the edge of a few cases.
constexpr float  kTrustOutResidual = 0.05f;

/** The states the light judges while the part is armed. Waiting to come in and
    a tap being held are not a tempo being followed, so they are not red. */
inline bool followBarJudged (FollowBar b) noexcept
{
    return b == FollowBar::following || b == FollowBar::followingListen
        || b == FollowBar::weakFollow || b == FollowBar::recalin;
}

/** The red: the tracker has lost the tempo, or its short fit no longer closes. */
inline bool tempoOut (TrackingState st, float shortFitResidual) noexcept
{
    return st == TrackingState::lowConfidence || st == TrackingState::recovering
        || (st == TrackingState::following && shortFitResidual > kTrustOutResidual);
}

inline TempoTrust tempoTrust (const EngineSnapshot& s, bool steady, bool silent) noexcept
{
    // FISSO: the tempo is the listener's, not a reading to doubt. Always green.
    if (! s.tempoFollow)
        return TempoTrust::sure;
    if (! followBarJudged (s.followBar) && ! (s.followBar == FollowBar::paused && ! silent))
        return TempoTrust::none;
    if (s.projectedPulse && ! s.driftGuarded && s.state == TrackingState::following)
        return TempoTrust::check;
    if (tempoOut (s.state, s.shortFitResidual))
        return TempoTrust::out;
    if (s.state != TrackingState::following)
        return TempoTrust::none;
    return steady ? TempoTrust::sure : TempoTrust::check;
}

/**
    The drift guard (docs/TODO.md items 4 and 118): with the part playing, the
    red held for kGuardEnterSec without a break silences it; it comes back on
    the first bar line after kGuardLeaveSec out of the red. Simulated on the
    bench before it was written, then run: silent for 7.0% of the playing time
    (MIXER -12 dB: 5.3%), and the part was in time for only 18% (20%) of that;
    1.4% (0.9%) of the in-time playing is lost; one stop every ~2 (~3) minutes.
    The red is contiguous on the bench - a leaky count gave exactly what an
    unbroken run gives - so the plain run is the rule.
*/
constexpr double kGuardEnterSec = 3.0;
constexpr double kGuardLeaveSec = 1.0;

struct EngineSettings
{
    std::atomic<float> masterVolume    { 0.90f };
    /** Independent output level for each instrument, not a balance: both can
        be loud, both can be silent, or anywhere between. */
    std::atomic<float> shakerVolume    { 1.00f };
    std::atomic<float> congaVolume     { 1.00f };
    std::atomic<float> clapVolume      { 1.00f };
    std::atomic<float> cembaloVolume   { 1.00f };
    /** Linear gain on the mixed input, before leak subtraction and makeup.
        0 silences the tracker; 2 is +6 dB. Does not touch the output. */
    std::atomic<float> inputGain       { 1.00f };
    std::atomic<float> reverbAmount    { 0.30f };
    // A percussionist is not on the grid and is not evenly loud. 0 is a
    // sequencer; the default is a player who is not trying to be one.
    std::atomic<float> humanization    { 0.35f };
    std::atomic<float> swing           { 0.00f };
    std::atomic<float> intensity       { 0.50f };
    std::atomic<int>   followStrength  { static_cast<int> (FollowStrength::high) };
    std::atomic<int>   subdivision     { static_cast<int> (Subdivision::eighth) };
    // Half or double the tempo the analysis found, when the listener disagrees
    // with it. -1 = half, 0 = as measured, +1 = double. Not a preference the app
    // can guess, and not for want of trying: a straight groove at 50 BPM and a
    // half-time one at 100 are the *same sound*, so no measurement on the audio
    // can choose between them - only the player can. Measured and written up in
    // docs/HANDOFF_OCTAVE_50BPM.md.
    std::atomic<int>   tempoOctave     { 0 };
    // And whether the app picks it. On by default: the choice the analysis
    // cannot make is at least bounded - the pulse a part is played on belongs
    // inside the range a percussionist counts in - and a rule that keeps it
    // there is better than leaving every track that reads at the wrong level
    // waiting for a tap. A tap on the halve or double button takes it back.
    std::atomic<bool>  tempoOctaveAuto { true };
    std::atomic<bool>  shakerEnabled   { true };
    std::atomic<bool>  congasEnabled   { true };
    // Occasional extra sixteenths (or eighths, on a quarter grid) on top of
    // the chosen subdivision. Off by default: the 1/4 / 1/8 / 1/16 buttons
    // stay exact grids, and NATURALE is a separate choice. See docs/TODO.md
    // item 11.
    std::atomic<bool>  shakerNatural   { false };
    // START SUBITO (SETUP, TEMPO card). On: START plays as soon as the analysis
    // has a grid, skipping the proofs that somebody is playing (an input that
    // went from quiet to loud, a heavy enough low end, a lock held on a line
    // feed) and the wait for the comb to agree. Off by default: those proofs
    // are what stops the part playing to an empty room or entering an intro
    // on a tempo the song does not have (docs/TODO.md items 29, 87, 88).
    std::atomic<bool>  startImmediately { false };
    // PAUSA SE FUORI (SETUP, TEMPO card): the drift guard, kGuardEnterSec above.
    // On by default - a wrong part is worse than a gap. Not in FISSO, where the
    // tempo is the listener's and the red describes the analysis, not the clock.
    std::atomic<bool>  driftGuard      { true };
    // Two more voices, each its own enable and volume - see item 10 in
    // docs/TODO.md. Off by default: turning either on is a choice, not a
    // change to how the app already sounds on upgrade.
    std::atomic<bool>  cembaloEnabled  { false };
    std::atomic<bool>  clapEnabled     { false };
    // Sample family each FEEL slot plays. The groove still writes the same
    // strokes; PercussionEngine remaps them onto this bank. Audio thread
    // reads the atomics; UI writes them from the hold popup. Persisted in
    // the same PropertiesFile as the other FEEL choices.
    std::atomic<int>   shakerSound     { static_cast<int> (KitSound::shaker) };
    std::atomic<int>   congaSound      { static_cast<int> (KitSound::congas) };
    std::atomic<int>   cembaloSound    { static_cast<int> (KitSound::cembalo) };
    std::atomic<int>   clapSound       { static_cast<int> (KitSound::clap) };
    // Whether the part follows the band's dynamics: quieter and thinner when
    // the band comes down, silent in a passage that does not want it. On by
    // default - it is the difference between a part that is correct and a
    // player who is listening - and switchable, because a fixed part is what
    // some jobs want. See Percussion/BandDynamics.h.
    std::atomic<bool>  dynamicsFollow  { true };
    // DANCE is the default figure at the percussionist's request (2026-09-28).
    std::atomic<int>   grooveStyle     { static_cast<int> (GrooveStyle::dance) };
    // Let the music choose the part. Off by default: measured at 3 cases in 9
    // against material whose style is known, which is no better than always
    // guessing the same style. See docs/AUDIO_ENGINE.md.
    std::atomic<bool>  grooveAuto      { false };
    // Quarters to the bar (METRO): 4 or 3. The clock, the one's votes and the
    // part all count in it; 4 is the app as it always was. In 3/4 the part is
    // `grooveStyle3`, the automatic chooser is off and there is no clap.
    std::atomic<int>   beatsPerBar     { 4 };
    std::atomic<int>   grooveStyle3    { static_cast<int> (GrooveStyle3::waltz) };
    // Counter, not a position: every increment moves the bar on by one beat.
    // Where beat one is cannot be read reliably from what the network gives us
    // - see docs/STATUS.md - so the listener gets to say, and saying it has to
    // be one tap however wrong the analysis currently is.
    std::atomic<int>   barNudge        { 0 };
    // The button "L'1 è QUI" declares the one *here*: this instant is beat
    // zero, even if the clock was sitting on the AND. A one-shot counter
    // rather than a nudge: each press snaps the quarter, re-anchors the
    // decoder origin, then locks.
    std::atomic<int>   barDeclare      { 0 };
    // And having said it, it stays said. The automatic alignment is a vote over
    // what the network calls a downbeat, and where the network is no better
    // than a coin - a microphone in a room, measured - that vote would move a
    // bar the listener has just placed by hand. Locked, nothing moves the count
    // but the listener: not the vote, not a new song, not a section change.
    //
    // Set by moving the one and by a tap that declares it. Cleared by tapping
    // the on-screen control while it is already lit: that unlocks without
    // rotating again. (It used to take five taps to hand the count back, which
    // read as a button stuck on.) It does not stop the count from *following
    // the grid* when the clock re-places it - that is what keeps a locked bar
    // on the same beat of the song rather than letting it drift a quarter away.
    // See TempoFollower::snapPhase and docs/TODO.md item 13.
    std::atomic<bool>  barLocked       { false };
    // SEGUI (true, default) lets BeatNet / tap-follow / mixer analysis drive
    // the clock. FISSO freezes a BPM and ignores neural tempo updates; tap
    // and the on-screen nudge still write the number. Generation bumps when
    // the listener sets the value so the audio thread can apply it once.
    std::atomic<bool>     tempoFollow  { true };
    std::atomic<float>    userBpm      { 120.0f };
    std::atomic<uint32_t> userBpmGen   { 0 };
    std::atomic<int>   analysisChannel { -1 }; // -1 = mix all
    /** Which input channel carries the kick drum on its own, or -1 for none.
        This is the single most useful thing a digital desk can hand the app
        and the only input it has that is one instrument: it dates the beat to
        the sample instead of to a 20 ms analysis frame, and it says when the
        drummer has stopped instead of leaving that to be inferred from a fit.
        See Tracking/KickOnsetDetector.h. */
    std::atomic<int>   kickChannel     { -1 };
    std::atomic<int>   followSource    { static_cast<int> (FollowSource::kitMic) };
};

inline float wrap01 (float x) noexcept
{
    x -= static_cast<float> (static_cast<int> (x));
    if (x < 0.0f)
        x += 1.0f;
    return x;
}

inline float wrapCentered (float x) noexcept
{
    x = wrap01 (x + 0.5f) - 0.5f;
    return x;
}

inline float clamp01 (float x) noexcept
{
    return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
}

inline const char* followLabel (FollowStrength s) noexcept
{
    switch (s)
    {
        case FollowStrength::low:    return "LOW";
        case FollowStrength::medium: return "MEDIUM";
        case FollowStrength::high:   return "HIGH";
    }
    return "?";
}

} // namespace vp
