# realtime-tempo reference — State machine, entry gates, background audio

Moved verbatim from SKILL.md section 6 on 2026-10-07. Chronological log: newest entries are often at the top of a section, older ones further down; grep for the symbol you are touching. When you change a decision, update the entry that justified it.

## Recent harmonic recovery (TODO174)

Only after the full sweep fails phase confidence, check the last eight
changes for six prominent consecutive bars. Weak extra events cannot renew
the fit. Use the two-bar expiry only for trusted periods. A provisional
fast subdivision otherwise deletes slow evidence between chord changes.
The isolated 52 BPM probe now resolves at 51.093 s. All four live files
remain trace-identical in both direct modes. This fallback does not correct
a valid but mistaken neural estimate.

## Early harmonic entry (TODO173)

Before the normal eight-change sweep, six consecutive changes can establish
a bar if every residual is within 2% of its fitted duration. Check again at
seven and eight. This assumes one change per four quarters. Neural priority
and speaker exclusion remain. The articulated audio probe enters at 18.571 s
instead of 23.365 s, still outside the eight-beat goal.

## Replacement grid before the first interval fit (TODO172)

A valid replacement grid can have zero fitCoverage. For an automatic player
load, fall through to ordinary proof in that case. The resync shortcut could
latch double time for a whole recording (1.82% to 91.95% correct after the fix).
On silent first entry only, a same-level comb can confirm a tempo far from
the follower's provisional glide. Octave-equivalent agreement is insufficient
for that snap. Track first signal separately from first correct BPM. The demo
signal moved from 4.26 to 6.42 s even though the early estimate was correct.

## Output must not grant a bad entry the established-part grace (TODO164)

The drift guard's3s grace is for an established part. A first judged-red entry
must remain silent immediately; otherwise an unproved grid sounds for3s before
being silenced. Keep the latch across brief tracker waiting states and reset
its recovery timer; a return to waiting is not permission to revive old notes.
Explicit STOP/reset clear it, and explicit tempo/START SUBITO retain their
entry choices. Recovery still needs1s out of red and a bar boundary; the40ms
fade is unchanged. This is output-only: keep the nominal tracker/control bus
and AI sounding policy stable. See VirtualPercussionEngine::updateDriftGuard.

The new actual-output probe reproduces the reported PLAY→immediate START on
Una canzone per te at both rates and six START delays.12 paired trials remove
all initial false notes (actual output peak0 for first20s), while the first
correct-BPM entrance stays where it was; its intro phase remains inaccurate. The legacy `.pul` `suona` is
nominal and truth score omits20s: neither alone can judge audible startup.
Six deterministic guard fixtures cover both rates and64/256/1024 buffers;
no musical threshold was added or relaxed. TODO164 closes797/0 and325 paired
probes with zero regression gates;52 audible pairs remove38 red openings to0.
Nominal control generation AND its original guard fade must stay independent
of the actual early veto; changing either lost three files in rejected trials.
The tonal intro still has a displaced quarter grid; see verification.md.

TODO180 (2026-12-18): after actual percussion output, direct AUTO only,
the heard guard can spend up to four additional red quarters after 3 s
while the fresh neural estimate, comb, phase and clock still agree.
Measure age against samples fed, not just a moving publication index.
Keep the nominal guard's schedule; while it remains latched a momentary
green reading cannot renew the grace. Render if either path needs it and
keep the echo reference post-gain. Never use this to open or reopen:
releasing on a quarter instead of a bar was measured >400 ms out on a live
take. Against 179, 90/102 pairs identical, 12 only change `protetto` in
the pulse trace. 42/47 regained quarters within 4%, none lost, first
signal unchanged. No phase improvement claimed. See TODO180.

## START after PLAY and explicit source replacement (2026-10-26, TODO163)

`heldBpm` may be a provisional reading, not a proven lock. START must not
promote a currently valid, unresolved AUTO half-level directly to FOLLOWING:
it would mark the part sounding and freeze the wrong octave before the
existing `HalfLevelCheck` can decide. Preserve existing explicit ownership
(TAP/FISSO/START SUBITO), proven resume, and the ordinary warm path where no
current neural hypothesis can pose that level question.

An explicit `dropQueued` source replacement latches `newFileEntryPending`;
the first new grid still supplies a target, but must clear
`holdEntryForLevel(0)` before its shortcut to FOLLOWING. The zero adds no
fictitious audio time. A regular pause/intro epoch keeps its measured legacy
recovery. Proven FOLLOWING clears the latch; reset clears it too. No title,
new musical threshold, timeout, or automatic octave shift under a sounding part.

