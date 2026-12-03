// Glitch Drive - Dub Isotope
//
// A distortion followed by a tempo-synced glitch engine. The audio is cut into
// slices (Size, a note value). At the start of every slice a dice roll (Glitch =
// probability) decides whether that slice plays normally or is replaced by one of
// these events, built from the audio just heard:
//
//   Stutter  the last 1/2, 1/4, 1/8 or 1/16 of a slice repeated (Chaos -> shorter)
//   Reverse  the previous slice played backwards
//   Tape     the previous slice played with a tape-stop slowdown
//   Gate     the live signal chopped on and off
//
// SPDX-License-Identifier: MIT
//
// Signal flow (per channel):
//
//   in -> Low Cut -> Drive + Bias -> shaper (Soft/Hard/Fold/Fuzz) -> DC block -> Tone (12 dB LP)
//      -> [history buffer] -> GLITCH (live <-> event, short crossfades) = wet
//   out = Volume * (dry + (wet - dry) * Mix)
//
// MPC Sample Knob FX:  K1 Drive, K2 Glitch, K3 Mix;  SHIFT: Size, Style, Type.
// The other parameters keep program 0's values there.

#include "mpc_plugin.h"
#include "dsp/math.h"
#include "dsp/onepole.h"
#include "dsp/smoother.h"
#include "dsp/tempo.h"
#include "dsp/noise.h"

#include <cmath>
#include <vector>

using namespace mpc::dsp;

namespace {

// Parameter order is PERMANENT (projects and the Knob FX mapping refer to it).
enum ParamIndex
{
    kVolume = 0,  // dB     output level (parameter 0: harmless, the host nudges it)
    kDrive,       // %      distortion amount (0..36 dB of gain into the shaper)
    kGlitch,      // %      chance that a slice is glitched
    kMix,         // %      dry / wet
    kSize,        // choice slice length as a note value
    kTone,        // Hz     lowpass after the distortion
    kType,        // choice Soft / Hard / Fold / Fuzz
    kStyle,       // choice which glitch events are allowed
    kChaos,       // %      shorter stutters, wilder tape stops
    kLowCut,      // Hz     highpass before the distortion (tighter low end)
    kBias,        // %      asymmetry: adds even harmonics, more "broken" fuzz
    kNumParams
};

enum Style { kMixed = 0, kStutter, kReverse, kTape, kGate };
enum Event { kNone = 0, kEvStutter, kEvReverse, kEvTape, kEvGate };

constexpr int   kHistoryBits = 18;                 // 262144 samples = 5.9 s at 44.1 kHz
constexpr int   kHistorySize = 1 << kHistoryBits;
constexpr int   kHistoryMask = kHistorySize - 1;
constexpr float kMaxSliceSeconds = 2.0f;           // event reads go back up to 2 slices
constexpr int   kEdge = 48;                        // ~1 ms fade at event edges

} // namespace

class GlitchDrive : public mpc::Plugin
{
public:
    GlitchDrive() : mpc::Plugin(makeInfo())
    {
        using namespace mpc;
        addParam(floatParam ("vol",    "Volume",  -24.0f, 6.0f,     0.0f,    "dB", 1));
        addParam(floatParam ("drive",  "Drive",     0.0f, 100.0f,   45.0f,   "%",  0));
        addParam(floatParam ("glitch", "Glitch",    0.0f, 100.0f,   35.0f,   "%",  0));
        addParam(floatParam ("mix",    "Mix",       0.0f, 100.0f,   100.0f,  "%",  0));
        addParam(choiceParam("size",   "Size",    divisionNames(), kDivisionEighth));
        addParam(logParam   ("tone",   "Tone",    500.0f, 16000.0f, 6000.0f, "Hz", 0));
        addParam(choiceParam("type",   "Type",    {"Soft", "Hard", "Fold", "Fuzz"}, 3));
        addParam(choiceParam("style",  "Style",   {"Mixed", "Stutter", "Reverse", "Tape", "Gate"}, 0));
        addParam(floatParam ("chaos",  "Chaos",     0.0f, 100.0f,   50.0f,   "%",  0));
        addParam(logParam   ("lowcut", "Low Cut",  20.0f, 800.0f,   60.0f,   "Hz", 0));
        addParam(floatParam ("bias",   "Bias",      0.0f, 100.0f,   20.0f,   "%",  0));
        if (numParams() != kNumParams) mpc::log("GlitchDrive: parameter count mismatch");

        // Program 0 sets every parameter that has no knob on the MPC Sample.
        //                      Vol   Drv Gli  Mix  Size Tone   Type Sty Cha LowC Bias
        addProgram("Glitch Fuzz",  {0.0f, 45, 35, 100,  7,  6000,  3,  0, 50,  60, 20});
        addProgram("Stutter Box",  {0.0f, 25, 60, 100,  4,  9000,  0,  1, 70,  40,  0});
        addProgram("Broken Tape",  {0.0f, 55, 45, 100, 10,  3500,  0,  3, 40,  80, 30});
        addProgram("Fold Mangler", {-3.0f,70, 40, 100,  7,  8000,  2,  0, 80, 100, 10});
        addProgram("Reverse Grit", {0.0f, 40, 50, 100, 10,  5000,  1,  2, 30,  60, 15});
        addProgram("Gate Crunch",  {0.0f, 60, 55, 100,  4,  7000,  3,  4, 60, 120, 40});
        addProgram("Just Drive",   {0.0f, 50,  0, 100,  7,  6000,  3,  0, 50,  60, 20});
    }

