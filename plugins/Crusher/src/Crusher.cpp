// Crusher - Dub Isotope
//
// A dub bitcrusher with a tape-style echo whose repeats keep decaying ("isotope"):
// every pass through the feedback loop is filtered, quantised and saturated again,
// so the echoes get darker, grainier and more broken with each repeat.
//
// SPDX-License-Identifier: MIT
//
// Signal flow (per channel):
//
//   in --> Drive (tanh) --> CRUSHER (bit depth + sample-rate hold) --+--> direct wet
//                                                                    |   (or the uncrushed driven
//                                                                    |    signal in "Echo" mode)
//                                                                    v
//          +------------------- softclip <-- (+) <-------------------+
//          |                                  ^
//          v                                  | x Feedback
//      DELAY (tempo-synced or free, wobbling read like worn tape)
//          |                                  |
//          +--> Low Cut --> Tone LP --> DECAY stage (loop quantiser + hold + saturation)
//                                                  |
//                                                  +--> echo out
//
//   wet = direct + echo
//   out = Volume * (dry + (wet - dry) * Mix)
//
// Stereo: "Mono" = two identical echoes, "Wide" = right echo 13 ms later,
//         "Ping Pong" = mono sum bounces left -> right -> left.
//
// MPC Sample Knob FX:  K1 Crush, K2 Time, K3 Mix;  SHIFT: Feedback, Tone, Decay.
// The other parameters keep the values of program 0 there, so program 0 is the
// "house sound" of the plugin.

#include "mpc_plugin.h"
#include "dsp/math.h"
#include "dsp/delay_line.h"
#include "dsp/onepole.h"
#include "dsp/smoother.h"
#include "dsp/tempo.h"
#include "dsp/lfo.h"

#include <cmath>

using namespace mpc::dsp;

namespace {

// Parameter order is PERMANENT (projects and the Knob FX mapping refer to it).
// Append new parameters at the end only.
enum ParamIndex
{
    kVolume = 0,  // dB    output level (parameter 0: harmless, the host nudges it)
    kCrush,       // %     amount of bit and sample-rate reduction on the input
    kDivision,    // choice echo time as a note value (used when Sync = On)
    kMix,         // %     dry / wet balance
    kFeedback,    // %     how much echo goes back into the loop (>100 % = runaway, soft-clipped)
    kTone,        // Hz    lowpass in the loop: low = dark dub echoes
    kDecay,       // %     how strongly each repeat is re-crushed and saturated
    kSync,        // choice Off / On: note value or free milliseconds
    kFreeTime,    // ms    echo time when Sync = Off
    kWobble,      // %     tape wow and flutter on the echo
    kLowCut,      // Hz    highpass in the loop, keeps repeats from getting muddy
    kDrive,       // dB    saturation before the crusher
    kCrushMode,   // choice Bits+Rate / Bits / Rate
    kStereo,      // choice Mono / Wide / Ping Pong
    kCrushOn,     // choice All (direct sound crushed too) / Echo (only the echoes crushed)
    kNumParams
};

constexpr float kMaxDelaySeconds = 4.0f;   // covers 1/1 at 60 bpm; longer values are clamped
constexpr float kWideOffsetMs    = 13.0f;

// Bit depth + sample-and-hold rate reduction. Fractional hold factor: smooth knob travel.
struct Crush
{
    float held = 0.0f, phase = 1.0f;
    void reset() { held = 0.0f; phase = 1.0f; }
    // levels: quantiser steps per unit (<=0 = no quantising); step: 1 / hold factor (1 = no hold)
    float process(float x, float levels, float step)
    {
        phase += step;
        if (phase >= 1.0f)
        {
            phase -= 1.0f;
            held = levels > 0.0f ? std::floor(x * levels + 0.5f) / levels : x;
        }
        return held;
    }
};

} // namespace

