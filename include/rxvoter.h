// Receiver voting (FUNC > RECEIVER > VOTE): several receivers hear the same
// net - the radio and UberSDRs - and the one with the best signal-to-noise
// is heard. Pure C++ (no Qt): tests/rxvoter_test.cpp drives it.
//
// Every member's audio arrives at its own delay. The voter lines the members
// up on the slowest one and reads them in step, so a switch from one to
// another repeats or skips nothing: their level envelopes are
// cross-correlated by sample index as received (an offset that stays put,
// whatever the voter does), and each member is read at a common clock S plus
// its offset. S runs just behind the slowest member's newest audio. Per 20 ms frame and member it measures the pitch strength (the
// normalised autocorrelation peak at the lags of a 90-220 Hz voice): about
// S / (S + N) for a voice in noise, unmoved by a receiver's AGC and by
// static crashes, which have no pitch. That gives the activity (a voice is
// there) and the SNR used for the vote.
//
// An over starts when any member hears a voice; DECIDE seconds in, the
// member with the best SNR is heard. Until then the last one plays on. In a
// gap between words (no voice on any receiver for 160 ms) the voter moves to a
// member that has been >= margin dB better for the last window seconds (at most once per minMove seconds).
// The over ends when the member heard has been quiet for HOLD seconds.
// LOCK keeps one member. Simulation and its findings: the VOTE section of
// CLAUDE.md.
//
// OTHER: two or more members whose level envelopes match each other hear the
// same conversation; one with a strong voice of its own that matches none of
// them hears a different one (a distant receiver on a crowded band). Its
// voice reads as a good signal, so it is not picked, starts no over and is
// not waited for in a gap. Without two that agree nobody is judged: a
// station only one receiver hears is still heard. LOCK and the home member
// are never set aside.
//
// MATCH: a member whose audio did not come through ka9q-radio (the radio,
// a KiwiSDR) gets ka9q-radio's own AGC here (linear.c, presets [usb]/[lsb]),
// so a switch to or from an UberSDR does not change the loudness or the
// hiss between words: speech to HEADROOM (-15 dBFS), the gain capped so the
// passband noise stays THRESHOLD (15 dB) under that, rises at 20 dB/s, an
// immediate cut when a 2 ms slice is 3 dB over the headroom. The noise is
// estimated as n0.c does it: the bins under 1.5 x the 10 % quantile of the
// passband's bin energies, bias-corrected, smoothed 0.1 per 20 ms frame. An
// UberSDR's audio already went through that AGC and is left alone.
// An UberSDR does not deliver it at the nominal level (about 5 dB under,
// measured on K3FEF and N2EPE), so the matched members are then trimmed to
// the UberSDRs' own speech level, measured on strong voiced frames (pitch
// strength over 0.9, about 10 dB SNR), within 12 dB and at 1 dB/s.
#ifndef RXVOTER_H
#define RXVOTER_H

#include <cstdint>
#include <string>
#include <vector>
#include "peaklimiter.h"

