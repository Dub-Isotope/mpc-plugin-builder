# Dub Isotope – Glitch Drive

A distortion followed by a tempo-synced glitch engine. The sound is cut into slices
(Size, a note value). At the start of each slice a dice roll (Glitch = probability)
decides whether the slice plays normally or is replaced by a glitch made from the
audio just heard:

- **Stutter** – the last 1/2 … 1/16 of a slice repeated (Chaos makes them shorter and buzzier)
- **Reverse** – the previous slice backwards
- **Tape** – the previous slice with a tape-stop slowdown
- **Gate** – the signal chopped on and off

Runs on all MPCs with MPC OS 3.10.1+ (External Plugin Support enabled) and on the
**MPC Sample as Knob FX** (firmware 1.4.0+).

## Signal flow

```
in -> Low Cut -> Drive + Bias -> Soft/Hard/Fold/Fuzz -> DC block -> Tone (12 dB LP)
   -> history buffer -> Glitch engine (live <-> event, ~1 ms crossfades) = wet
out = Volume * mix(dry, wet)
```

## MPC Sample knobs

|            | Knob 1 | Knob 2 | Knob 3 |
|------------|--------|--------|--------|
| normal     | Drive  | Glitch | Mix    |
| SHIFT held | Size   | Style  | Type   |

On the MPC Sample the other parameters use program 0 ("Glitch Fuzz"): Tone 6 kHz,
Chaos 50 %, Low Cut 60 Hz, Bias 20 %.

## Parameters

| # | Name | Range | What it does |
|---|------|-------|--------------|
| 0 | Volume | -24…+6 dB | Output level |
| 1 | Drive | 0–100 % | 0…36 dB into the shaper (level-compensated) |
| 2 | Glitch | 0–100 % | Chance that a slice is glitched (0 = pure distortion) |
| 3 | Mix | 0–100 % | Dry / wet |
| 4 | Size | 1/64 … 2/1 | Slice length (synced to the MPC tempo; longest 2 s) |
| 5 | Tone | 500 Hz–16 kHz | Lowpass after the distortion |
| 6 | Type | Soft / Hard / Fold / Fuzz | Distortion character |
| 7 | Style | Mixed / Stutter / Reverse / Tape / Gate | Which glitches can happen |
| 8 | Chaos | 0–100 % | Shorter stutters, wilder tape stops |
| 9 | Low Cut | 20–800 Hz | Highpass before the distortion |
| 10 | Bias | 0–100 % | Asymmetry: even harmonics, "broken" fuzz |

## Programs

Glitch Fuzz (default), Stutter Box, Broken Tape, Fold Mangler, Reverse Grit, Gate Crunch, Just Drive.

## Notes

- Glitches are random: the same loop sounds different on every pass. To print one you like,
  resample (on the MPC Sample: Flatten).
- While the MPC plays, slices lock to the song grid; when stopped they free-run at the tempo.
- Reverse and Tape use the previous slice, so right after loading the first event may be silent.
- Hard and Fold types alias at high Drive on purpose (digital grit).
- CPU: small (≈0.2 % of a desktop core in the host simulator).
- All DSP written for this project plus the MIT-licensed SDK framework. Licence: MIT.
