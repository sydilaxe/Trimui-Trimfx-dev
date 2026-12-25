# TrimFX

A four-module FX chain for the **TrimUI Brick Pro**, built for a **USB FX send**: plug a USB
audio interface into the top port, send into its input, take the return from its output.
Both analog sticks play the effects as two X/Y pads. It also runs on the Brick and Brick
Hammer, which have no sticks, so you play the knobs with the buttons there.

```
USB in -> TONE -> MOD -> DELAY -> REVERB -> USB out
          (mastering    (unusual   (granular,   (90s-style
           / character)  modulation) rhythmic,   algorithms)
                                     reverse...)
```

**Latest release:** [v0.8.1](../../releases/tag/v0.8.1) · [all releases](../../releases).
Each release has this manual as a PDF, `TrimFX-manual.pdf`.

![The pedalboard: four pedals, the MASTER strip and the selected pedal's X/Y pads](docs/screen-board.png)

**Status: in testing.** The engine is tested on the host (every algorithm, `make test`), and the
app has run on a TrimUI Brick with MustardOS.

- Every module has several **algorithms** (L2 / R2). Each algorithm has its own controls, and each
  remembers its settings.
- **No module has a dry.** Each module's **LEVEL** (it was MIX) sets its wet (100 % = unity), and only its wet
  goes on. The dry is **MASTER > DRY** alone, off by default, so the return carries only the
  effect. It's timed to line up with the effects, so turning it up doesn't comb-filter.
- **MASTER > ROUTE** sets what MOD, DELAY and REVERB hear:
  - **SERIES**: each one hears only the wet of the one before it, so a reverb after the delay
    hears just the echoes.
  - **SEND**: each one hears the signal from TONE plus every wet before it, and adds its own. The
    signal from TONE is taken away again at the end, exactly, so only the effects come out. A
    reverb after the delay hears the first hit and the echoes.

  A single effect sounds the same either way. Switching dips the effects for 10 ms, so it doesn't
  click. With MOD, DELAY and REVERB all bypassed, TONE's own sound comes out.
- **DELAY and REVERB bypass with trails**: the input closes and the tail rings out.
- **FREEZE**: L3 holds the delay, R3 holds the reverb, forever, with the input closed.
- The chain order of MOD, DELAY and REVERB can be changed (MASTER > ORDER). TONE always comes
  first.

## The sticks: dual X/Y

**The first four parameters of each algorithm are the PERFORM set.** They are the big knobs on the
pedal, and they sit on the sticks:

| | X (left / right) | Y (down / up) |
|---|---|---|
| **Left stick** | P1 (LX) | P2 (LY) |
| **Right stick** | P3 (RX) | P4 (RY) |

- **FOCUS** mode (the default) puts the sticks on the selected pedal's four knobs. On MASTER they
  stay on the last pedal.
- **MATRIX** mode (the **M** toggle on MASTER) puts each axis on up to **two parameters anywhere in the chain**, each
  with its own depth (-100 % to +100 %). For example, LX could open the resonators and darken
  the tone at once, and RY could lengthen the reverb and push its mix. Set this up on the
  STICKS overlay.
- **SPRING** (the default) gives an offset while you push, and the value springs back when you
  let go. **LATCH** (the **L** toggle) drags the stored setting itself, which stays where you leave it.
- **HOLD** (Y, or the **H** toggle) freezes the sticks where they are, so you can let go and keep the sound.

## MOTION: movement without hands

Three **modulators** (M1, M2, M3) move the sound by themselves, on their own page: F1 on MASTER, then L1. They keep
time with the tempo, and with a MIDI clock when one leads.

![The MOTION overlay: the morph and the three modulators](docs/screen-motion.png)

| Row | What it does |
|---|---|
| **SHAPE** | SINE, TRIANGLE, RISE, FALL, SQUARE; **RANDOM** (a new value each cycle), **DRIFT** (a slow wander), **PATTERN** (eight steps that loop); **FOLLOW INPUT** (how loud you play). A gives RANDOM, DRIFT and PATTERN new numbers |
| **RATE** | 4 bars to 1/8 triplet, on the beat, then 0.05 to 8 Hz, free. For FOLLOW INPUT it is how slowly it **lets go** |
| **MOVES**, **DEPTH** | What it moves and how far, -100 % to +100 %; two of each. A on MOVES takes **the knob you last chose on the board**; ←→ steps through everything. A on DEPTH turns it round |

Some to try: DRIFT on REVERB ROOM for a hall that never sits still; PATTERN on DELAY FEEDBACK; FOLLOW INPUT on REVERB
LEVEL with a negative depth, so the reverb ducks while you play and swells when you stop.

**MORPH** blends the whole board into another preset. **MORPH TO** picks its slot (an empty one plays its factory
preset) and **MORPH** is how far along you are: knobs and levels glide, and algorithms, footswitches and the order change
over half way. A on MORPH goes straight across. Put it on a stick (MATRIX mode, on the STICKS page), under a modulator,
or on a keyboard's **modulation wheel** (CC 1).

**LOOP** (under MORPH in the list MOVES steps through) can be moved too, by a modulator or a stick.

A knob that a modulator moves carries its tag (M1, M2, M3) on the board. All of it is saved with the preset.

## On the screen

On screen, the selected pedal's **two X/Y pads** sit under the board: a ring shows the stored
setting, a dot shows where the sticks have taken it, and a line joins them. Every knob and
slider on every pedal shows its stored value and its live one, so you see each effect's position
at once. On the Brick Pro, the stick rings light up as you push.

## The pedalboard

Everything is on one screen: a board of raw-aluminium boxes with black lettering, in signal order:
- **Four pedals**: TONE, MOD, DELAY and REVERB.
- **A master box**: IN and OUT gain, DRY, LOOP, TEMPO, ORDER, ROUTE and PRESET, the IN / OUT lights, three mini toggles
  for the sticks (M matrix, L latch, H hold) and the two joysticks.

Each pedal has:
- **four big knobs**: the PERFORM set, on the sticks
- a big **ALGORITHM** selector knob, with a punched dot for each position
- a **LEVEL** knob
- a **Dymo-tape readout** of what you are turning
- an amber **LED** with a ribbed lens: lit when on, dark when bypassed, blue when frozen
- on DELAY and REVERB, a mini **F toggle** that shows FREEZE (L3 / R3)
- a chrome **footswitch**

Each knob's pointer shows the live value. A punched dot on the metal marks the stored setting, and
a dot in the stick's colour appears while a stick moves it. The master box draws the **two
joysticks** (gimbal, boot, the stick leaning where you push it) and names what they move.

Devices, save / load / factory presets, the stick matrix and MOTION are in three **overlays**. Open them
from MASTER > SETUP or STICKS, or with HOME on the Brick Pro; L1 / R1 go from one to the next.

| Button | Action |
|---|---|
| D-pad | **Move only.** Each pedal is two knobs wide and three high (the 4 big knobs, then ALGORITHM and LEVEL), and the rows line up across the board: ←→ walk along a row and on into the next pedal, past REVERB into MASTER (← goes back to the knob you left). ↑↓ move within the pedal, wrapping round; on MASTER they run down the list and on to the M L H toggles |
| X / B | Turn the chosen control up / down (hold to speed up). On ALGORITHM: the next / previous algorithm. On a toggle: up (1) / down (0) |
| Hold L2 + X / B | Fine steps |
| A | The footswitch of the pedal you are on (bypass), at once, from any of its knobs. **Tap** it and it stays; **hold** it and the pedal is on (or off) only until you let go. On MASTER rows: open SETUP / STICKS, save to the slot, flip a toggle |
| F1 | The pop-up of where you are: the pedal's DEEP page, or SETUP on MASTER. Again: close it |
| F2 | Jump to MASTER, and back to the knob you were on |
| L1 / R1 | Previous / next pedal (then MASTER), staying on the same knob. In an overlay: switch between SETUP, STICKS and MOTION, or the box on DEEP |
| B (in an overlay) | Close it. In the overlays ↑↓ choose a row and ←→ change it |
| Y | HOLD the sticks. On MASTER's PRESET: name the preset (see [Presets](#presets)) |
| L2 / R2 | Tapped on its own: the previous / next algorithm of the pedal, as it is let go |
| R2 + L1 / R2 + R1 | **Undo / redo** the last 32 changes (see [Undo and A/B](#undo-and-ab)) |
| R2 + Y | **A/B**: over to the other board, and back. R2 + A makes the other the same as this one |
| R2 + D-pad | The **throws**, for as long as you hold them (see [Throws](#throws)) |
| R2 + START | **Record** what goes out to the card, and end it (see [Recording](#recording)) |
| L3 / R3 | FREEZE the delay / the reverb |
| SELECT | Tap tempo (RHYTHM, STUTTER). Hold for a second: MIDI LEARN on / off |
| START | Save to the current preset slot |
| HOME | Open / close SETUP (Brick Pro) |
| MENU | Quit, as it's let go (the state is saved and comes back next time) |
| Hold MENU | The audio pop-up: devices, buffer, latency test, audio mode, driver (see [Crackles, levels and the log](#crackles-levels-and-the-log)) |

![The STICKS overlay: the matrix and the sticks](docs/screen-sticks.png)

## Throws

Hold **R2** and a direction, from any page, to play the effects. Nothing on the board changes: let go and it is as it was.

| R2 + | While held |
|---|---|
| ← | **Delay throw**: the DELAY pedal the other way round. Leave it bypassed and throw a word or a snare into it; it rings on after you let go |
| → | **Reverb throw**: the same for REVERB |
| ↑ | **Build**: the delay's FEEDBACK and the reverb's DECAY climb over two seconds, and fall back when you let go |
| ↓ | **Drop**: the input and DRY are shut, and only the tails ring on |

You can let go of R2 and keep the direction held. On the template the throws are MUTE 7 and 8 and REC 7 and 8 (CC 57, 58, 67, 68), and MIDI LEARN puts
them on any pad: R2 + the direction, then the pad.

## Loop

**MASTER > LOOP** sends what the effects make back into TONE, so the reverb is saturated, folded or crushed and goes round
again. A little thickens the tail. From about half way it can sustain itself, and at the top it sings on for as long as you leave it: a limiter in the
loop keeps its level in bounds. It works with the CHAIN routing, and does nothing while MOD, DELAY and REVERB are all bypassed. It
is a good thing to put on a stick (MATRIX mode) or under FOLLOW INPUT.

## Undo and A/B

**R2 + L1** takes back the last change to the board, **R2 + R1** makes it again, and the screen says which it was. A
preset loaded over your work, a knob turned too far, a footswitch, a stick's drag (LATCH), a move of a MIDI knob: 32 of them,
kept until you quit. Turning one knob counts as one change until you pause or move on. FREEZE and HOLD are
played, so undo leaves them alone.

**R2 + Y** keeps two boards to compare. The first time, B starts as a copy of A: change it, then R2 + Y goes to and fro. The top of
the screen shows which one is on. Each has its own preset slot, so loading a preset on B compares two presets. START saves the one you are
on. **R2 + A** makes the other board the same as this one. The other board isn't kept when you quit.

## Recording

**R2 + START** records what goes out, dry signal and all, to `rec/TrimFX_001.wav` and on, in TrimFX's folder: 16-bit
stereo at 48 kHz, nothing ever written over. The top of the screen shows a red light and the time. **R2 + START** again ends
it and names the file; quitting ends it too. A battery that runs out costs the last few seconds, not the file, and an update leaves the folder alone.

## The lights (Brick Pro)

The Brick Pro's LEDs follow the effects. The top of the screen and the joysticks on MASTER show the
same lights.

- **Stick rings:** where each stick's two parameters are now, sticks included. The corner nearest
  the X/Y point glows brightest, in the colour of the box the stick plays. They breathe while HELD.
  On screen, a cross-hair inside each joystick marks the same point.
- **Top bar:** the chain in signal order, two lights per box. Each pair is that box's wet level as a
  two-step meter over a faint glow (brighter for the box on screen). A pair is dark when its box is
  bypassed (dim red if it is the box on screen) and pulses white when the box is frozen. The two ends
  flash red when the output nears clipping. `TFX_LED_BAR=meter` in `launch.sh` brings back the plain
  output meter.
- **F1 / F2:** F1 in the colour of the box on screen (bright while its pop-up is open), F2 in the colour of where it jumps to.
- **Shoulders:** the beat, at the tempo.

## MIDI control (Korg nanoKONTROL Studio)

Plug a USB MIDI controller in (through a hub, with the audio interface) and it is picked up within two
seconds. The **TRIMFX template** for the Korg nanoKONTROL Studio puts 40 controls on hardware: the
8 knobs are the eight parameters of a box, the 8 faders are the four LEVELs, IN, DRY, OUT and TEMPO,
and the buttons are the footswitches, freezes, algorithm steps, pages, presets, tap and save.
Scene 1 follows the page on screen; scenes 2-5 are TONE, MOD, DELAY and REVERB, so all 32 parameters
are a scene change away. Any controller can be mapped with **MIDI LEARN**: hold SELECT, choose a
control on the board (or press A for the footswitch, L3 / R3 for freeze...), move a MIDI one; on to
the next, B when done. See [docs/midi.md](docs/midi.md).

**MIDI clock** (SETUP > MIDI CLOCK): **FOLLOW** (the default) takes the tempo from a clock coming in (an
OP-Z, a drum machine, a DAW), averaged over the last four beats so USB's jitter doesn't make the
synced delays wobble, and its beat: once the clock has sent START, every synced LFO (MOD's SYNC on
TRIPLE, BARBERPOLE, SPIRAL, CHOIR, ORBIT, LIQUID, TIDE with ENV>RATE centred, and STRINGS) and STUTTER's
grid sit on the clock's beat, back on the downbeat at each START, the way the other apps' sequencers
follow it. After STOP, or a clock gone quiet, they run free from where they were. DRIFT's voices keep
their own rates. SETUP shows **FOLLOW: IN 120.0 BPM, ON ITS BEAT** while it does. **SEND** sends TrimFX's tempo out as clock (with start and stop), steady from a
thread of its own. **OFF** does neither. The choice is kept in `midiclock.txt`.

![The TRIMFX template](docs/midi-template.svg)

## The modules

The first four parameters of every algorithm, in **bold**, are on the sticks.

### TONE: mastering and character

| Algorithm | Parameters | What it is |
|---|---|---|
| LONDON | **TILT, FILTER, COLOUR, CRUSH**, TONE, GLUE, LOUD, WIDTH | 60s studio master: warm shelves, slow tube glue, transformer |
| PUNCH | same | NY punch: big lows, fast bus compressor, parallel squash, clipper |
| CLEAN | same | modern: tilt, 3-band glue, saturated air band |
| LACQUER | same | cutting room: warm curve, mono bass, tamed top |
| CASSETTE | **SATURATE, WOW, AGE, DROPOUT**, TILT, HISS, BIAS, WIDTH | worn tape |
| SAMPLER | **BITS, RATE, FILTER, RESO**, DRIVE, JITTER, TILT, WIDTH | old 12-bit sampler: aliasing, jittery clock, resonant filter |
| TUBE | **DRIVE, WARMTH, AIR, SAG**, BIAS, MIDS, TILT, WIDTH | asymmetric triode stage that breathes under load |
| FOLD | **FOLD, SYMMETRY, TONE, BLEND**, RECTIFY, SUB, TILT, WIDTH | wavefolder, rectifier, sub-octave |

The four mastering chains are the engine from [SP-1 Master](https://github.com/sydilaxe/SP-1Master-dev).
Each runs a look-ahead limiter, and FILTER / CRUSH come from its crush page.

### MOD: unusual modulation

| Algorithm | Parameters | What it is |
|---|---|---|
| TRIPLE | **FREQ 1, FREQ 2, FREQ 3, RESO**, LFO RATE, LFO DEPTH, PAN LINK, LFO SHAPE | Korg PS-3100 / 3200-style resonators (below) |
| BARBERPOLE | **SPEED, RESO, DEPTH, STEREO**, STAGES, CENTRE, DRIFT, NOTCH | an endless phaser: the notches rise (or fall) forever |
| SPIRAL | **SHIFT, FEEDBACK, TIME, SPREAD**, LFO RATE, LFO DEPTH, TONE, RING | a frequency shifter in a feedback delay: each repeat shifts again |
| CHOIR | **VOWEL, RATE, DEPTH, RESO**, THROAT, DRIFT, DRIVE, STEREO | an a-e-i-o-u formant morph that breathes and drifts |
| DRIFT | **DEPTH, RATE, VOICES, SPREAD**, WANDER, FEEDBACK, TONE, BASE | six wandering tape voices |
| ORBIT | **SPEED, RADIUS, SHAPE, SATELLITE**, DISTANCE, WIDTH, WOBBLE | the sound circles you, with Doppler, distance and a counter-rotating satellite |
| LIQUID | **SPEED, INTENSITY, THROB, VIBRATO**, CENTRE, FEEDBACK, STEREO, WARMTH | a photocell vibe whose lamp glows and fades unevenly |
| TIDE | **RATE, DEPTH, ENV>RATE, HARMONIC**, CROSSOVER, SHAPE, PAN, ENV>DEPTH | a harmonic tremolo that speeds up (or deepens) as you play harder |
| STRINGS | **Q, FEEDBACK, SPECTRUM, SCAN**, SCAN RATE, STEREO, WARP, VACTROL | Jürgen Haible's String Filter: 40 fixed band-passes (below) |
| SPECTRAL | **BLUR, RIPPLE, SPEED, THIN**, BANDS, SHARP, STEREO, SCATTER | the sound taken apart into 1024 bands (below) |

**TRIPLE** follows the PS-3100 / 3200 resonators:
- Three resonant band-passes in parallel. Each resonator's resonance is held back by a soft,
  diode-like limit, as in the KORG-35 filters on the PS-3200 voice card.
- Each resonator is voiced a little differently, after the card's COLOR resistors
  (120k / 100k / 82k).
- One LFO sweeps all three, a third of a cycle apart. The **same LFO value moves each resonator's
  place in the stereo field**, by the **PAN LINK** amount:
  - 0: they sit fixed left, centre and right.
  - Positive: the pan follows the sweep.
  - Negative: the pan moves against the sweep.
- LFO shapes: sine, triangle, square, sample-and-hold, drift.

**STRINGS** follows the board files of Jürgen Haible's String Filter:
- **40 fixed band-passes** at the two boards' printed centre frequencies, interleaved: 43.5, 50.4,
  58.4, 67.8 … 11980, 13890 Hz. That is one band every ~2.6 semitones.
- **Odd bands go to one side and even bands to the other**, as the two boards come out separately.
  STEREO sets how far apart the sides are.
- **One Q for the whole bank**, as the LM394-controlled Q_CV sets it on the board.
- **FEEDBACK** runs round the bank (the board's Feed input), held by a **vactrol-like limiter**
  (the VTL5C3): quick to grab, slow to let go.
- Two additions that aren't on the board:
  - **SCAN** moves a formant window across the bands.
  - **WARP** scales all forty frequencies together.

**SPECTRAL** works on the sound's spectrum rather than the sound:
- **BLUR** lets each band linger, up to 5 seconds, at the pitch it had: chords melt into each other.
- **RIPPLE** cuts waves into the spectrum, and **SPEED** makes them rise or fall for ever (still in the middle). **BANDS**
  is how many there are to the octave, **SHARP** how narrow, **STEREO** how far apart left and right are.
- **THIN**, to the right, keeps only the tones, like glass; to the left, only the breath and noise between them.
- **SCATTER** lets each band take the new sound only now and then, so it sparkles.
- What comes out is 43 ms late, which an effect like this needs to hear pitch.

### DELAY

| Algorithm | Parameters | What it is |
|---|---|---|
| GRANULAR | **TIME, FEEDBACK, PITCH, DENSITY**, SIZE, SPRAY, REVERSE, SPARKLE | a grain cloud from the delay memory: pitch, spray, reverse grains, octave sparkle |
| RHYTHM | **DIVISION, FEEDBACK, PATTERN, TONE**, SWING, SPREAD, WOBBLE, DIFFUSE | tempo-synced tap patterns, from echo and ping-pong to clave, euclid and cascade |
| REVERSO | **TIME, FEEDBACK, DIRECTION, SMEAR**, DRIFT, TONE, SPREAD, SWELL | forward and reverse heads: the repeats flip direction, smear and swell |
| TAPE | **TIME, FEEDBACK, HEADS, WOW**, FLUTTER, AGE, DRIVE, SPREAD | a three-head tape echo; feedback past unity is caught by the tape |
| SHIMMER | **TIME, FEEDBACK, INTERVAL, SHIFT**, TONE, DIFFUSE, SPREAD, DRIFT | every repeat climbs (or falls) an interval |
| CLOUD | **TIME, FEEDBACK, DIFFUSION, MOD**, TONE, SPREAD, BLOOM, DUCK | four cross-coupled wandering echoes that bloom into haze and duck as you play |
| STUTTER | **DIVISION, CHANCE, REPEATS, PITCH**, REVERSE, DECAY, GATE, SPREAD | a beat-repeat that catches slices on the grid, pitches them and flips them |
| DUB | **TIME, FEEDBACK, FILTER, RESO**, TYPE, DRIVE, SPREAD, WOBBLE | a dub echo through a filter that morphs from low-pass to band-pass to high-pass |
| PRISM | **TIME, FEEDBACK, SPREAD, TILT**, PAN, DIFFUSE, DRIFT, WIDTH | the repeats split into four bands, each with its own time: lows late and highs early (or the other way), so each echo smears apart into its colours |
| ERODE | **TIME, FEEDBACK, ERODE, GRIT**, TONE, DROPOUTS, SPREAD, WOBBLE | a failing digital memory: each pass is sampled slower, keeps fewer bits and drops out now and then, so the repeats crumble into dust |

### REVERB: late-80s / 90s algorithms

Every algorithm except MIDIVERB has **PRE-DELAY** (up to 500 ms) and **COLOR**. COLOR sets the
converters' era: 70s (narrow band, few bits), 80s, 90s, then NOW (full band).

| Algorithm | Parameters | What it is |
|---|---|---|
| CONCERT | **DECAY, SIZE, DAMP, MOD**, PRE-DELAY, COLOR, BASS, DIFFUSION | a Lexicon-style figure-eight hall tank with "spin and wander" chorus |
| PLATE | same | the same tank, small, dense and bright |
| CHAMBER 8X8 | **DECAY, SIZE, DAMP, MOD**, PRE-DELAY, COLOR, EARLY, PATTERN | an early-reflection pattern (room, hall, cathedral, slapback) into an 8×8 Hadamard FDN |
| SPACE | **DECAY, SIZE, DAMP, MOD**, PRE-DELAY, COLOR, MODE, DENSITY | URSA Major Space Station-style recirculating taps: metallic, fluttering |
| CLASSIC | **DECAY, ROOM, HI DAMP, MOD**, PRE-DELAY, COLOR, EARLY, LOW CUT | 16 combs, a 7-tap early pattern and 3 diffusers |
| BLOOM | **DECAY, SIZE, DAMP**, PRE-DELAY, COLOR, DIFFUSION, TYPE | the adjustable Alesis MidiVerb II Bloom, which swells instead of starting dense |
| MIDIVERB | **TYPE, LOW CUT, HIGH CUT, WIDTH** | the MidiVerb II Bloom programs 45 / 49, emulated exactly |
| HALO | **DECAY, SIZE, DAMP, MOD**, PRE-DELAY, COLOR, SHIMMER, INTERVAL | shimmer: every pass climbs an interval |
| SPRING | **DECAY, TENSION, DAMP, WOBBLE**, PRE-DELAY, COLOR, DRIP, DRIVE | two dispersive springs: drips, wobble, tube driver |
| INVERSE | **TIME, SHAPE, DAMP**, PRE-DELAY, COLOR, DENSITY, SPREAD | non-linear: swells up (inverse) or is cut off (gated) |
| TEMPLE | **DECAY, ROOT, DAMP, DRIFT**, PRE-DELAY, COLOR, DIFFUSION, CHORD | a room tuned to a chord (octaves, fifths, minor 7, major 7, sus, whole tone, pelog, cluster) on a root from C1 to C4: the tail rings in harmony |
| NEBULA | **DECAY, SIZE, DAMP, SCATTER**, PRE-DELAY, COLOR, DENSITY, OCTAVES | a granular reverb: grains scattered from the last seconds, pitch-smeared, now and then an octave, fed back into the cloud |

## DEEP pop-ups

Every algorithm has a **DEEP pop-up** for everything past its four big knobs: the settings you set
once rather than play. Press **F1** on a pedal to open it (F1 or B closes it). Its controls sit in two
columns, side by side; ↑↓ run down the left one and on into the right one. L1 / R1 step through the
four boxes; ←→ changes a setting; **A** puts it back to its default. A `*` marks what has been changed. Each page belongs to its algorithm:
switch the algorithm and the page changes with it, and every algorithm keeps its own settings. At
their defaults the DEEP settings sound exactly as TrimFX did before they existed.

The stick matrix can also aim at a DEEP setting. So can MIDI: hold SELECT on the DEEP pop-up to learn
one; scene 1's knobs move the DEEP pop-up while it is open; channels 6-9 move TONE, MOD, DELAY and
REVERB's DEEP settings.

**SYNC** locks a rate (or a delay time) to the tempo: FREE, 4 / 2 / 1 bars, or a note value.
**DUCK** turns the delay's repeats or the reverb's tail down while you play, and lets them bloom
in the gaps.

The pop-up holds the algorithm's parameters 5-8 (in the tables under [The modules](#the-modules)),
then the ones below. To keep each pop-up to eight controls, a few are left off it: **DUCK** on GRANULAR,
TAPE and CLASSIC, and **DUCK** and **WIDTH** on CONCERT, PLATE, CHAMBER 8X8, HALO and SPRING. They stay
where they are (the default, or a preset's setting), and MIDI and the stick matrix still reach them.
TRIPLE keeps all eleven of its own.

| TONE | DEEP |
|---|---|
| LONDON, PUNCH, CLEAN, LACQUER | GLUE SPEED, LIMIT RELEASE (SP-1 Master's page 2), CRUSH BITS, CRUSH RATE |
| CASSETTE | WOW RATE, FLUTTER RATE, DROPOUT RATE, HEAD BUMP |
| SAMPLER | FILTER TYPE (low / band / high pass), ANTI-ALIAS, TRACK (the filter follows the rate) |
| TUBE | WARM FREQ, AIR FREQ, MID FREQ, SAG SPEED |
| FOLD | SUB TRACK, RECT BIAS, SMOOTH |

| MOD | DEEP |
|---|---|
| TRIPLE | PHASE (how far apart the three LFOs run), SYNC, ENV>FREQ (playing moves the filters), CARDS (how differently the three PS-3200 cards are voiced), DIODES (how soon the resonance is held back), WIDTH, RESPONSE (band / low / high pass) |
| BARBERPOLE | SYNC, DRIFT RATE, FB TONE |
| SPIRAL | SYNC, LOOP LOW CUT, SATURATE |
| CHOIR | SYNC, DRIFT RATE, HIGH FORMANT, BREATH (a whisper through the formants) |
| DRIFT | SYNC, SPREAD RATES, CROSS |
| ORBIT | SYNC, DARKEST, SAT RATIO |
| LIQUID | SYNC, CELLS (how unmatched the photocells are), LAMP SPEED |
| TIDE | SYNC, ENV SPEED, SLOPE |
| SPECTRAL | SYNC (SPEED's, in its direction) |
| STRINGS | SCAN SYNC, SPLIT (odd / even as on the boards, lows / highs, all centre), SCAN WIDTH, VAC ATTACK |

| DELAY | DEEP |
|---|---|
| GRANULAR | SYNC, DUCK, ENVELOPE (bell .. flat grains), FB TONE, DETUNE |
| RHYTHM | DUCK, WOBBLE RATE, ACCENT |
| REVERSO | SYNC, DUCK, SPLICE, DRIFT RATE |
| TAPE | SYNC, DUCK, WOW RATE, FLUTTER RATE, SPACING (of the three heads) |
| SHIMMER | SYNC, DUCK, WINDOW, DRIFT RATE |
| CLOUD | SYNC, DUCK RELEASE, WANDER RATE |
| STUTTER | FADE, LOOK BACK (catch the slice 1-4 slices ago) |
| DUB | SYNC, DUCK, WOBBLE RATE |
| PRISM | SYNC, DUCK |
| ERODE | SYNC, DUCK, HISS |

| REVERB | DEEP |
|---|---|
| CONCERT, PLATE | X-OVER (where BASS takes over), SPIN RATE, WANDER, TANK DIFF, DUCK, WIDTH |
| CHAMBER 8X8 | X-OVER, LOW DECAY, DIFFUSION, WANDER RATE, DUCK, WIDTH |
| SPACE | WANDER RATE, DRIVE, DUCK, WIDTH |
| CLASSIC | WANDER RATE, DIFFUSER, STEREO, DUCK, WIDTH |
| BLOOM | DUCK, WIDTH |
| MIDIVERB | DUCK |
| HALO | X-OVER, SPIN RATE, DIFFUSION, WINDOW (the shifter's), DUCK, WIDTH |
| SPRING | LOW CUT, PAIR (the second spring's length), WOBBLE RATE, CHIRP, DUCK, WIDTH |
| INVERSE | TAPS, JITTER, DUCK, WIDTH |
| TEMPLE | SPREAD (left and right apart in pitch), DUCK, WIDTH |
| NEBULA | REVERSE, DIFFUSION, DUCK, WIDTH |

![A DEEP pop-up](docs/screen-deep.png)

## Presets

- **START** saves to the current slot (1-16) as `presets/slotNN.txt`, in plain text.
- **Y on MASTER > PRESET** (or on SAVE or LOAD in SETUP) names the preset. The name goes into the slot at once and leaves its saved
  settings alone; an empty slot is saved to as well.
- **MASTER > PRESET** (X / B) or a MIDI controller's MARKER < > steps through the slots, and a **MIDI program change** (1-16, any channel) goes straight to one. An empty slot plays one of the 8 factory presets: DREAM SEND,
  ASCENSION, PS RITUAL, DUST TAPE, BLOOM CATHEDRAL, STATION CHANT, FULL WET CLOUD and MIRROR WORLD.
- The whole state, including the stick matrix and MOTION, is kept in `state.txt` and comes back at the next
  start.

## The speaker stays out of it

On an FX send the return must go back to the interface and nowhere else. TrimFX opens the USB
interface's output by name, not the system's default. If there is no USB output (none plugged in,
or it is pulled out mid-set), the default output is opened but kept **silent**. The top bar says
`NO USB OUT: SPEAKER MUTED`, so the internal speaker never plays the effect and the mic never feeds
it back. To use the speaker or headphones on purpose, choose them on the audio pop-up's **OUTPUT** (hold MENU), or set
`TFX_AUDIO=internal` in `launch.sh`. An interface whose SDL name lacks "USB" is still recognised:
TrimFX matches it against the cards the kernel's USB audio driver runs (`/proc/asound/cards`).

## Installing (MustardOS)

1. Get `TrimFX-mustardos.muxapp` from a release, or build it (`make package`).
2. Copy it into `ARCHIVE/` on the SD card.
3. Install it from **Applications > Archive Manager**.

You can also run `make install SD=/path/to/card`.

Plug the USB interface into the **top** USB-C port; use a powered hub if the interface draws
more than ~500 mA. The first USB capture and playback devices are picked automatically, and
the audio pop-up (hold MENU) chooses others. `launch.sh` lists the settings, such as a smaller buffer
for lower latency.

## Building

```bash
pip install ziglang==0.14.1
```

```bash
make package
```

```bash
make test
```

`make package` cross-compiles for the Brick (aarch64, glibc 2.28, against the firmware's own
SDL2) and writes the `.muxapp`. `make test` runs the engine tests. Also:
- `make desktop` builds for this computer (needs `libsdl2-dev`). Run it with
  `TFX_WINDOWED=1 build/desktop/trimfx`; the keyboard stands in for the buttons, and `i j k l`
  and the numpad act as the sticks.
- `make shots` saves screenshots of every page.
- `make manual` prints the PDF manual, `build/TrimFX-manual.pdf`, from this README and `docs/midi.md` with
  those screens. It needs `pip install markdown-it-py` and Chrome or Chromium (`CHROME=` for one that isn't found).
- `make navtest` presses the board's buttons and loads damaged files, and checks what comes of it.
- `make wavs` writes a WAV of every algorithm on a test signal.

## Crackles, levels and the log

**Levels:** the MASTER box shows the input and output, left and right, from -48 dB to 0 (green, amber
from -12, red from -3). Each meter has a peak hold and a clip light that stays lit for 2 s. The input
clip light means the interface's input itself is overloaded: turn its gain down. The output clip light
means TrimFX's output is hitting full scale: turn MASTER > OUT down. The top bar says
**INPUT DROPOUT** for 3 s whenever the input ran dry or had to skip.

**USB audio** is handled by `lib/brickio` (shared with the other TrimUI apps; see
[lib/brickio/README.md](lib/brickio/README.md)). In short:
- it picks the USB interface first and opens it **direct** (not through ALSA's shared path, whose
  1024-frame periods add about 60 ms);
- it runs 32-bit float, so a 24-bit / 48 kHz interface keeps its 24 bits;
- it offers each channel pair of a multichannel interface;
- input and output can be different interfaces. **One interface both ways is best for real-time
  playing: DUPLEX.** Its input and output run together on its one clock, from one thread: a period
  in, the effects, the same period out. No cushion, no resampling (bit for bit). The round trip is
  3 periods: about 4 ms at 64 frames, 8 ms at 128, plus the interface's own converters. The log says
  DUPLEX on the INPUT line. `TFX_DUPLEX=0` in `launch.sh` turns it off; `TFX_PERIODS=3` keeps a
  period more queued, for an interface that drops out at 2;
- the output thread (the effects) and the input thread each keep to a core of their own, the input
  at the higher priority so it never misses a period (`TFX_PIN=0` in `launch.sh` turns this off);
- the audio threads run at real-time priority, and a device that stops is reopened;
- the audio pop-up's **LATENCY** (under its MORE row) measures the true round trip: patch a cable from the interface's output
  to its input and press A. The effects go quiet for about 2 s; the result shows on the pop-up and in the log.

**The audio pop-up** (hold **MENU** anywhere, or A on **SETUP > AUDIO**) has the sound settings, the same
in every TrimUI app on brickio. The effects keep running under it. Up / down choose a row, left / right (or
Y / X) change it, A runs it, B or MENU closes it:
- **OUTPUT / INPUT:** AUTO, or a device.
- **OUT CH / IN CH:** the pair on a multichannel interface (under MULTICHANNEL CHAIN).
- **CLOCK, USB MIDI, IPAD USB:** shown when they apply (below).
- **BUFFER:** AUTO, or 32-2048 frames, with the delay it makes. AUTO starts at 256 frames (about 30 ms
  round trip). It matches a longer period if the interface has one, and grows a step if the output keeps
  running dry. **A keeps the buffer running now** (AUTO's, after it grew) as that interface's own, so the
  next start begins with one that works.
- **MORE:** A opens it, B goes back. It has what is set once, and the status in full:
  - **LATENCY:** the round trip, with a cable (above).
  - **AUDIO MODE:** the processor at full speed, interrupts off the audio cores: OFF at once, ON from
    the next start.
  - **DRIVER:** brickio's newer USB audio driver (NEW) or the kernel's own (BUILT-IN), from the next start.
- **TRIMFX > ROUTING:** the routing preset (CHAIN, PER EFFECT, PARALLEL): left / right change it, A opens the
  full routing page (also on **MASTER > ROUTE**), below.

Under the rows, one line says how it runs (OK or CHECK, the delay, the rate, the dropouts); MORE has all of it: the
path (DUPLEX, DIRECT or SHARED), the format the hardware runs, the underruns, real-time on or not. Every choice is kept in `audio.txt` for the next time;
`TFX_TUNE`, `TFX_DRIVER` and `TFX_BUFFER` in `launch.sh` still win. SETUP's **AUDIO** row shows the
output and buffer, and the lines under SETUP still show the hardware and the counters.

<!-- brickio popup-rows: this text is brickio's (docs/popup-rows.md), the same in every app; change it there -->
**CLOCK, USB MIDI, IPAD USB and BRICK AUDIO** are rows of the audio pop-up that show only when they apply, the last
three on the page its **MORE** row opens (A; B goes back):

- **CLOCK**, for an interface with more than one clock source, such as the MCHStreamer: INTERNAL (its own) or ADAT
  (the clock on its ADAT input). **CLOCK ... NOT LOCKED** comes up when the chosen one has no signal: with ADAT, the
  device at the other end of the optical cable must be on and sending.
- **USB MIDI**, when the output is an interface with MIDI of its own: OFF leaves that interface's MIDI alone, notes and
  clock both ways. It is for one whose MIDI makes the sound stall, such as the bluebox. Other MIDI devices keep working.
- **IPAD USB** joins an iPad to the Brick's **bottom** USB-C port, with nothing to install on the iPad:
  - **RECORD**: the iPad records the app. Choose the Brick as the input in AUM, GarageBand or another audio app. The
    app plays on through its own output too.
  - **RECORD 4 CH** and **RECORD 8 CH**, in the apps with a ROUTING page: the iPad records outputs 1-4 or 1-8, each on
    its own, as ROUTING sends them, even with a stereo interface. That one plays outputs 1-2 only: a part sent to 3-4
    is heard there only if ROUTING keeps it in the mix.
  - **SAMPLE**: what the iPad plays is the app's input, in place of the interface's. Choose the Brick as the iPad's
    output.
  - **SAMPLE 4 CH** and **SAMPLE 8 CH**, in the apps with a ROUTING page: the iPad's channels are inputs 1-4 or 1-8,
    each one for ROUTING to pick, in place of the interface's inputs of those numbers. In AUM, send tracks to the
    Brick's outputs 1-2, 3-4 and so on.
  - MIDI goes both ways in either. Sound goes one way at a time, which is the port's limit.
  - The row says **plug in the iPad** until the iPad is there, then **iPad connected**. It is OFF each time the app
    starts. The clock link between Bricks uses the same port, so an app that has one stops following over it until
    this is OFF again.
  - Tried on a Brick Pro; not yet on a Brick or Brick Hammer.
- **BRICK AUDIO** plays one Brick into another, over the cable of the clock link: a powered USB hub in the **top** port
  of the Brick that sends, and the **bottom** port of the Brick that listens in that hub.
  - **SEND**: the app's output goes to every Brick listening. The app plays on through its own output too.
  - **LISTEN**: the other Brick's sound is the app's input, in place of the interface's.
  - The row says **link a Brick** until the other one is there, then the name of its app. Both need the same sample
    rate; the row says so when they differ, and nothing is played until they agree.
  - It is OFF each time the app starts. LISTEN and IPAD USB use the same port: turning one on turns the other off.
  - Not yet tried on two Bricks.

CLOCK and USB MIDI are kept for each interface, in `audio.txt`: `clock@<vendor:product>=internal` or `=adat`, and
`midi@<vendor:product>=off`.
<!-- end brickio popup-rows -->

**The ROUTING page** (A on **MASTER > ROUTE**) says what each module hears and where it goes, on a
multichannel interface (a MixPre-6's six inputs, say). It is brickio's routing page, the same in every app
(`lib/brickio/uaroute.h`). Kept in `routing.txt`, for the device, not the preset, one line a module
(`DELAY=in:3-4 out:3-4 keep`; the first version's numbers are still read). The modules are listed in signal
order (TONE, then ORDER's three), each with its rows:
- **IN:** **FROM** the module before it (the first: the main input), as the chain always has; **MAIN IN**, the
  pair chosen on the audio pop-up (IN CH); an input pair (**IN 1-2** .. **7-8**); or one input channel
  (**IN 1** .. **IN 8**).
- **MONO IN** (for a one-channel input): **STEREO OUT (MISO)**, the default: the one channel feeds both sides
  and the module's stereo comes out; or **MONO OUT**: its output summed back to mono.
- **OUT:** **ON TO** the next module (it says **MAIN OUT** when the next one takes an input of its own, and
  after the last); **MAIN OUT**, into the main mix, MASTER, out on the audio pop-up's OUT CH pair; an output
  pair; or one output channel (both sides summed). A module out on its own has MASTER's IN, OUT, DRY and
  safety limiter of its own.
- **IN MAIN MIX** (for a module out on its own): **YES**, it goes into the main mix as well; **NO** (the
  default), it leaves it.

**PRESET** sets them all: **CHAIN** (the default: the four in a chain, with ROUTE's SERIES / SEND), **PER
EFFECT** (each module its own insert, side by side: TONE in and out on 1-2, MOD 3-4, DELAY 5-6, REVERB 7-8),
**PARALLEL** (each module from the main input, into the main mix). Anything else shows as CUSTOM. A module
that's off passes what it hears straight on. An input the interface hasn't is silence (**NOT ON THIS
INTERFACE**); an output it hasn't goes into the main mix (**NOT HERE: INTO MAIN**). SERIES / SEND applies to the
CHAIN preset only; elsewhere it's SERIES. Away from CHAIN, each pedal shows its own **IN** and **OUT** meters
under its name (as MASTER's). A change dips the sound for 10 ms, so it can be made while playing.

The top bar says **AUDIO DROPOUT** for 3 s whenever the input ran dry or skipped, or the output was
late.

**The log:** everything goes to `log.txt` in the app folder (`MUOS/application/TrimFX/log.txt` on
the card). **SETUP > LOG** sets how much: BASIC writes a status line every 10 s, DETAIL every second
plus every button and MIDI message. `TFX_LOG=2` in `launch.sh` starts in DETAIL. The lines to read:

| Line | What it says |
|---|---|
| `AUDIO` | the devices opened (DIRECT or shared), their channels and rates, the buffer, real-time priority, every reopen |
| `HW` | what the hardware really runs at, from the kernel: the format (`S16_LE`, `S24_3LE`, `S32_LE`), rate, period |
| `STAT` | the audio thread's load (avg / peak), **dropouts** (the output ran dry: a bigger `TFX_BUFFER` helps), the longest gap between callbacks |
| `INPUT` | since the last line: input **underruns** and **skips** (the USB input's timing), **output dropouts**, **input clips**, **output clips**; the cushion, the drift followed, the latency, the buffer, DIRECT or shared |
| `LEVEL` | how hot each stage ran since the last line, in dBFS (0 = full scale): the input, each module's output, and what went into the safety limiter |
| `LIMIT` | the safety limiter at the end cut in (at about -1 dBFS): each cut can be heard as a click. Turn MASTER > OUT, or the hot module, down |
| `JUMP` | a click made inside TrimFX's own output |
| `HINT` | what to change, when the log sees a problem |

A crackle with none of these counting (no dropouts, underruns, skips, clips, LIMIT or JUMP lines) happens
after TrimFX, in the driver or the interface. To share a log, play until it crackles, quit TrimFX
(MENU), and send `log.txt`.

## Updates

TrimFX updates itself from this repository's latest GitHub release, like Conduit, Columbia Street and
Jaffedrone. A few seconds after it starts (once Wi-Fi is up), it asks GitHub for the latest release,
retrying every minute up to five times. If a newer version is out, a prompt comes up over the board
while the sound carries on. **A** downloads it, checks it and swaps the new files in, then TrimFX
restarts as the new version. **B** waits; **SETUP > UPDATES** offers it again, or checks by hand.
An update never touches your preset slots, `state.txt`, `midimap.txt`, `routing.txt`, `midiclock.txt` or the log. A download that
fails or is damaged changes nothing. `TFX_UPDATE=0` in `launch.sh` turns the check off.

## Releasing

CI (`.github/workflows/build.yml`) builds the MustardOS package and runs the tests on every push.
To publish a release, set the new version in `TFX_VERSION` (`src/update.h`) and in the
**Latest release** line at the top, merge that, then push a tag:

```bash
git tag v0.3.2
git push origin v0.3.2
```

or run **Actions > build > Run workflow** with the tag in `release_tag`, or create a release on the
website. The tag must look like `v1.2.3`. The release is built as that version (`make VERSION=1.2.3`),
which the app compares with newer release tags. CI stops a release whose tag isn't the source's version, then checks
the package (aarch64, glibc 2.28 or older, the files inside, the version) and publishes a full release
marked Latest (the updater reads GitHub's latest release, which skips pre-releases), with
`TrimFX-mustardos.muxapp`, its SHA-256, the PDF manual, and `.github/release-notes.md` as the notes. Running again for
the same tag replaces the files.

For releases to reach installed copies, keep three things the same:
- they must be full releases marked Latest, tagged `v<number>...` higher than the last (the release
  workflow does this);
- the package must stay named `TrimFX-mustardos.muxapp`;
- the app must stay in its `TrimFX/` folder.

`make update-test` (CI runs it) installs a fake release over a test folder, end to end.

`TFX_VERSION` is also the version of untagged builds: behind the latest release, a local build would offer an
update to itself. So CI fails when it differs from the **Latest release** line, or is behind the newest tag.

## Credits and licence

TrimFX is GPL-3.0-or-later (`LICENSE`). It builds on:

- **Conduit** (sydilaxe, GPL-3): the MidiVerb II Bloom emulation, exact and adjustable. That code
  follows thement's [midiverb_emulator](https://github.com/thement/midiverb_emulator) analysis.
- **SP-1 Master** (sydilaxe, MIT, `src/master/`): the four mastering chains.
- **BrickIO** (sydilaxe, GPL-3, `lib/brickio/`): the audio, MIDI, clock, performance log and self-updater,
  which uses **Mbed TLS** 3.6.7 (Apache-2.0, fetched at build time from its pinned release;
  `LICENSE-mbedtls.txt` ships in the package) and the Mozilla CA bundle (`cacert.pem`, MPL-2.0).
- **Trimui-Brick-Resources / Jaffedrone** (sydilaxe): input, LEDs, drawing and font (Noto Sans Mono, OFL), the SDL2 headers and the build approach.
- **ClassicReverb RE-04** (AnClark, GPL-3): CLASSIC uses its reverse-engineered structure and
  constants (Kjaerhus Classic Reverb).
- **Ideas, not code**:
  - Jürgen Haible's PolyKorg / PS-3200 material and the PS-3200 voice card schematic (TRIPLE), and
    his String Filter board files (STRINGS: the forty centre frequencies and the structure).
  - MAI_verb and HybridReverb2 (the hybrid early + FDN chamber).
  - Dattorro's published plate topology (CONCERT / PLATE / HALO).
  - Valhalla VintageVerb's idea of a "color" era control.
  - The URSA Major Space Station and Lexicon's spin-and-wander (SPACE, CONCERT).
  - PiPedal (snapshot-style preset recall).