    void prepare(double sampleRate, int /*maxBlockSize*/) override
    {
        sr_ = (float)sampleRate;
        for (int c = 0; c < 2; ++c)
        {
            history_[c].assign((size_t)kHistorySize, 0.0f);   // only allocation in the plugin
            dc_[c].prepare(sampleRate);
        }
        vol_.setTime(20.0f, sampleRate);
        mix_.setTime(20.0f, sampleRate);
        reset();
    }

    void reset() override
    {
        for (int c = 0; c < 2; ++c)
        {
            if (!history_[c].empty()) std::fill(history_[c].begin(), history_[c].end(), 0.0f);
            lowCut_[c].reset(); toneA_[c].reset(); toneB_[c].reset(); dc_[c].reset();
        }
        write_ = 0;
        posInSlice_ = 0;
        event_ = kNone;
        xfade_ = 0.0f;
        gateAmp_ = 1.0f;
        tapeOffset_ = 0.0f;
        vol_.snap(dbToGain(get(kVolume)));
        mix_.snap(get(kMix) * 0.01f);
        gainRamp_.snap(dbToGain(get(kDrive) * 0.01f * 36.0f));
        compRamp_.snap(1.0f / (1.0f + 1.2f * get(kDrive) * 0.01f));
    }

    void process(mpc::ProcessContext& ctx) override
    {
        const int n = ctx.numFrames;
        if (ctx.numOutputs < 1 || n <= 0 || history_[0].empty()) return;

        // ---------------- per block ----------------
        const float lowHz = clamp(get(kLowCut), 10.0f, 0.45f * sr_);
        const float toneHz = clamp(get(kTone), 100.0f, 0.45f * sr_);
        for (int c = 0; c < 2; ++c)
        {
            lowCut_[c].setCutoff(lowHz, sr_);
            toneA_[c].setCutoff(toneHz, sr_);
            toneB_[c].setCutoff(toneHz, sr_);
        }
        const int type = getInt(kType);
        const float bias = get(kBias) * 0.01f * 0.35f;
        vol_.setTarget(dbToGain(get(kVolume)));
        mix_.setTarget(get(kMix) * 0.01f);
        {
            const float d = get(kDrive) * 0.01f;
            gainRamp_.setTarget(dbToGain(d * 36.0f), n);
            compRamp_.setTarget(1.0f / (1.0f + 1.2f * d), n);
        }

        glitchProb_ = get(kGlitch) * 0.01f;
        chaos_ = get(kChaos) * 0.01f;
        style_ = getInt(kStyle);

        const float beats = divisionBeats(getInt(kSize));
        int sliceLen = (int)beatsToSamples(beats, ctx.transport.bpm, sr_);
        sliceLen = clamp(sliceLen, 256, (int)(kMaxSliceSeconds * sr_));
        // Lock to the song grid while the MPC is playing; free-run otherwise.
        if (ctx.transport.playing && ctx.transport.ppqValid)
        {
            const int gridPos = (int)(ppqPhase(ctx.transport.ppqPos, beats) * (float)sliceLen);
            if (std::abs(gridPos - posInSlice_) > 512 && std::abs(gridPos - posInSlice_) < sliceLen - 512)
                posInSlice_ = gridPos;
        }
        if (sliceLen != sliceLen_) { sliceLen_ = sliceLen; if (posInSlice_ >= sliceLen_) posInSlice_ = 0; }

        const float* inL = (ctx.numInputs > 0 && ctx.inputs) ? ctx.inputs[0] : nullptr;
        const float* inR = (ctx.numInputs > 1 && ctx.inputs) ? ctx.inputs[1] : inL;
        float* outL = ctx.outputs[0];
        float* outR = ctx.numOutputs > 1 ? ctx.outputs[1] : nullptr;

        // ---------------- per sample ----------------
        for (int i = 0; i < n; ++i)
        {
            if (posInSlice_ >= sliceLen_) { posInSlice_ = 0; startSlice(); }

            const float dryL = inL ? inL[i] : 0.0f;
            const float dryR = inR ? inR[i] : dryL;
            const float gain = gainRamp_.next();
            const float comp = compRamp_.next();
            const float vol = vol_.process();
            const float mix = mix_.process();

            const float liveL = distort(0, dryL, gain, bias, type) * comp;
            const float liveR = distort(1, dryR, gain, bias, type) * comp;
            history_[0][(size_t)write_] = liveL;
            history_[1][(size_t)write_] = liveR;

            float wetL = liveL, wetR = liveR;
            const float xTarget = (event_ != kNone && event_ != kEvGate) ? 1.0f : 0.0f;
            xfade_ += clamp(xTarget - xfade_, -1.0f / kEdge, 1.0f / kEdge);
            if (event_ == kEvGate)
            {
                const int sub = sliceLen_ / gateDiv_;
                const bool on = sub > 0 ? ((posInSlice_ / sub) & 1) == 0 : true;
                gateAmp_ += ((on ? 1.0f : 0.0f) - gateAmp_) * 0.02f;
            }
            else gateAmp_ += (1.0f - gateAmp_) * 0.02f;

            if (xfade_ > 0.0f)
            {
                float gL, gR;
                readEvent(gL, gR);
                wetL = liveL + (gL - liveL) * xfade_;
                wetR = liveR + (gR - liveR) * xfade_;
            }
            wetL *= gateAmp_;
            wetR *= gateAmp_;

            outL[i] = vol * (dryL + (wetL - dryL) * mix);
            if (outR) outR[i] = vol * (dryR + (wetR - dryR) * mix);

            write_ = (write_ + 1) & kHistoryMask;
            ++posInSlice_;
        }
    }