Both12-case lifecycle matrices use PLAY then START at3/7s, MIXER/BRANO and
actual Lagrange44.1→48k player conversion. One includes explicit load before
PLAY.24 pairs: no formerly correct beat/downbeat lost or common-correct phase
regression over1ms. Everytime BRANO0→99.101796% correct tempo; MIXER99.109792%
unchanged with common p90 phase34.535→30.223ms. New live material gains5 correct
beats on MIXER in each lifecycle (different START delay); the new intro is
unchanged. Physical FULL playback reads123BPM; user confirms speed/entrance.
The heard stricter variant and accepted narrower one have bit-identical
Everytime traces in all four matching resampled/delayed cases.

Rejected: making every provisional START wait, or making every new grid
re-earn full entry proof. The latter loses MIXER VIVERE85→0% and33 bank gates;
the former loses correct beats on a new intro and a fresh BRANO excerpt.
Even limiting full proof to explicit files costs the intro. Keep the existing
half-level domain; do not resurrect those broader waits as a universal fix.

## First entry waits while the tempo may be half the pulse (2026-10-22, docs/TODO.md item 147)

`BeatTracker::holdEntryForLevel`, called once an entry is otherwise ready
(after the settled confidence below): the decoder publishes
`BeatHypothesis::halfBeatContrast` - `TempoEstimator::beatPhaseFor (bpm)`'s
contrast, how high the folded activation stands half a beat from its peak,
only with >= 4 s of comb evidence. Across every logged second of the bench and
40 unseen songs, three modes: at the pulse median 0.01 (p90 0.31), at half
the pulse median 0.86 (p25 0.71), at double 0.02 (blind: the 50/100 case).
`HalfLevelCheck` (Core/Types.h) smooths it over 1 s, waits while it is unknown
or > 0.70, doubles AUTO once after 3 s high on one tempo (+-4%), and gives up
after 8 s. Only the first entry after STOP / a new epoch (`! hadPlayed`), only
under AUTO, only when the double is <= `kOctaveTooFast`, same exemptions as
`entryConfExempt`. Why the half side works and the double does not: the
fine-tuned network is near zero half a beat off on most songs, so a tempo at
half shows its missing beats as half-beats; at double nothing is missing.
Where it came from: unseen funk at 118-126 acquired on a two-beat interval
(`tryFastAcquire`'s "below 90 BPM the interval is the only fact" rule
re-anchored an HMM that said 125 with margin 8), entering before the comb had
spoken. Measured: right tempo MIXER 79.6 -> 81.3, BRANO 72.2 -> 74.4, IPAD
73.1 -> 75.7, both halves, no file worse, bench `cmp` and first four strokes
unchanged; EVERYTIME in ~4 s later. Rejected the same day: resetting the
entry waits on a cold epoch (one file), refusing the slow interval when the
HMM names exactly its double with a peak mid-interval (11/15 acquisitions
right, but only 1-2 songs change), the raw comb before entry (too weak).

## Entry waits for a settled confidence (2026-10-21, docs/TODO.md item 129)