class RxVoter
{
public:
    struct Settings {
        double decideS = 1.0;     // measured before the first pick of an over
        double holdS = 1.2;       // quiet on the member heard = the over is over
        double marginDb = 3.0;    // a move in an over needs this much better (true dB) ...
        double windowS = 1.0;     // ... over this long (weak signals: kWeakMarginDb over 2 x)
        double minMoveS = 1.5;    // and not sooner than this after the last one
        bool match = true;        // MATCH (see above)
        double goodDb = 20.0;     // GOOD ENOUGH: the home member this good (true dB) is preferred, any member heard is kept until 4 dB under it; 0 = off
        bool band = true;         // every member band-limited to the passband
    };
    struct Stat {
        float snrDb = -99.f;      // the last second's voiced frames; -99 = no voice
        bool voiced = false;      // a voice now
        bool live = false;        // audio arriving
        float delayMs = 0.f;      // held back to line up with the slowest member
        float bufferMs = 0.f;     // buffered beyond that (network jitter)
        double sample = 0.0;      // the member's own sample being read now
        float gainDb = 0.f;       // MATCH gain applied now (0 = none)
        uint32_t realigns = 0;    // its line-up moved by a re-measure (over 40 ms) ...
        float realignMs = 0.f;    // ... the last time by this much (+ = read later)
        uint32_t restarts = 0;    // its stream ran too far behind or ahead and was started over
        uint32_t lostN = 0;       // ... of those, times its audio was lost on the way (not late)
        float lostMs = 0.f;       // how much the last time
        uint32_t splices = 0;     // heard: corrections made as a jump in a pause
        bool other = false;       // OTHER: it hears a different conversation from the others, not picked
        bool late = false;        // LATE: far behind the others and not heard lately, not waited for
        float lateMs = 0.f;       // how far behind the others it arrives (when late)
        float stallMs = 0.f;      // STALLS: its stream keeps stopping and bursting back, the worst stall (0 = not); it loses the vote while dry, nobody waits for it
        uint32_t lateChanges = 0; // times it stopped or started being waited for
        float levelDb = -99.f;    // its speech level as heard (after MATCH and LEVEL), dBFS; -99 = not measured yet
        bool levelSet = false;    // LEVEL has brought it to the fixed level at least once
        float floorDb = -99.f;    // its noise floor as heard, dBFS
        float eqDb = 0.f;         // its tone balance: a high shelf at 1 kHz bringing it to the home's (R8)
        float tuneHz = 0.f;       // its voice sits this far above the home's (a tuning offset; valid when tuneKnown)
        bool tuneKnown = false;
    };
    struct Pick {
        int member = -1;          // chosen for the over (or moved to)
        float snrDb = 0.f;
        int next = -1;            // the runner-up
        float nextDb = 0.f;
        bool moved = false;       // a move within an over, not the over's first pick
        bool good = false;        // the home member, kept by GOOD ENOUGH
        float goodDb = 0.f;       // ... on its SNR over the over so far (up to 8 s), what GOOD ENOUGH goes by
        uint64_t frame = 0;       // when (20 ms frames since start)
        float joinMs = 0.f;       // the one left was this far off S (+ = ahead): the clock moved by it to join
    };

    explicit RxVoter(int rate);

    void setMembers(int n);                 // drops all buffered audio
    // One member more (its number), one less (those after it move down a
    // place): the others keep their audio and line-up.
    int addMember();
    void removeMember(int member);
    int members() const { return int(m_.size()); }
    void setSettings(const Settings &s) { set_ = s; }
    const Settings &settings() const { return set_; }
    void setLock(int member);               // -1 = vote
    // Voting held (CW, a data mode: the voice measure means nothing there):
    // the home member stays, or LOCK's; without a home the one heard. A
    // member whose audio stops is still replaced.
    void setHold(bool on) { hold_ = on; }
    // GOOD ENOUGH: the home member (the radio) is heard whenever its SNR is
    // at least goodDb; the others are voted only for a signal under that.
    void setHome(int member) { home_ = member; }
    // TRIM: added to a member's SNR wherever members are compared, for one
    // that sounds better or worse than it reads. Stat and Pick give the
    // SNR as measured.
    void setTrim(int member, double db) { if (member >= 0 && member < members()) m_[size_t(member)].bias = float(db); }
    // How far (dB) a member's own speech level, before MATCH, is under the
    // level MATCH and LEVEL bring it to (the UberSDRs', else MATCH's
    // -15 dBFS): what its source's gain should change by so the voter has
    // little to correct. False until 5 s of its strong voiced frames.
    bool levelGap(int member, double &db) const;
    // Forget a member's measured speech level (its source's gain changed).
    void resetRawLevel(int member) { if (member >= 0 && member < members()) { m_[size_t(member)].rawN = 0; } }
    // MATCH applies to this member (its audio has no ka9q-radio AGC).
    void setNeedsMatch(int member, bool on);
    // The receive passband in Hz as given to the receivers (negative = below
    // the carrier): the bins MATCH estimates the noise on. Under 1 kHz wide
    // (CW) MATCH stands aside.
    void setPassband(double loHz, double hiHz);
    int lock() const { return lock_; }
    // While transmitting every receiver hears this station: no over starts
    // and the one under way ends, so the next station's over is voted afresh.
    void setPaused(bool p) { paused_ = p; }

    // Audio of one member, as it arrives (mono int16 at the voter's rate).
    void push(int member, const int16_t *pcm, int n);
    // A member's stream restarted (reconnect): forget what it had.
    void reset(int member);
    // The next n samples heard, paced by the caller's clock.
    void pull(int16_t *out, int n);
    // The last pull was digital silence before the volume (AF 0 is not).
    bool silent() const { return silent_; }