    bool formatValue(int index, float plain, std::string& out) override
    {
        if (index == kTone || index == kLowCut)
        {
            char buf[24];
            if (plain >= 1000.0f) std::snprintf(buf, sizeof buf, "%.1f kHz", plain / 1000.0f);
            else                  std::snprintf(buf, sizeof buf, "%.0f Hz", plain);
            out = buf;
            return true;
        }
        return false;
    }

private:
    static mpc::PluginInfo makeInfo()
    {
        mpc::PluginInfo info;
        info.name         = "Glitch Drive";
        info.vendor       = "Dub Isotope";                     // must match plugin.json "manufacturer"
        info.uniqueId     = MPC_FOURCC('D', 's', 'J', 'c');     // must match plugin.json "uid"
        info.version      = 1000;
        info.isInstrument = false;
        info.numInputs    = 2;
        info.numOutputs   = 2;
        info.tailSamples  = 1;
        return info;
    }

    float distort(int ch, float x, float gain, float bias, int type)
    {
        x = lowCut_[ch].process(x) * gain + bias;
        float y;
        switch (type)
        {
            case 0:  y = fastTanh(x); break;                                  // Soft
            case 1:  y = clamp(x, -1.0f, 1.0f); break;                         // Hard
            case 2:  { float t = x * 0.25f + 0.25f; t -= std::floor(t);        // Fold (triangle folder)
                       y = 4.0f * std::fabs(t - 0.5f) - 1.0f; break; }
            default: y = x > 0.0f ? fastTanh(1.6f * x)                         // Fuzz (asymmetric)
                                  : 0.6f * fastTanh(x * 1.2f); break;
        }
        y = dc_[ch].process(y);
        return toneB_[ch].process(toneA_[ch].process(y));
    }