class Crusher : public mpc::Plugin
{
public:
    Crusher() : mpc::Plugin(makeInfo())
    {
        using namespace mpc;
        addParam(floatParam ("vol",     "Volume",    -24.0f, 6.0f,     0.0f,    "dB", 1));
        addParam(floatParam ("crush",   "Crush",       0.0f, 100.0f,   45.0f,   "%",  0));
        addParam(choiceParam("div",     "Time",      divisionNames(), 9));                 // 1/8D
        addParam(floatParam ("mix",     "Mix",         0.0f, 100.0f,   50.0f,   "%",  0));
        addParam(floatParam ("fb",      "Feedback",    0.0f, 110.0f,   55.0f,   "%",  0));
        addParam(logParam   ("tone",    "Tone",      300.0f, 12000.0f, 2200.0f, "Hz", 0));
        addParam(floatParam ("decay",   "Decay",       0.0f, 100.0f,   40.0f,   "%",  0));
        addParam(choiceParam("sync",    "Sync",      {"Off", "On"}, 1));
        addParam(logParam   ("time",    "Free Time",  10.0f, 2000.0f,  375.0f,  "ms", 0));
        addParam(floatParam ("wobble",  "Wobble",      0.0f, 100.0f,   25.0f,   "%",  0));
        addParam(logParam   ("lowcut",  "Low Cut",    20.0f, 1000.0f,  180.0f,  "Hz", 0));
        addParam(floatParam ("drive",   "Drive",       0.0f, 24.0f,    3.0f,    "dB", 1));
        addParam(choiceParam("cmode",   "Crush Mode", {"Bits+Rate", "Bits", "Rate"}, 0));
        addParam(choiceParam("stereo",  "Stereo",    {"Mono", "Wide", "Ping Pong"}, 2));
        addParam(choiceParam("crushon", "Crush On",  {"All", "Echo"}, 0));
        if (numParams() != kNumParams) mpc::log("Crusher: parameter count mismatch");

        // Program 0 sets every parameter that has no knob on the MPC Sample.
        //                       Vol  Crsh Div  Mix  Fb    Tone   Dec  Sync FreeT  Wob  LowC  Drv  Mode Ster On
        addProgram("Dub Crusher",   {0.0f, 45,  9,  50,  55,  2200,  40,  1,  375,  25,  180,  3,   0,   2,   0});
        addProgram("Isotope Decay", {0.0f, 30, 10,  55,  80,  3000,  75,  1,  500,  30,  150,  2,   0,   2,   1});
        addProgram("Lo-Fi Skank",   {0.0f, 65,  7,  40,  35,  1800,  30,  1,  250,  15,  250,  6,   0,   1,   0});
        addProgram("Siren Space",   {-2.0f,20, 12,  60,  95,  1500,  55,  1,  600,  45,  120,  0,   2,   2,   1});
        addProgram("Tape Slap",     {0.0f, 35,  4,  45,  10,  4000,  20,  1,  120,  40,  100,  4,   0,   0,   0});
        addProgram("Broken Radio",  {-1.0f,85,  9,  70,  60,  1200,  60,  1,  375,  60,  400,  9,   0,   1,   0});
    }

    void prepare(double sampleRate, int /*maxBlockSize*/) override
    {
        sr_ = (float)sampleRate;
        const int maxSamples = (int)(sampleRate * kMaxDelaySeconds) + 1;
        delay_[0].prepare(maxSamples);
        delay_[1].prepare(maxSamples);
        time_.setTime(120.0f, sampleRate);   // time changes glide like a tape machine
        mix_.setTime(20.0f, sampleRate);
        fb_.setTime(30.0f, sampleRate);
        vol_.setTime(20.0f, sampleRate);
        wow_.setSampleRate(sampleRate);     wow_.setFrequency(0.55f);
        drift_.setSampleRate(sampleRate);   drift_.setFrequency(0.13f);
        dc_[0].prepare(sampleRate);
        dc_[1].prepare(sampleRate);
        reset();
    }