    int heard() const { return heard_; }
    // The voter's clock and each member's read position, for a log line when
    // the vote puts out digital silence while its members have audio.
    std::string debugState() const;
    bool overActive() const { return over_; }
    Stat stat(int member) const;
    Pick lastPick() const { return pick_; }
    uint64_t frames() const { return frame_; }
    uint64_t moves() const { return moves_; }
    uint32_t fineOk() const { return fineOk_; }         // fine line-ups taken ...
    uint32_t fineTried() const { return fineTried_; }   // ... of those tried
    float fineResidMs() const { return fineResidMs_; }  // the last one's move off the coarse place
    uint64_t failovers() const { return failovers_; }
    uint64_t sharedStalls() const { return sharedStalls_; }   // gaps two members had at once (a shared cause), not counted as stalls
    void resetTune(int member);                           // its tuning was moved: measure afresh   // moves off a member heard that ran dry
    // The receivers were tuned to another frequency: what they heard there
    // says nothing about who hears the same conversation here (OTHER).
    void newFrequency();
    // The volume (linear, 1 = the level every member is brought to, 0 =
    // silent): AF while voting. Applied after the vote, so it never changes
    // the pick or what the members are compared at.
    void setVolume(double v) { volTarget_ = v < 0.0 ? 0.0 : (v > 4.0 ? 4.0 : v); }

    // The SNR (dB) a pitch strength h = S / (S + N) stands for.
    static float snrFromHarm(float h);
    static constexpr float kVoiceOn = 0.55f;   // h above this in a frame = voiced

private:
    struct Member {
        std::vector<int16_t> ring;
        uint64_t recv = 0;          // samples pushed
        double pos = 0.0;           // read position (sample index, fractional)
        double D = 0.0;             // pos follows S + D
        bool started = false;       // has audio and a read position
        bool aligned = false;       // D measured against the others
        bool jumpSeen = false;      // a re-measure put D elsewhere: applied once confirmed
        double jumpD = 0.0;
        int jumpCount = 0;          // measurements in a row that found jumpD
        uint64_t breakAt = 0;       // frame of its last break: started over, or 100 ms without audio
        double bigFrom = -1e18;     // D against the reference before its last big jump (the undo)
        uint32_t realigns = 0, restarts = 0;
        float realignMs = 0.f;
        bool shortRead = false;     // this frame ran dry
        // The member heard is never read more than 0.3 % fast or slow (a
        // pitch change): a larger correction is one splice, crossfaded over
        // 10 ms, in a pause - this frame's energy against the noise floor.
        double eAcc = 0.0;          // read energy this frame
        double floorE = -1.0;       // noise floor (frame energy), < 0 = none yet
        int lowFrames = 0;          // frames in a row within 3 dB of it
        double splicePos = 0.0;     // the old read position, faded out
        int spliceLeft = 0, spliceLen = 0;
        uint32_t splices = 0;
        int underrunFrames = 0;     // frames in a row read short
        int fullFrames = 0;         // frames in a row read whole
        uint64_t lastPushFrame = 0;
        // LATE: a member arriving well after all the others, and not heard
        // lately, is not waited for (parked): S follows the others, and it
        // is read at S + Dp, its own steady margin - scored, never picked -
        // until it is the best or catches up; then S steps back to it at
        // once (the one heard splices in its next pause).
        bool parked = false;
        double Dp = 0.0;
        // OTHER: how well its level envelope matches each member's (0-1,
        // smoothed; < 0 = not measured), and until when it is taken to hear
        // another conversation (frame, 0 = not).
        std::vector<float> agree;
        uint64_t otherTill = 0;
        float bias = 0.f;           // TRIM, dB
        bool wanted = false;        // brought back as the over's best: moved to at the next gap
        uint64_t heardAt = 0;       // the last frame it was heard (or it started)
        uint64_t leftAt = 0;        // the frame the vote left it (0 = not yet)
        uint64_t unparkAt = 0;      // the last frame it was waited for again
        // STALLS: a stream that stops and bursts back in again and again
        // (a KiwiSDR on a busy link): how long its worst one was (samples,
        // with room to spare), when the last came and how many in a row.
        double stallSz = 0.0;
        uint64_t stallAt = 0;
        uint64_t lostChkAt = 0;     // read dry with audio arriving since this frame (0 = not)
        double lostDepth = 0.0;     // ... how far dry it was then
        uint32_t lostN = 0;         // times its audio was found lost and it was started over
        float lostMs = 0.f;         // ... how much the last time
        int stallN = 0;
        // Its last gap in arrival (frames from / to) and whether it was
        // counted: a gap another member had at the same time is the
        // path or relay they share, not this receiver, and is not a stall.
        uint64_t gapFrom = 0, gapTo = 0;
        bool gapCounted = false;
        double calmRef = -1e18;    // its depth over the last period without a stall, + S's corrections + D then
        double arrMax[4] = {-1e18, -1e18, -1e18, -1e18};   // received beyond the frames so far, most per period (this one first)
        double vminCur = 1e18;      // its newest audio beyond S + D, least this period (S cancels out)
        double lateBy = 0.0;        // how far behind the others it was (samples)
        uint32_t lateChanges = 0;
        // depth bookkeeping (samples buffered beyond the reader), per period
        double minCur = 1e18, minPrev = 1e18, sumDepth = 0.0, avgDepth = 0.0;
        int nDepth = 0, nDepthPrev = 0;
        // arrival-domain level per 20 ms block of received samples
        std::vector<float> blk;     // ring of histB_
        double blkAcc = 0.0;
        int blkCnt = 0;
        // R8: spectra of strong voiced frames against the home member's
        std::vector<float> sring;   // the last kSpecN analysis samples
        size_t sPos = 0;
        std::vector<float> spec;    // this frame's log power spectrum (empty = none)
        std::vector<double> xc;     // summed cross-correlation with the home's, by bin lag
        int xcN = 0;
        double loI = 0, hiI = 0, loR = 0, hiR = 0;   // band energies, its own / the home's, same frames
        int eqN = 0;
        double eqDb = 0.0;          // its high shelf at 1 kHz (+ = treble raised)
        double shc[5] = {1, 0, 0, 0, 0};
        double shz[2] = {0, 0};
        PeakLimiter lim;            // after LEVEL (every member, so all are as late)
        bool trimSettled = false;   // LEVEL got there once
        double shDb = 1e9;          // the gain shc was built for
        float tuneHz = 0.f;         // its audio sits this far above the home's (+ = tuned low)
        bool tuneKnown = false;
        // ... and per 1 ms, for the fine line-up (R4)
        std::vector<float> fin;     // ring of histF_
        double finAcc = 0.0;
        int finCnt = 0;
        // analysis of what is read, at the decimated rate
        double decAcc = 0.0;
        int decCnt = 0;
        std::vector<float> win;     // the last aWin_ decimated samples
        std::vector<float> pend;    // decimated this frame
        std::vector<float> h;       // pitch strength per frame (ring of hist_)
        std::vector<uint8_t> v;     // voiced per frame (ring of hist_)
        bool act = false;
        // MATCH
        bool needsMatch = false;
        double g = 1.0;             // gain now
        double gStep = 1.0;         // per sample, this frame
        double gTo = 0.0;           // a cut on its way down stops here (0 = none)
        double n2 = -1.0;           // smoothed noise power in the passband; < 0 = none yet
        double sliceAcc = 0.0, peak2 = 0.0;
        int sliceCnt = 0;
        // Every member is heard one frame late, so a frame's gain is set from
        // the frame itself (linear.c works on the block it outputs).
        std::vector<int16_t> dly;
        // LEVEL: speech level on strong voiced frames (dBFS, before the
        // trim), and the trim taking a matched member to the UberSDRs'.
        double outAcc = 0.0;        // this frame's output energy
        float hPrev = 0.f;          // pitch strength of the frame now heard
        double lvlDb = 0.0;
        int lvlN = 0;
        double trimDb = 0.0;
        // levelGap: the member's own speech level as it arrives (before the
        // band filter, MATCH and LEVEL), on the same strong voiced frames.
        double rawDb = 0.0;
        int rawN = 0;
        // the common passband: two high-pass and four low-pass biquads
        double bz[6][2] = {};
    };