`BeatTracker::updateState`, listening: on top of every other entry condition
the smoothed confidence must have stayed >= `kEntryConfSettled` (0.60) for
`kEntryConfHoldSec` (4 s), or everything else must have been ready for
`kEntryConfWaitSec` (6 s; that wait advances only while the rest holds, so on
songs where the decoder changes its mind it can reach 15-21 s). Why: the
confidence before the entry separates good entries from bad ones (AUC 0.80 /
0.83 on its 3 s minimum, BRANO / MIXER), and the part came in on the first
block over 0.22. Measured (`scripts/analysis/entry_start.py BASE TAG`, `HALF=A|B`, `V=1`: fixed 25 s window from
today's entry, a beat bad only while the part sounds): first four strokes
right 26 -> 36 / 33 -> 36; wrong played seconds 505 -> 322 / 347 -> 288; of the
seconds no longer played 85% / 74% were wrong. Both halves of the titles.
Whole songs MIXER 85.7 -> 86.2% right; BRANO 81.7 -> 80.2%, all VIVERE 48k
flipping octave (the split song). Rejected the same day: entering only once the
clock has reached its target (+2 entries, FLAMINGO 1200 MIXER -5 points), a
20 s comb wait (only DEJAVU better, GARDEN 1500 worse), and a hard 6 s cap on
this rule (378 wrong seconds instead of 322). Exempt like the comb gate
(`entryConfExempt`): TAP, a tempo set by hand, follow off, harmony,
START immediately - a tempo somebody gave the app is not waiting on the network.


## 6. State machine

**Harmonic source integration (2026-09-08).** Direct mode can now acquire and
enter from a fresh harmonic phase, not just set a target BPM while the state
machine waits forever for neural beats. `HarmonicTempo` is prepared at the
device rate, reset with the session/input epoch, and expires after two bars
(maximum 12 s). Phase is the circular mean of chord dates at the selected bar
period; readiness requires eight changes and coherence >=0.80. Its predicted
quarters never count as independent observations for fast recovery or neural
downbeat votes. A valid neural tempo takes priority; the acoustic fallback stays
disabled. `VPTests --harmonic-entry` passes at 44.1/48k, with six rendered
attacks within 2.59/0.23 ms on **scripted chord dates**. At one chord per bar,
entry costs 18.79 s: this does not prove a two-bar acquisition without drums.

**Actual detector audio gate (2026-09-08, incomplete).** `VPTests
--harmonic-audio` now renders music-only SongStems (100 BPM, 48k, 256 frames,
36 s, seed 42) through HarmonicChange -> BeatTracker -> PercussionEngine.
No scripted chord dates, neural worker, bus conditioning or room. Production
now suppresses detector publications during the same four-second reference
warm-up that VPSing historically performed only in its probe; startup events no
longer seed the tempo. Source selection no longer duplicates `phaseValid()`
with the slow tonal-share meter: eight fresh changes and coherence >=0.80 are
the source guard, while tonal share still guards bar rotation and neural tempo
still wins immediately. Without pad this yields 99.917 BPM, entry at 23.371 s,
and eight rendered attacks within 18.17 ms (clock pulses within 22.27 ms). It
still FAILS the 4.8 s target. With pad, 34 changes never produce valid phase
(final coherence 0.355), so it correctly emits nothing but still FAILS the
recognisable-pulse product case. Negative controls pass: drums alone produce
seven changes but no phase/BPM; a loud held chord is tonal (share 0.814) but
produces zero changes and no BPM. Absent phase/clock/attack measurements print
-1, not zero error. Keep this gate separate from the passing scripted test.
Two-bar acquisition needs a non-percussive pulse source; chord changes alone
cannot provide eight observations in two bars when harmony moves once per bar.

**Do not implement that source as another onset picker.** The next focused run
fed the same music-only stems through the real BeatNet worker, with every hop
drained: 100 BPM without pad already passes (entry 2.347 s, reading 101.940),
but 52 reads 103.927 with fit 0.003/coverage 0.833 and 168 reads 91.585 with
fit 0.093/coverage 0.909. Those are coherent octave interpretations, not low
confidence. With pad, 52/100/168 read 147.282/60.685/83.565 and all fail.
A trial with only two harmonic changes was reverted: pad transiently read 200
and drums alone reached coherence 1.0. The safe eight-change harmonic reference
eventually reads 168 as 169.492 at 16.427 s, but never validates 52 in the
extended fixture. It cannot meet two bars or safely change level under a part
already playing. The next evidence must be the user's real recording and its
activation dump; if it agrees, the missing component is a model trained for
tonal/no-drum beat and downbeat, not a threshold adjustment. Preserve TAP and
manual octave controls for genuinely ambiguous 52/104 and 84/168 material.

`VPTests --state-timing` checks the four-second low-confidence hold at buffers
64/256/1024: 4.001333/4.005333/4.010667 s. The counter adds actual samples;
the confidence filter also uses elapsed time (old 256/48k response preserved).

```
LISTENING -> LOCKING -> FOLLOWING
FOLLOWING -> LOW_CONFIDENCE -> RECOVERING -> FOLLOWING
```

Analysis runs from launch, always. START arms; entry is quantized (MIXER on the
next reliable downbeat, IPAD on the next reliable beat, because a tablet speaker
does not carry enough bass for trustworthy downbeat votes). STOP mutes and keeps
following.

That rule describes an open foreground audio session. On iOS the target carries
the background-audio entitlement so an armed performance can continue with the
screen locked or another app in front. If the app is backgrounded while STOPped
and its internal track is not playing, `MainComponent::handleAppSuspended`
closes the device and explicitly stops `NeuralBeatTracker`; closing the device
alone is insufficient because `releaseResources()` does not own the worker
(the real-time worker bench measures 110 loop passes per second while active).
Returning to the foreground reopens the device, whose `prepareToPlay()` starts a
fresh analysis session. While an armed performance continues in the background,
the 15 Hz timer remains only for the device watchdog and skips UI repainting.

**First-bar decoder acquisition (measured 2026-09-22; test contract corrected
2026-10-23).** Three causal peaks on a line feed, four through a room, can
establish a decoder grid inside one bar. These numbers measure that grid and
its next projected quarter, not production percussion entry: the confidence
and half-level guards added in items 129/147 still apply. Once all guards
are satisfied, an armed, live input goes directly to FOLLOWING without an
extra 160 ms in LOCKING. Background listening keeps LOCKING's empty-room
observation window. `VPTests --state-timing` checks the two facts separately:

| BPM | line valid / entry / bar | room valid / entry / bar |
|---:|---:|---:|
| 76 | 1.88 / 2.64 / 3.43 s | 2.66 / 3.43 / 3.43 s |
| 100 | 1.44 / 2.01 / 2.61 s | 2.04 / 2.61 / 2.61 s |
| 140 | 1.02 / 1.44 / 1.86 s | 1.46 / 1.86 / 1.86 s |
| 168 | 0.86 / 1.20 / 1.55 s | 1.22 / 1.55 / 1.55 s |

All eight decoder paths can offer a quarter by the first 4/4 boundary. The
state fixture now supplies four seconds of confident observations and a known
pulse level while the comb is absent, proves entry stays blocked, then opens
the comb gate and checks FOLLOWING on that callback. The unarmed control
waits for the same confidence evidence, then reaches LOCKING. Separate tests
measure the real four-second confidence hold and six-ready-second fallback
at buffers 64/256/1024, without bypassing either with an exemption. The fallback
decides on the callback after it accumulates six seconds: 6.001333 / 6.005333 /
6.037333 s; the high-confidence hold is 4.000000 / 4.000000 / 4.010667 s.
New-file entry must also earn that hold afresh. No production timing rule was
changed to make these tests pass.

### Entry candidates rejected (2026-10-25, TODO157)

Parallel confidence/level proofs were tested, then a conservative candidate kept
the original serial wait but cleared high-level proof on missing readiness or
unknown contrast. Both were rejected globally; no title/BPM exception was added.
The parallel candidate improved FLAMINGO2400 MIXER correct tempo 66.67→90.51%
but worsened the one on common-correct beats 90.54→85.14%. The conservative
candidate still lost on held-out FBI I FEEL GOOD MIXER: correct 76.68→75.56%,
worse phase and bar, and less audible coverage. Its MANIAC IPAD gain does not
justify another file losing. `updateState` entry logic and `HalfLevelCheck`
are restored to baseline. No faster entry is claimed.

The final combination changes only motion proof and missing downbeat opinions:
325/325 causal traces are byte-identical to 7cf0307, including entry and output.
See verification.md / TODO157 for tests. Physical iPad listening remains.

TODO176 (2026-12-18): direct-feed SEGUI can use a second HarmonicTempo
when neither the network nor the short chroma reading has a tempo. A
48-hop causal median suppresses passing notes over sustained chords;
subtract its half-window from change dates. Never feed these dates to
bar votes. A reader switch invalidates the beat index and serial baseline,
not the clock. `--harmonic-entry` checks 14.55 s of clock within 4% on a
36 s drum-free 100 BPM pad without a neural estimate. This cannot displace
a valid but wrong neural tempo. See TODO175 for rejected entry policies.

TODO177: `BassLevel` is a pre-entry octave hint, not a source of beat
positions. Five regular alternating bass attacks four neural quarters
apart can halve AUTO; one quarter apart can double it only with sustained
energy in every gap. Do not act on an immature rising fit to halve it.
Gate `canPlay` as well as `holdEntryForLevel`: the worker applies octave
requests asynchronously, including while already FOLLOWING but waiting for
the first quantized beat. Expire the wait in audio time even without a
publication. Compared with 176, 12/60 renderSong clips recover ~527 s at
the right tempo. No change on 18 independent synth clips or eight live
traces. See TODO177 for limitations and rejected variants.

TODO178: cancelling an unconfirmed bass hint must restore the last AUTO
level in the tracker and in the worker request. Test the full timeout with
a live input envelope and no publications. Silent input clears the hint
after 1.5 s, masking failures in the 8 s timeout. A confirmed level survives
clearing the history. All 102 paired runs match the incoming TODO177 traces.

TODO179: only before the first direct AUTO entry, a recent measured slow
level can be recovered when weak passing notes obscure five alternating
bass accents. Require chord changes both on and between accents spanning
at least four slower beats. Compare event ages, since detector histories
reset independently. Reuse the normal level request and acknowledgement.
Two development mixes recover 76.62 s within 4% combined, with later first
signals. The other 100 traces match TODO178, including all live probes.
No evidence yet for corrections to a non-octave neural error.