    void reset() override
    {
        for (int c = 0; c < 2; ++c)
        {
            delay_[c].reset();
            inCrush_[c].reset();
            loopCrush_[c].reset();
            lowCut_[c].reset();
            tone_[c].reset();
            dc_[c].reset();
        }
        wow_.reset(0.0f);
        drift_.reset(0.37f);
        crushAmt_ = get(kCrush) * 0.01f;
        decayAmt_ = get(kDecay) * 0.01f;
        time_.snap(targetDelaySamples(120.0));
        mix_.snap(get(kMix) * 0.01f);
        fb_.snap(get(kFeedback) * 0.01f);
        vol_.snap(mpc::dsp::dbToGain(get(kVolume)));
    }

    void process(mpc::ProcessContext& ctx) override
    {
        const int n = ctx.numFrames;
        if (ctx.numOutputs < 1 || n <= 0) return;

        // ---------------- per block: parameters -> coefficients ----------------
        // Crush and Decay are smoothed per block (their maths uses exp2).
        crushAmt_ += 0.35f * (get(kCrush) * 0.01f - crushAmt_);
        decayAmt_ += 0.35f * (get(kDecay) * 0.01f - decayAmt_);
        const float c = clamp(crushAmt_, 0.0f, 1.0f);
        const float dk = clamp(decayAmt_, 0.0f, 1.0f);
        const int mode = getInt(kCrushMode);

        // Input crusher: 16 bits -> 3 bits, hold 1x -> 32x (44.1 kHz -> ~1.4 kHz).
        float inLevels = -1.0f, inStep = 1.0f;
        if (c > 0.001f)
        {
            if (mode != 2) inLevels = std::exp2(15.0f - 13.0f * c);
            if (mode != 1) inStep = 1.0f / (1.0f + 31.0f * c * c);
        }
        // Loop crusher: 16 bits -> 5 bits, hold 1x -> 4x, extra saturation.
        float loopLevels = -1.0f, loopStep = 1.0f;
        if (dk > 0.001f)
        {
            loopLevels = std::exp2(15.0f - 11.0f * dk);
            loopStep = 1.0f / (1.0f + 3.0f * dk * dk);
        }
        const float loopSat = 1.0f + 2.5f * dk;
        const float loopSatNorm = 1.0f / loopSat;

        const float driveDb = get(kDrive);
        const float driveGain = mpc::dsp::dbToGain(driveDb);
        const bool useDrive = driveDb > 0.05f;
        const bool crushEchoOnly = getInt(kCrushOn) == 1;

        const float toneHz = clamp(get(kTone) * (1.0f - 0.35f * dk), 100.0f, 0.45f * sr_);
        const float lowHz = clamp(get(kLowCut), 10.0f, 0.45f * sr_);
        for (int ch = 0; ch < 2; ++ch)
        {
            tone_[ch].setCutoff(toneHz, sr_);
            lowCut_[ch].setCutoff(lowHz, sr_);
        }

        time_.setTarget(targetDelaySamples(ctx.transport.bpm));
        mix_.setTarget(get(kMix) * 0.01f);
        fb_.setTarget(get(kFeedback) * 0.01f);
        vol_.setTarget(mpc::dsp::dbToGain(get(kVolume)));
        const float wobble = get(kWobble) * 0.01f;
        const float wobbleDepth = wobble * 0.006f;                 // up to +-0.6 % of the delay time
        const int stereo = getInt(kStereo);
        const float wideOffset = stereo == 1 ? msToSamples(kWideOffsetMs, sr_) : 0.0f;
        const float maxDelay = (float)delay_[0].maxDelay() - 2.0f;

        const float* inL = (ctx.numInputs > 0 && ctx.inputs) ? ctx.inputs[0] : nullptr;
        const float* inR = (ctx.numInputs > 1 && ctx.inputs) ? ctx.inputs[1] : inL;
        float* outL = ctx.outputs[0];
        float* outR = ctx.numOutputs > 1 ? ctx.outputs[1] : nullptr;

        // ---------------- per sample ----------------
        for (int i = 0; i < n; ++i)
        {
            const float dryL = inL ? inL[i] : 0.0f;
            const float dryR = inR ? inR[i] : dryL;
            const float mix = mix_.process();
            const float fb = fb_.process();
            const float vol = vol_.process();

            // Tape wow: two slow sines, different rates, so it never sounds like a chorus.
            const float mod = 0.7f * wow_.process() + 0.3f * drift_.process();
            const float d = time_.process();
            const float dL = clamp(d * (1.0f + wobbleDepth * mod), 1.0f, maxDelay);
            const float dR = clamp(d * (1.0f + wobbleDepth * mod) + wideOffset, 1.0f, maxDelay);

            // Drive + crusher on the input.
            float xL = dryL, xR = dryR;
            if (useDrive) { xL = fastTanh(xL * driveGain); xR = fastTanh(xR * driveGain); }
            const float cL = inCrush_[0].process(xL, inLevels, inStep);
            const float cR = inCrush_[1].process(xR, inLevels, inStep);

            // Echo: read, filter, decay stage.
            float eL = delay_[0].readLinear(dL);
            float eR = delay_[1].readLinear(dR);
            eL = decayStage(0, eL, loopLevels, loopStep, loopSat, loopSatNorm);
            eR = decayStage(1, eR, loopLevels, loopStep, loopSat, loopSatNorm);

            // Write back into the loop.
            if (stereo == 2)
            {
                const float mono = 0.5f * (cL + cR);
                delay_[0].write(softClip(mono + eR * fb));
                delay_[1].write(softClip(eL * fb));
            }
            else
            {
                delay_[0].write(softClip(cL + eL * fb));
                delay_[1].write(softClip(cR + eR * fb));
            }

            const float directL = crushEchoOnly ? xL : cL;
            const float directR = crushEchoOnly ? xR : cR;
            const float wetL = directL + eL;
            const float wetR = directR + eR;

            outL[i] = vol * (dryL + (wetL - dryL) * mix);
            if (outR) outR[i] = vol * (dryR + (wetR - dryR) * mix);
        }
    }