    int keep() const;                    // the member to stay on (LOCK, hold), -1 = vote
    void read(int member, double sEnd, int16_t *out, int n);
    void feedAnalysis(Member &m, const int16_t *x, int n);
    void endFrame();
    void period();
    float pitchStrength(const std::vector<float> &x) const;
    float snrOver(int member, int frames) const;
    bool live(int member) const;
    bool stalling(int member) const;
    bool feeding(int member) const;
    bool pickable(int member) const;
    bool other(int member) const;        // hears another conversation (never the home or LOCK's)
    float envelopeMatch(int a, int b) const;
    void judgeOthers();
    bool heardClear() const;             // the member heard is GOOD ENOUGH: kept
    bool mayReturn(int b, const std::vector<float> &sc, const std::vector<float> &est) const;   // not back to the one just left
    bool levelReady(int member) const;   // its level/noise has settled enough to switch to without an audible hiss step
    bool clearlyBetter(int b, int than, const std::vector<float> &sc, const std::vector<float> &sc2, const std::vector<float> &est) const;
    void unpark(int member);
    bool quietFor(int member, int frames) const;
    int voicedIn(int member, int frames) const;
    float ranked(int member, int frames) const;   // snrOver with its TRIM: what members are compared at
    void moveTo(int member, bool withinOver, const std::vector<float> &est);
    double joinJump(int member) const;
    void align(int member, int ref);
    void restart(Member &m);
    void matchFrame(Member &m);
    void matchApply(Member &m, int16_t *x, int n, int at);
    void levelApply(Member &m, int16_t *x, int n);
    void levelFrame(Member &m, bool ok);
    void buildDft();
    void buildBand();
    void bandApply(Member &m, int16_t *x, int n);
    std::vector<float> scores(const std::vector<float> &est) const;

