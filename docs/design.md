# Design

How studiomic is built, what was measured, and what the tests found wrong. Every
number here comes from `studiomic-bench` (see [testing.md](testing.md)) unless it
says otherwise.

## Architecture

Two user services and a WirePlumber rule file:

| Piece | What it is |
|---|---|
| `studiomic.service` | `pipewire -c <config>`: a filter-chain in its own client process. Creates the virtual source and its capture input. |
| `studiomic-select.service` | `studiomic-select run`: measures the microphones, links the best to the filter's input. |
| `53-studiomic-source-ladder.conf` | WirePlumber priorities by kind of device: what decides before anything is measured. |

The filter runs outside the PipeWire daemon, so a crash in the plugin cannot take
the audio server down, and its CPU use shows under its own name. The capture
input has `node.autoconnect = false` when the selector is on: the selector links
the microphone itself, and WirePlumber must not also link the default source.

WirePlumber remembers a microphone picked by hand, and that choice beats any
`priority.session`. So the service also sets the remembered default source
(`pw-metadata ... default.configured.audio.source`), which is what
`wpctl set-default` does. Without it, a user who once picked a microphone never
gets the virtual one.

## The chain

By default the whole voice chain runs inside a single fused LADSPA node (`studiomic_voice`
in `pkgs/dpdfnet-ladspa/dpdfnet_ladspa.c`, wired by `nix/chain.nix`), sharing one causal STFT
(`n_fft = 960`, `hop = 480`, 60 ms total latency) with zero extra FFTs and no external LSP
Plugins overhead:

