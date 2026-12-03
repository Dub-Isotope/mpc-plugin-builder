# Dub Isotope – Crusher

A dub bitcrusher with a tape-style echo. The echoes run through a "decay" stage on every
repeat (filter, re-quantise, saturate), so each repeat is a bit darker, grainier and more
broken than the one before. That gradual decay is where the "isotope" in the name comes from.

Runs on all MPCs with MPC OS 3.10.1+ (External Plugin Support enabled) and on the
**MPC Sample as Knob FX** (firmware 1.4.0+).

## Signal flow

```
in -> Drive -> Crusher (bits + sample-rate) -+-> direct
                                             v
             +--------- softclip <-- (+) <---+
             v                        ^ Feedback
           Delay (synced / free, tape wobble)
             +-> Low Cut -> Tone -> Decay stage -> echo
wet = direct + echo;  out = Volume * mix(dry, wet)
```

## MPC Sample knobs

|            | Knob 1   | Knob 2      | Knob 3 |
|------------|----------|-------------|--------|
| normal     | Crush    | Time (note) | Mix    |
| SHIFT held | Feedback | Tone        | Decay  |

On the MPC Sample all other parameters stay at the values of program 0 ("Dub Crusher"):
Sync On, Wobble 25 %, Low Cut 180 Hz, Drive 3 dB, Bits+Rate, Ping Pong, Crush On = All.

## Parameters

| # | Name | Range | What it does |
|---|------|-------|--------------|
| 0 | Volume | -24…+6 dB | Output level |
| 1 | Crush | 0–100 % | Bit depth 16 → 3 bits and sample rate down to ~1.4 kHz |
| 2 | Time | 1/64 … 2/1 | Echo time as a note value (Sync On), default 1/8 dotted |
| 3 | Mix | 0–100 % | Dry / wet |
| 4 | Feedback | 0–110 % | Number of repeats; above 100 % it builds up but is soft-clipped |
| 5 | Tone | 300 Hz–12 kHz | Lowpass in the echo loop (dark ↔ bright) |
| 6 | Decay | 0–100 % | How much each repeat is re-crushed and saturated |
| 7 | Sync | Off / On | Note value or free milliseconds |
| 8 | Free Time | 10–2000 ms | Echo time with Sync Off |
| 9 | Wobble | 0–100 % | Tape wow and flutter on the echo |
| 10 | Low Cut | 20 Hz–1 kHz | Highpass in the echo loop |
| 11 | Drive | 0–24 dB | Saturation before the crusher |
| 12 | Crush Mode | Bits+Rate / Bits / Rate | Which reduction Crush applies |
| 13 | Stereo | Mono / Wide / Ping Pong | Echo stereo image (Wide = right side 13 ms later) |
| 14 | Crush On | All / Echo | Crush the direct sound too, or only the echoes |

## Programs

Dub Crusher (default), Isotope Decay, Lo-Fi Skank, Siren Space, Tape Slap, Broken Radio.

## Notes

- Longest echo is 4 s; longer note values at slow tempos are shortened to that.
- With Sync On and no tempo from the host, 120 BPM is used.
- At Feedback 0 % you still hear a single echo (the input always enters the delay).
  For a pure crusher, set Mix to taste and Feedback to 0, or use Tone/Decay to make the echo subtle.
- CPU: tiny (≈0.2 % of a desktop core in the host simulator); a few percent at most on the MPC.
- All DSP written for this project and the MIT-licensed SDK framework; no third-party code.

Licence: MIT.