    int rate_;
    int dec_;                       // decimation to ~8 kHz for the analysis
    double ar_;                     // analysis rate
    int hop_;                       // samples per 20 ms frame
    int aWin_;                      // 32 ms analysis window, decimated samples
    int lagMin_, lagMax_;
    int cap_;                       // ring size per member
    int hist_;                      // frames of history kept (8 s)
    int histB_;                     // arrival blocks kept (16 s)
    int fineN_ = 1;                 // samples per fine block (1 ms)
    int histF_ = 1;                 // fine blocks kept (16 s)
    void alignFine(int idx, int ref, double &want);
    void specFrame(Member &m);
    void specPair(int ref);
    void specPeriod();
    void eqApply(Member &m, int16_t *x, int n);
    uint32_t fineOk_ = 0, fineTried_ = 0;
    float fineResidMs_ = 0.f;
    double margin_;                 // minimum depth kept for network jitter
    Settings set_;
    std::vector<Member> m_;
    std::vector<std::vector<int16_t>> tmp_;
    double S_ = 0.0;                // the common read clock
    double sCorr_ = 0.0;            // still to slew S by
    bool bigBack_ = false;          // the last period asked for a big step back too
    void noteStall(Member &m, double size);
    bool arrivedLate(const Member &m) const;
    void noteGap(Member &m, uint64_t from, double size);
    double sOff() const { return S_ - double(frame_) * hop_ - posInFrame_; }   // S's corrections so far
    bool quietCatch_ = false;       // S jumped ahead: the one heard catches up in quiet audio only
    uint64_t lineupAt_ = 0;         // a member was last lined up for the first time
    int posInFrame_ = 0;
    uint64_t frame_ = 0;
    int heard_ = -1;
    int lock_ = -1;
    bool hold_ = false;
    bool silent_ = false;
    int home_ = -1;
    PeakLimiter lim_;           // the output's
    double vol_ = 1.0;          // the volume now (glides to volTarget_)
    double volTarget_ = 1.0;    // setVolume
    // The home's SNR over the over so far (GOOD ENOUGH): worked out when a
    // ranking needs it, at most once a frame (it sorts the over's history).
    mutable float homeEst_ = -99.f;
    mutable uint64_t homeEstAt_ = ~uint64_t(0);
    int homeWin_ = 50;              // its window, as the frame began (endFrame)
    float homeEst() const;
    mutable float heardEst_ = -99.f;        // the same for the member heard, its last 2 s (heardClear)
    mutable uint64_t heardEstAt_ = ~uint64_t(0);
    mutable int heardEstOf_ = -1;
    bool over_ = false;
    bool pending_ = false;
    bool paused_ = false;
    uint64_t tunedAt_ = 0;      // newFrequency
    uint64_t pausedAt_ = 0;     // the last frame pulled while paused (transmitting)
    bool pausedSeen_ = false;
    uint64_t overStart_ = 0, decideAt_ = 0, lastMove_ = 0;
    uint64_t overEnd_ = 0;          // frame the last over ended, 0 = none to resume
    int quiet_ = 0;
    int xfFrom_ = -1;
    int xfLeft_ = 0;
    int xfLen_ = 0;
    bool xfPow_ = false;           // equal-power (a glide in a pause)
    Pick pick_;
    uint64_t moves_ = 0;
    uint64_t failovers_ = 0;
    uint64_t sharedStalls_ = 0;
    // MATCH: a DFT over the passband bins of the analysis window
    double passLo_ = 300.0, passHi_ = 2700.0;
    bool dftDirty_ = true;
    int dftN_ = 0;
    std::vector<float> dftCos_, dftSin_;    // [bin][sample], window applied
    int dftBins_ = 0;
    double dftK_ = 0.0;                     // bin energy -> signal power
    std::vector<float> dftE_;
    // the common passband filter (RBJ biquads, transposed direct form II)
    bool bandDirty_ = true, bandOn_ = false;
    double bq_[6][5] = {};                  // b0 b1 b2 a1 a2
};

#endif