| Stage | Setting | Why here |
|---|---|---|
| `dpdf` | DPDFNet (`dpdfnet2_48khz_hr` native W7A8 by default) + output-guided silence bypass | First, on the raw signal. Output-guided silence bypass skips the neural network after 350 ms of quiet room tone and wakes with a 20 ms pre-roll on speech or keystrokes. |
| `expander` | STFT speech-relative soft downward expander (2.8:1 below -17.5 dB rel, -26 dB floor) | Cleans room-reverb decay tails and inter-word gaps (-56.4 vs -53.4 dBFS) without chopping sustained vowels. |
| `deess` | STFT sibilant-ratio dynamic de-esser on 4.5–10.5 kHz (vs 300–3000 Hz body) | Tames true sibilants dynamically without crushing loud vowels (Round 1's level-triggered de-esser cut loud speech at 6.3 kHz by -8.9 dB). |
| `eq` | STFT 80 Hz HPF + fitted 481-bin linear-phase studio curve | Cuts desk thumps/room boom (100–160 Hz), adds chest body (250–500 Hz) and vocal presence/sheen (1.25–6.3 kHz), and rolls off MEMS hiss above 10 kHz. Custom `eqBands` still override this with PipeWire biquads. |
| `agc` | Speech-gated causal AGC -> `targetLufs`, capped at `maxGainDb` | Tracks only active speech frames (> -48 dBFS), with sample-wise linear gain ramping and zero pumping on pauses. |
| `comp` | Gentle 1.5:1 soft-knee RMS compressor (-18 dB, 15 ms attack, 90 ms release) | Preserves natural studio dynamic range (19.9 dB, matching the reference) instead of squashing voice and lifting room tails (Round 1's 3:1 compressor squashed DR to 16.3 dB). |
| `limit` | Smooth soft-knee peak limiter (-2.2 dBFS knee) + +-0.89 (-1.01 dBFS) ceiling | Keeps peaks strictly under -1 dBFS with zero clipping. |

## The plugin

`pkgs/dpdfnet-ladspa/dpdfnet_ladspa.c`, about 600 lines of C. DPDFNet takes one
STFT frame per call plus a recurrent state vector. The plugin does the STFT
(kissfft, Vorbis window, n_fft 960, hop 480), the ONNX Runtime call, the inverse
STFT with overlap-add, and the LADSPA glue, following Ceva's reference streaming
code. It matches an independent numpy implementation to within 0.1 dB on the scores.

- **Latency is 60 ms**, reported on the `latency` port (PipeWire uses it): one
  window (20 ms) plus the model's own look-ahead of 4 frames (40 ms). PipeWire
  adds about 40 ms of buffering at quantum 1024.
- **It runs inline, in `run()`, on PipeWire's real-time thread.** A first version
  used a worker thread. A normal-priority thread starves when the machine is busy
  (load average 40 to 50 made frames take 10 times longer), while PipeWire's data
  thread runs at real-time priority through rtkit. The price: a frame that takes
  longer than the period is an xrun. A frame costs about 2.5 ms of CPU per 10 ms.
- **The model's state is guarded.** Input NaN and Inf are zeroed; a non-finite
  output resets the stream. A model failure passes the input through and clears
  the buffers.
- **Numbers are parsed in the C locale.** The model's metadata writes `0.5`; a host
  in a Swedish locale reads `0,5`. `strtof` stopped at the dot and the plugin
  failed to load, which left the microphone silent. Offline tests ran in the C
  locale and passed.
- **FFT:** kissfft (BSD-3). An earlier version linked FFTW, which is GPL and would
  have made the built plugin GPL.

## Choosing the microphone

`studiomic-select` opens every candidate at once, so all hear the same speech.
With `--on-demand` (the module default) it opens them only while an application
reads the voice filter's output (a link from that node exists), and closes them
15 s after the last reader leaves, because opening a Bluetooth headset's
microphone switches the headset from A2DP to HFP.

- **Liveness.** A source that delivers exact zeros or one bit of flicker over the
  last 1.5 s is dead (muted, unplugged).
- **Hearing.** A microphone that stays below 6 dB over its noise floor while
  another has 12 dB or more heard none of the speech and is *deaf*, until it hears
  speech again. This is not optional. DNSMOS rates a recording of near silence as
  good, so a deaf input outscored the microphone that heard the speaker: 2.21
  against 1.24 on the first real laptop.
- **Quality.** DNSMOS P.835 overall of the last 9 s (Microsoft DNS-Challenge,
  CC BY 4.0, pinned by hash): it falls with noise, reverb, distant pickup, clipping
  and narrow bandwidth. Clipping takes 0.5 off.
- **Scoring** happens only while somebody speaks (at least 5 % of the window is
  speech, 12 dB over some microphone's floor), on windows that do not overlap, so
  one sentence counts once.
- **Switching** needs a margin of 0.25 points, two evaluations, no speech on any
  microphone in the last 300 ms, and 60 s since the last switch. A dead or vanished
  current microphone is replaced at once, but never by one that has not been judged
  yet while a judged one exists.
- **Before anything is measured**, the WirePlumber ladder decides (USB, then
  Bluetooth, then webcam, then laptop array), so the filter has an input at once.

Tests: 18 switching, hearing and liveness checks (pure functions, run in CI), a ranking test
of seven synthetic microphones (headset, call-profile headset, desk, laptop array,
clipped, webcam across a room, dead; plus a deaf one), and a live test with fake
sources in a running PipeWire. In the live test a deaf source at the best ladder
rank is linked at once and left within 6 s, a dead one is never linked, the close
microphone takes over at 25 to 30 s, and a mute on it is noticed within 8 s on a
loaded machine.

The ranking test uses recordings built to differ; the order it expects is the one a
person expects (headset 2.90, call-profile headset 2.59, desk 2.53, laptop array
1.61, clipped 1.32, webcam 1.13 by DNSMOS), not a measurement of real rooms.

## Measured

See the table in the README. The scores are DNSMOS P.835 overall on clips the bench
builds: a public-domain voice at -20 dBFS with CC-licensed noise at 3 dB SNR, 10.75 s.
Noise left in the pauses (core of each pause, 100 ms from speech edges excluded)
drops by 63 dB for keystrokes, 70 dB for the fan and 47 dB for chatter with the
light model; the voice level drops about 2 dB.

What the numbers do not say: three clips with one voice; DNSMOS is an estimate and
cannot tell a studio sound from a laptop sound (the EQ moved it by 0 to +0.05, the
dynamics cost 0.06 to 0.10); SI-SDR is valid only for the bare plugin, because a
high-pass, EQ or leveler changes phase or gain over time and SI-SDR then reports
damage that is not there; live runs of the PipeWire graph are not sample-accurate
(the test streams start and drift by a few ms), so they are scored by DNSMOS and the
level test only.

## Tone: a blind listening test

The first EQ (+2 dB at 3.5 kHz, +1.5 dB above 9 kHz) made a laptop microphone sound
tinny. `studiomic-bench ab` renders one recording of the raw microphone through
seven variants at the same speech loudness, under shuffled letters, with one
player that switches at the same playback position. One listener rated:

| Variant | |
|---|---|
| raw | the microphone, unprocessed (hidden reference) |
| thin | denoised, cut below 450 Hz, +4 dB at 3 kHz (hidden anchor) |
| today | the first chain, with the bright EQ |
| flat | denoise, high-pass, leveling, no EQ |
| warm | flat + low shelf, -1.5 dB at 350 Hz, high shelf -3 dB at 6 kHz |
| **warm+deess** | warm + de-esser after the leveler (**rated best**) |
| matched | flat + automatic EQ toward a typical speech spectrum |

Only the winner was reported. One listener, one 10.6 s recording that had typing in
it, headphones unknown. The matched EQ used a target spectrum recalled from a
published average, so its loss says only that this target did not beat a fixed warm
curve. A second round on a longer recording would tell whether `warm` alone sounds as
good.

## Tone against a reference

The blind test above was one listener, one recording and one microphone. A second round used
an offline reference instead: the same 60 s of a laptop microphone (Pro 10 input, speech,
typing, soft and loud speech, a Swedish sentence), processed offline by DPDFNet8 and then
Resemble Enhance (MIT, nfe 32, 401 s of CPU for 60 s of audio, so not real time). One listener
rated it clearly best of four in a blind, loudness-matched, shuffled test; a second round
rated the real-time chain with the fitted EQ and the quality model best of the real-time
variants.

The chain was run offline on the raw recording (`tools/chain_host.py`) and compared with the
reference on the reference's speech frames, after matching speech level. The measure is the
difference of the average power in third-octave bands from 100 Hz to 13 kHz. Each iteration
moved the EQ gains by the difference; it converged in three. Result, same recording:

| | tone error (RMS over 22 bands) | pause level | DNSMOS OVR |
|---|---|---|---|
| EQ before (180 Hz shelf, 350 Hz, 6 kHz shelf), light model | 3.5 dB | -79 dBFS | 3.07 |
| fitted EQ, light model | 1.2 dB | -77 dBFS | 3.10 |
| fitted EQ, quality model | 1.2 dB | -84 dBFS | 3.11 |
| the reference | 0 | -86 dBFS | 3.39 |

What did not help, each measured on the same recording:

- **A gate after the auto gain** (threshold -58 to -46 dBFS, 10 or 20 dB of reduction): the
  long silences drop by 20 dB (-99 to -119 dBFS), which nobody hears, and the pause measure
  moves by 0.2 dB. Short gaps between words at -50 to -63 dBFS and typing between words keep
  the gate open.
- **A second denoiser pass** (8 then 8, or 8 then 2): tone 1.26 against 1.21 dB, DNSMOS 3.07
  against 3.09.
- **Lower attenuation limit** (30 dB): DNSMOS 3.13 against 3.11, pause level -68 against
  -84 dBFS. At 15 dB the pause level is -46 dBFS.
- **No de-esser, or a threshold of 0.02 or 0.05**: tone error 2.0, 1.44 and 1.43 dB against
  1.21 dB with 0.03. The de-esser accounts for a large part of the match to the reference.
- **A harmonic post-filter**: not built. The autocorrelation peak in voiced frames is 0.63 for
  the real-time chain, 0.66 for the reference and 0.61 for the raw microphone, about 0.7 dB of
  harmonic-to-noise ratio.
- **Log-spectral distance** stays near 6.7 dB whatever the EQ does. The reference has sharper
  harmonics (peaks about 2.5 dB higher), which is generative detail, so the distance is not
  a target.

Limits. One voice, one microphone, 60 s, one listener, and the EQ is global: a close
microphone with its own proximity bass may want less cut at 150 Hz. The facit is a
generative model's output, so the fit matches its tone, not a studio recording. DNSMOS stays
0.3 below the reference (3.11 against 3.39); nothing tried closes that gap.

CPU time per call of the plugin (thread CPU time, 60 s of audio, a loaded machine, load
average about 12; ONNX Runtime, one thread):

| model | block | p50 | p99 | max | calls over the budget |
|---|---|---|---|---|---|
| light | 480 (10 ms) | 31 % | 52 % | 84 % | 0 of 5989 |
| light | 1024 (21 ms) | 22 % | 60 % | 74 % | 0 of 2796 |
| quality | 480 (10 ms) | 57 % | 117 % | 159 % | 633 of 5989 |
| quality | 1024 (21 ms) | 52 % | 131 % | 156 % | 124 of 2796 |

The quality model overruns its budget in 4 to 11 % of the calls on ONNX Runtime at every
quantum tried, so on ONNX Runtime it cannot run in the real-time thread.

Ceva's own C runtime for the same models (W7A8: 7-bit weights, 8-bit activations, AVX2
kernels with AVX-VNNI variants chosen at run time; `pkgs/dpdfnet-native`) runs one 10 ms hop
per call without allocation. Same recording, same method, thread CPU time:

| model and engine | block | p50 | p99 | max | calls over the budget |
|---|---|---|---|---|---|
| quality, native | 480 (10 ms) | 11 % | 22 % | 25 % | 0 of 5989 |
| quality, native | 1024 (21 ms) | 10 % | 26 % | 31 % | 0 of 2796 |

The output matches ONNX Runtime on the quality model: tone error 1.21 against 1.20 dB, pause
level -83.8 against -84.3 dBFS, DNSMOS OVR 3.09 against 3.11. On the light model the native
engine is worse in the pauses (-72 against -77 dBFS), so the plugin uses the native engine for
the quality model only (`DPDFNET_ENGINE=native` forces it for the light one). The whole
default chain now needs 6.4 s of CPU for 60 s of audio, against 20.8 s for the old default
(light model on ONNX Runtime). The plugin checks the weights file against the SHA-256 in the
model metadata before it uses it. On a CPU without AVX2 and FMA, or with a weights file that
does not check out, it runs the light model on ONNX Runtime and says so in the log.

## Round 2: fused C studio processor, clearer dynamics, and silence bypass

Acoustic diagnostics on the 60 s laptop recording showed why Round 1's 13-node chain scored
lower on normal speech than bare DPDFNet8 (DNSMOS OVR 3.03 against 3.16) and stayed 0.27
below the offline Resemble Enhance reference (`facit48`, 3.35):

1. **Over-compression lifted room tails:** Round 1's 3:1 broadband compressor squashed speech
   dynamic range from 22.9 dB down to 16.3 dB (the reference is 19.9 dB), lifting inter-word
   gaps by +5.5 dB (-53.4 against -58.9 dBFS for bare DPDFNet8, -63.7 dBFS for the reference)
   and slowing post-syllable decay (-6.7/-15.1 dB at +20/+40 ms against -13.5/-24.8 dB).
2. **Level-triggered de-essing crushed loud vowels:** at 6.3 kHz, loud frames dropped -8.9 dB
   under the reference while normal voiced speech stayed +4.6 dB too bright.
3. **13 separate PipeWire/LSP nodes and `dpdfnet8` ran continuously during silence:** `dpdfnet2`
   on the native W7A8 runtime runs 2.2–2.4× faster per active frame than `dpdfnet8` and scored
   equal or slightly higher DNSMOS on the recording (3.15 against 3.13); its only Round 1
   drawback (-78 dBFS pauses) disappears once paired with the soft downward expander and
   output-guided silence bypass.

Round 2 fuses the entire voice chain into one LADSPA plugin (`studiomic_voice`, sharing the
existing STFT with zero extra FFTs and 60 ms latency instead of 65 ms), vectorizes the five
256-wide decoder GRUs in `dpdfnet-native` with AVX2 `sigmoid8`/`tanh8` (removing 3,840 scalar
`libm` calls per hop, max diff < 1.5e-5), compiles the hot native graph units with
`-mavx2 -mfma`, defaults to `dpdfnet2_48khz_hr` native, and adds output-guided adaptive
silence bypass (skips neural inference after 350 ms of quiet room tone and wakes with a 20 ms
pre-roll on speech or keystrokes).

Measured head-to-head on the same 60 s recording and on a 60 s realistic call mix (30 % speech,
70 % room tone), loaded host, quantum 1024 (21.3 ms):

| Variant | 60 s reading CPU | 60 s call CPU (30/70) | p50 / p99 block | tone error | gap / pause | DR | DNSMOS SIG / BAK / OVR |
|---|---|---|---|---|---|---|---|
| Round 1 (13 nodes, `dpdfnet8`) | 13.27 s | 11.92 s (19.9 % core) | 18.4 % / 41.0 % | 1.21 dB | -53.4 / -83.8 dB | 16.3 dB | 3.42 / 4.04 / 3.08 |
| **Round 2 (`studiomic_voice`, `dpdfnet2`, bypass)** | **4.65 s** | **2.72 s (4.5 % core)** | **0.2 % / 28.2 %** | **0.88 dB** | **-56.4 / -85.1 dB** | **19.9 dB** | **3.51 / 4.15 / 3.24** |
| Round 2 (`studiomic_voice`, `dpdfnet8`, bypass) | 9.37 s | — | 15.2 % / 48.9 % | 0.90 dB | -55.1 / -93.0 dB | 18.9 dB | 3.48 / 4.15 / 3.20 |
| Offline reference (`facit48`, 401 s CPU) | 401 s | — | offline | 0.00 dB | -63.7 / -89.3 dB | 19.9 dB | 3.59 / 4.19 / 3.35 |

What was also ablated in Round 2 and did not help:
- **Single-channel online RLS-WPE dereverberation (4 taps, 20 ms delay):** cancelled periodic
  voice pitch itself (DNSMOS OVR dropped from 3.13 to 2.65).
- **Bin-wise spectral late-reverb subtraction and ERB decay-only dereverb:** trimmed sustained
  vowels and lowered `SIG` (3.48 down to 3.21 / 3.44); the broadband speech-relative soft
  expander cleaned tails and gaps while *raising* both `SIG` (+0.01) and `BAK` (+0.05).
- **Inter-harmonic spectral valley sharpening and subtle harmonic warmth/exciter:** neutral to
  slightly negative on DNSMOS (-0.01 to 0.00), so kept out of the default chain to keep it
  clean and artifact-free.

## Bugs the tests found

- The locale bug above.
- The compressor sat before the leveler and never triggered (threshold -24 dB,
  signal at -38 dB).
- A worker thread starved under load (see the plugin).
- The WirePlumber ladder file did not parse (a single backslash in a regular
  expression), and the Bluetooth rule was under the wrong monitor.
- `ProtectHome=true` hides `/run/user`, so a sandboxed service would not have found
  the PipeWire socket. It is `read-only`.
- A NaN in the input stayed in the model's state for good.
- A muted microphone took up to 9 s to notice, because liveness was judged on the
  whole window.
- A deaf input scored higher than the microphone that heard the speaker.
- A switch waited for a gap in speech that never came in test audio with no pauses:
  by design the selector switches between phrases, so the live test's speaker pauses.

## Open

- **Real-time safety is not proven.** ONNX Runtime may allocate or take a lock inside
  a call. A frame costs up to 5 ms of a 10 ms budget, so a client that forces a quantum
  under 512 samples makes the graph xrun. `pw-top` during a call with a low-latency
  client open would settle it.
- **The systemd units are tested by evaluation and by running the same config as a
  client, not by a full login.** CI has no PipeWire.
- **Which real microphone wins** is measured only on hardware where one microphone
  hears the speaker; a headset plugged in later is measured against it.
- **Bluetooth.** Whether a probe on a call-profile headset keeps WirePlumber from
  switching it back to music mode is not checked.
- **CPU.** A quarter of a core while the microphone is open. Skipping the model during
  silence would cut most of it. Ceva's native C runtime (used by HushMic) is reported
  at a third of ONNX Runtime's cost; not measured here.
- **Echo cancellation** for speakers (PipeWire's WebRTC module) is not in the chain.
- **A per-microphone EQ**, or one that adapts to the measured spectrum of the voice, is
  not built.