    // Decide what the new slice does.
    void startSlice()
    {
        sliceStart_ = write_;
        tapeOffset_ = 0.0f;
        if (glitchProb_ <= 0.0f || rng_.nextFloat() >= glitchProb_) { event_ = kNone; return; }

        int ev;
        switch (style_)
        {
            case kStutter: ev = kEvStutter; break;
            case kReverse: ev = kEvReverse; break;
            case kTape:    ev = kEvTape;    break;
            case kGate:    ev = kEvGate;    break;
            default: { const float r = rng_.nextFloat();
                       ev = r < 0.4f ? kEvStutter : r < 0.6f ? kEvReverse : r < 0.8f ? kEvTape : kEvGate; }
        }
        event_ = ev;

        // Chaos skews the subdivision towards short, buzzy repeats.
        const float r = rng_.nextFloat() * (0.4f + chaos_);
        const int div = r < 0.25f ? 2 : r < 0.55f ? 4 : r < 0.95f ? 8 : 16;
        stutterLen_ = clamp(sliceLen_ / div, 64, sliceLen_);
        gateDiv_ = div * 2;
        tapeCurve_ = 1 + (int)(chaos_ * rng_.nextFloat() * 2.99f);   // 1..3: >1 = stops later, then faster
    }

    // One sample of the current event, from the history buffer (always behind write_).
    void readEvent(float& l, float& r)
    {
        const int pos = posInSlice_;
        const int L = sliceLen_;
        float env = 1.0f;
        int idx = 0;
        switch (event_)
        {
            case kEvStutter:
            {
                const int k = pos % stutterLen_;
                idx = sliceStart_ - stutterLen_ + k;
                env = edgeEnv(k, stutterLen_);
                break;
            }
            case kEvReverse:
                idx = sliceStart_ - 1 - pos;
                env = edgeEnv(pos, L);
                break;
            case kEvTape:
            {
                const float t = (float)pos / (float)L;
                float tp = t;
                for (int c = 1; c < tapeCurve_; ++c) tp *= t;
                float speed = 1.0f - tp;
                if (speed < 0.0f) speed = 0.0f;
                tapeOffset_ += speed;
                const float fpos = (float)(sliceStart_ - L) + tapeOffset_;
                const int i0 = (int)std::floor(fpos);
                const float f = fpos - (float)i0;
                env = edgeEnv(pos, L);
                const float a0 = history_[0][(size_t)(i0 & kHistoryMask)], a1 = history_[0][(size_t)((i0 + 1) & kHistoryMask)];
                const float b0 = history_[1][(size_t)(i0 & kHistoryMask)], b1 = history_[1][(size_t)((i0 + 1) & kHistoryMask)];
                l = env * (a0 + f * (a1 - a0));
                r = env * (b0 + f * (b1 - b0));
                return;
            }
            default:
                l = r = 0.0f;
                return;
        }
        idx &= kHistoryMask;
        l = env * history_[0][(size_t)idx];
        r = env * history_[1][(size_t)idx];
    }

    static float edgeEnv(int pos, int len)
    {
        const int e = len < 4 * kEdge ? len / 4 : kEdge;
        if (e <= 0) return 1.0f;
        if (pos < e) return (float)pos / (float)e;
        if (pos > len - e) return (float)(len - pos) / (float)e;
        return 1.0f;
    }

    std::vector<float> history_[2];
    OnePoleHP lowCut_[2];
    OnePoleLP toneA_[2], toneB_[2];
    DCBlocker dc_[2];
    Smoother vol_, mix_;
    LinearRamp gainRamp_, compRamp_;
    Xorshift32 rng_{0x5EEDu};

    int write_ = 0, posInSlice_ = 0, sliceLen_ = 22050, sliceStart_ = 0;
    int event_ = kNone, stutterLen_ = 1024, gateDiv_ = 8;
    float xfade_ = 0.0f, gateAmp_ = 1.0f, tapeOffset_ = 0.0f;
    int tapeCurve_ = 1;
    float glitchProb_ = 0.0f, chaos_ = 0.5f;
    int style_ = kMixed;
    float sr_ = 44100.0f;
};

MPC_PLUGIN_ENTRY(GlitchDrive)