    bool formatValue(int index, float plain, std::string& out) override
    {
        if (index == kTone || index == kLowCut)   // "2.2 kHz" fits the small screens better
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
        info.name         = "Crusher";
        info.vendor       = "Dub Isotope";   // must match plugin.json "manufacturer"
        info.uniqueId     = MPC_FOURCC('D', '1', 'p', '2');   // must match plugin.json "uid"
        info.version      = 1000;
        info.isInstrument = false;
        info.numInputs    = 2;
        info.numOutputs   = 2;
        info.tailSamples  = 44100 * 10;      // echoes can ring for a while
        return info;
    }

    float targetDelaySamples(double bpm) const
    {
        float ms = getInt(kSync) == 1
                       ? beatsToSeconds(divisionBeats(getInt(kDivision)), bpm) * 1000.0f
                       : get(kFreeTime);
        const float maxD = delay_[0].isPrepared() ? (float)delay_[0].maxDelay() - 2.0f
                                                  : sr_ * kMaxDelaySeconds;
        return clamp(msToSamples(ms, sr_), 1.0f, maxD);
    }

    // Filters, re-quantises and saturates one channel of the echo: called once per pass,
    // so the degradation accumulates on every repeat.
    float decayStage(int ch, float x, float levels, float step, float sat, float satNorm)
    {
        x = lowCut_[ch].process(x);
        x = tone_[ch].process(x);
        x = loopCrush_[ch].process(x, levels, step);
        x = fastTanh(x * sat) * satNorm;
        return dc_[ch].process(x);
    }

    DelayLine delay_[2];
    Crush inCrush_[2], loopCrush_[2];
    OnePoleHP lowCut_[2];
    OnePoleLP tone_[2];
    DCBlocker dc_[2];
    Smoother time_, mix_, fb_, vol_;
    LFO wow_, drift_;
    float crushAmt_ = 0.45f, decayAmt_ = 0.4f;
    float sr_ = 44100.0f;
};

MPC_PLUGIN_ENTRY(Crusher)
