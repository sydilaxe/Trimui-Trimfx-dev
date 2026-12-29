TrimFX, a four-module FX chain (TONE → MOD → DELAY → REVERB) for a USB FX send on the TrimUI Brick Pro,
Brick and Brick Hammer running MustardOS. The Brick Pro's two sticks play the effects as X/Y pads.

**The manual:** `TrimFX-manual.pdf` below is this version's manual (every control, algorithm and page, with
screens, and the MIDI map), made from the README at this release.

**Install on MustardOS**

Copy `TrimFX-mustardos.muxapp` into the `ARCHIVE` folder of the first SD card, install it from
**Applications → Archive Manager**, then open **Applications → TrimFX**. Installing over an older
version keeps your preset slots, `state.txt`, `midimap.txt`, `audio.txt`, `routing.txt` and the log. Installed copies
also update themselves from here (**SETUP → UPDATES**).

**Fixed in 0.8.3**
- **TrimFX no longer takes its own output as its input** with no USB interface plugged in. It muted the speaker then, so this was heard only
  with an output chosen by hand. Now there is no input, unless you choose one by name (BrickIO 0.10.2).

**New in 0.8.2**
- **The audio pop-up is one page** (hold MENU). What is set once, like LATENCY, AUDIO MODE and DRIVER, is on the page its **MORE** row
  opens, with the status in full.
- **The Roland E-4** goes to the newer USB audio driver by itself; it was silent on the built-in one. The switch by itself
  hasn't been tried on an E-4 yet.
- **An interface that stops answering no longer freezes the app.**
- **Fewer needless buffer changes**: AUTO's buffer no longer grows because an interface was unplugged (BrickIO 0.10.0).
- A loading screen while TrimFX starts.

**Fixed in 0.8.1**
- **Faders 6 and 7 of the nanoKONTROL Studio template were swapped**: CC 36 is DRY and CC 37 is OUT now, as the template and the
  manual say. If you had learned a control before, your own `midimap.txt` is
  kept as it is: SETUP > MIDI MAP (A) puts the template back in its place.
- **Fewer dropouts on some USB interfaces**: one that asks for more sound than it sends (a 1010music bluebox, for one) no longer
  runs the output dry (BrickIO 0.9.7).

**New in 0.8: undo, A/B and recording**
- **R2 + L1 / R1**: undo / redo, the last 32 changes, each one named. FREEZE and HOLD are played, so it leaves them alone, and a
  tempo TrimFX is following too.
- **R2 + Y**: A/B, over to a second board and back. **R2 + A** makes the other the same as this one.
- **R2 + START** records what goes out to `rec/TrimFX_001.wav` and on, and ends it.
- R2 on its own still picks the next algorithm, now as you let go.

**New in 0.8: SPECTRAL, LOOP, and throws while held**
- **SPECTRAL**, a tenth MOD algorithm, on 1024 bands of the sound: BLUR melts chords into each other, RIPPLE and SPEED sweep
  waves through them, THIN keeps the tones or the noise. It comes out 43 ms late.
- **MASTER > LOOP** sends the end of the effects back into TONE, up to sustaining itself (CHAIN routing only).
- **R2 + D-pad, held**: left a delay throw, right a reverb throw, up a build, down a drop. The board itself isn't changed.
- **Hold A**: the pedal is on (or off) only until you let go. A tap works as before.
- **Y on MASTER > PRESET** (or on SAVE / LOAD in SETUP) names the preset.
- The throws are on the MIDI template. A `midimap.txt` you already have keeps its own mappings: load the template again, or
  learn them.

**Also in 0.8**
- **BRICK AUDIO** on the audio pop-up: one Brick plays into another over USB. SEND plays this app into every Brick listening;
  LISTEN makes the other Brick this one's input. It needs a powered hub, and hasn't been tried on two Bricks yet.
- **IPAD USB** also has 4 and 8 channels each way (RECORD 4 CH / 8 CH, SAMPLE 4 CH / 8 CH).
- L2 no longer changes the algorithm while you assign it in MIDI LEARN, or behind the audio pop-up or the update prompt.
- The updater is now the one every sydilaxe app shares. It takes over from the update after this one.

**New in 0.7: MOTION, movement without hands**
- **Three modulators** (F1 on MASTER, then L1), each moving up to two settings: waves, RANDOM, DRIFT, an eight-step
  PATTERN, or FOLLOW INPUT (how loud you play). They run on the tempo, on a MIDI clock that leads, or free.
- **MORPH** blends the whole board into another preset: by hand, from a stick, a modulator or a keyboard's modulation
  wheel (CC 1).
- A MIDI program change loads its preset slot. MOTION is saved with the preset.

**Also new in 0.7**
- **Lettering that can be read**: solid black names on the metal, heavier text, and stick names, tags and readouts that
  are no longer cut off.
- **The manual as a PDF** with each release.

**Fixed in 0.7**
- **A full SD card no longer costs a preset, the MIDI map or the settings**: the last good file stays, and a failed
  preset save no longer says SAVED.
- A damaged preset or MIDI map no longer makes the app read outside its tables.
- A fault on quitting; LEARN saying LEARNED with the MIDI map full; and delay times locked to the tempo showing the
  old time after a tempo change.
- Updates keep `routing.txt` and `midiclock.txt` too.
- **The updater only installs from a server it can check**: it no longer goes on without certificates or over plain
  HTTP.
- IPAD USB says whether the iPad is there, and USB MIDI can be turned off for an interface whose MIDI makes the sound
  stall (brickio 0.7.7).

**iPad over USB (brickio)**: plug the Brick's bottom USB-C port into an iPad, then set **IPAD USB** in the audio pop-up to RECORD (iPad apps such as AUM or GarageBand record the Brick's output) or SAMPLE (the iPad's audio comes in as the Brick's input). MIDI runs both ways in either setting. One audio direction at a time is the Brick's hardware limit. OFF gives the port back. Tested on the Brick Pro.

**Controls shared with the other apps** (brickio's `padnav`): the buttons do what they did, and a held button now keeps
the same pace in every app. The D-pad walks at a steady pace (in the pop-ups too), X / B speed up the longer they're held,
hold L2 for fine steps, and L2 tapped alone steps the pedal's algorithm back.

**USB audio: low latency, resilient (brickio)**
- A USB interface is opened direct (`plughw`), skipping the shared dmix/dsnoop path and its ~90 ms floor.
  The round trip is about 25 ms at the default 256-frame buffer, lower at 128 or 64 where the interface keeps up.
- 24-bit / 48 kHz kept end to end; multichannel interfaces (a MixPre) opened whole, any channel pair chosen.
- Input and output can be different interfaces; their clocks' drift is followed by resampling.
- Real-time audio threads, a watchdog, the buffer grown after repeated dropouts, a BUFFER per interface.
- The speaker stays silent with no USB output, so an FX send never plays out of the Brick.
- USB MIDI alongside, over a hub too: a Korg nanoKONTROL Studio template, and MIDI LEARN.

**The effects**
- Several algorithms per module, each with its own DEEP pop-up (F1 opens it), among them the
  TEMPLE and NEBULA reverbs and the PRISM and ERODE delays.
- Algorithm changes clear their memory off the audio thread, so changing one doesn't click.
- Level meters for input and output, the sticks' rings and the top bar showing the effects.

**Logs**
- `log.txt` records what the interface runs (format, rate, period, DIRECT, real-time), dropouts, clips
  and the load. Set **SETUP → LOG** to DETAIL before testing, and send `log.txt` and `audio.txt`.

The SHA-256 of the package is attached beside it.
