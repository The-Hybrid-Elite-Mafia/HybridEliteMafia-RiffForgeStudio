# Hybrid Elite Mafia — RiffForge Studio

`HybridEliteMafia_RiffForgeStudio.exe` — a clean-slate, 100 %-offline
Windows x64 DAW for **The Hybrid Elite Mafia**. C++23, CMake,
`miniaudio` (WASAPI / ASIO), Dear ImGui + GLFW + OpenGL3, Steinberg
VST3 SDK, local ACE-Step 1.5 bridge at `127.0.0.1:8001`. No cloud, no
telemetry, no external accounts.

## Getting the Windows build

There are no public releases yet (frozen until the app is finished and
checked on Steven's own PC). Every push to `main` builds the Windows x64
app on GitHub Actions: the **windows** workflow run has an artifact
called `HybridEliteMafia_RiffForgeStudio-win-x64` (the EXE, its MSVC
runtime DLLs and the `faceplates/` art). Unzip it anywhere and
double-click `HybridEliteMafia_RiffForgeStudio.exe`. The audio device is
picked in the **Audio Device** window (top bar); a USB sound card runs
through WASAPI.

## What works now (every on-screen control is wired and measured)

- **Top strip:** NEW / OPEN / SAVE (`.hemproj`) / IMPORT (WAV at any
  sample rate is converted to 48 kHz; `.mid` goes to the piano roll) /
  BOUNCE MASTER / EXPORT STEMS; PLAY STOP PAUSE REC LOOP METRONOME TAP.
- **Arrange / Riff Lab:** the Riff Lab knobs re-render track 1's riff
  live in the background -- quantize (slices notes onto the grid), swing,
  speed, tune / fine tune and per-note pitch correction to the session
  key, formant lock amount, transient sensitivity. All knobs back at
  their start = the original recording, bit for bit. REC lands takes on
  the record-armed track. Track Inspector slots: click an empty slot for
  the VST3 plug-in list, click a full one for the plug-in's window,
  right-click to empty it; plug-ins and their settings save with the
  project.
- **Console Mixer:** 32 channels in banks, faders, pan, EQ, sends, M/S,
  phase, master limiter.
- **Instrument Forge:** 49-key keyboard with octave, chord, scale lock,
  pitch wheel (+-2 semitones), mod wheel (vibrato), glide; plucked banjo,
  bowed fiddle and 808 models. **1-Note Forger:** a Layer button loads
  track 1's note (or REC INPUT catches one note from the sound card); the
  keyboard then plays it on every key with ADSR, formant shift, velocity
  track, round robin, mono/poly, auto-trim and a crossfaded sustain loop;
  FORGE & EXPORT writes an `.sfz` pack.
- **Beat & Piano Roll:** 5 beat lanes (808, hats, banjo, slide slap,
  fiddle), pads, mute/solo/volume/pitch per lane, roll/flam, pattern
  length, step resolution, swing, accent, probability, humanize. The
  piano-roll grid: DRAW / ERASE / CHORD with the mouse (scroll = octave);
  it plays the Instrument Forge sound in time, with quantize, swing,
  strum, humanize, velocity and arpeggiator.
- **ACE-Step Studio:** talks only to the local ACE-Step 1.5 server at
  `127.0.0.1:8001`, in the background with a progress bar. LAUNCH makes
  a song (a "cover" of track 1's riff when Audio Influence is up); each
  stem row's IMPORT pulls that part out of the song with ACE-Step's
  extract task (needs an ACE-Step **base or sft** model -- the turbo model
  cannot extract) and puts it on a track at Bar 1; IMPORT ALL; the stem
  faders drive those tracks; the bank buttons swap rows 1-7 / 8-13.

**Every control is checked for its JOB, not just for "it changed
something":** `job_harness` moves all 363 controls (520 on screen) through
their real ranges and measures the result against a formula -- pitch in
cents, timing in ms, level in dB against the fader taper, EQ curves,
pan law, ADSR shape, swing/humanize/quantize timing, what lands in the
saved file. It also flags any knob that only makes things louder
(GAIN_ONLY_FAKE), snaps to its ends, or does nothing. A fault-injection
run breaks five controls on purpose to prove it catches each kind.
Results: `job-out/rifforge_job_audit.json` and `controls_job_matrix.csv`
(CI artifacts `job-out-linux` / `job-out-windows`).

Not proven yet: the real ACE-Step server (tests use a stand-in that
answers like the documented API), third-party plug-ins beyond the test
effect, and Steven's own sound card.

## What's in the box

```
src/
  core/         AudioBuffer, RingBuffer, SIMD probe, dB helpers
  daw/          Transport, Clip (non-destructive)
  dsp/          FFT, YIN, Onset, WSOLA, TD-PSOLA, Audio-to-MIDI,
                Biquad, ADSR, PhysicalModels (Karplus-Strong banjo,
                Helmholtz bowed fiddle, harmonic 808 sub synth)
  instruments/  Sampler (16-voice, velocity+RR), SFZ r/w,
                OneNoteForger (1-note -> full SFZ instrument)
  midi/         SMF Type-0 writer, PatternForge (32-step beat +
                piano roll + country-trap one-click)
  vst/          VST3 host (scanner + cache, plugin instances, 6-slot
                insert chain, Win32 editor window)
  ai/           AceStepLocalBridge (WinHTTP / POSIX HTTP/1.1 +
                multipart to 127.0.0.1:8001), HEM Vocal Rules
  project/      WavIo (16/24-bit int + f32), HemProject (.hemproj)
  ui/           ControlManifest (497 controls across 5 tabs),
                ParamBus, Renderer, PixelBuffer, HitTest,
                EngineGlue, App (GLFW/ImGui)
  audio/        AudioIo (backend-agnostic processBlock),
                MiniaudioBackend (WASAPI/ALSA/CoreAudio)
  main.cpp      Headless CI render harness OR, when HEM_BUILD_UI=ON,
                the full GLFW+ImGui window

tools/
  MiniPng.hpp       Dependency-free PNG writer (stored deflate)
  MiniPngRead.hpp   Matching reader
  gen_assets.cpp    Runs at build to produce faceplates/{clean_plates,
                    sprites} from the locked design-system palette

tests/
  forge_verification.cpp   600+ gates covering every engine, the
                           manifest's no-overlap guarantee and the
                           full UI-runtime + audio pipeline

faceplates/
  01..05_*.png              Art-reference renders (NEVER baked
                            backgrounds)
  clean_plates/             Chassis plates, zero controls baked in
  sprites/                  Transparent knob/fader/button/key assets
```

## Build — Windows x64 (the real target)

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" `
      -DHEM_BUILD_UI=ON -DHEM_BUILD_AUDIO_IO=ON
cmake --build build --config Release
.\build\Release\HybridEliteMafia_RiffForgeStudio.exe
```

The first configure FetchContents GLFW 3.4 and Dear ImGui v1.91.5 —
~20 MB of source, builds once, cached thereafter. Real audio comes
out of the default WASAPI device; the window opens at 1920x1080 with
all 5 tabs live.

## Build — Linux sandbox (CI)

```bash
cmake -S . -B build -G Ninja
cmake --build build -j
./build/forge_verification        # 110 PASS, 0 FAIL
./build/HybridEliteMafia_RiffForgeStudio .   # headless; paints build/snapshots/*.png
```

`HEM_BUILD_UI` defaults OFF here (no display); the binary runs as a
render harness that paints every tab into `build/snapshots/` for
visual inspection.

## Verification gates

Each engine ships with its own gate in `tests/forge_verification.cpp`:
WSOLA stretch, YIN pitch, TD-PSOLA formant-preserving shift, Onset,
Audio-to-MIDI + SMF round-trip, Biquad, ADSR, Karplus-Strong, 808 sub,
BowedString, OneNoteForger, Sampler, PatternForge, VST3 host (real fixture plugins),
WAV round-trip, `.hemproj` round-trip, ACE-Step tags + multipart +
mocked transport, ControlManifest shape/no-overlap/every-param-bound,
every sprite + clean plate present at declared size, ParamBus, MiniPng
round-trip, HitTest, EngineGlue sync, AudioIo non-silent output,
Renderer non-blank output per tab.

Any `[FAIL]` fails the build — there is no yellow light here.

## Design-system lock

Smoked obsidian `#0B0D10` · brushed gunmetal `#161A20` · titanium
borders `#2A303C` · neon cyan `#00F0FF` · warm amber `#FF8C00` ·
electric green `#00FF6A` · VU amber `#F2B134`. Canvas 1920x1080.
Every clickable control is bound to a real DSP `ParamId` at a fixed
`(x, y, w, h)`; no two controls on the same tab may overlap, enforced
by `forge_verification`. Faceplate reference renders are **never**
baked — the runtime UI composites clean plates + transparent sprites
at runtime (`src/ui/Renderer.cpp`).

## HEM Studio Vocal Rules (always on, ACE-Step bridge)

Clean dry close-mic male lead vocal only. Forbidden tags are stripped
on send: vocal fry, raspy / gravelly, female vocal, backing vocals,
parenthetical echoes, nursery-rhyme end-rhymes. The HEM Country-Trap
preset:

```
country trap crossover, Deering electric banjo, acoustic slide guitar,
fiddle, deep 808 sub bass, crisp trap hi-hats, no snare, no piano,
clean dry close-mic male lead vocal, no backing vocals
```
