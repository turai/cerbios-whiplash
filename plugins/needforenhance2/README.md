# needforenhance2: which function draws what

The settings are in the [main README](../../README.md#needforenhance2).
This file maps the drawing code of Need for Speed Underground 2 and explains how the
plugin makes it faster, for work on the plugin.

The addresses are for the USA Xbox version only (title ID `4541005A`, XBE entry
point `0x21B1CE`). ".27" is the test console: 128 MB, CPU 802 MHz, GPU 291.67 MHz and
memory 218.75 MHz, unless "stock clocks" (733 / 233 / 200) is mentioned.

Two places in free roam come up again and again. The **body shop** is the northernmost one
on the map. The **hillside road** is right to the east of it, after the T intersection. The
camera is at about (-1940, 1107) and (-1322, 1173) there, in the log, which writes hex:
`fffff86c 453` and `fffffad6 495`.

## How it was mapped

Each function was switched off and on every 1.5 seconds in xemu while a player
watched and named what blinked, in free roam and in a race. Where the game has
its own debug label for a step, it is given as `label`.

**How to switch one off**

- **Function:** write `ret` at the address. Where the table says `ret N`, the
  function removes its own arguments: write `ret N` (`C2 N 00`).
- **Call:** replace the 5-byte call with NOPs. Where the table says `pop N`,
  use `add esp, N` and two NOPs instead (`83 C4 N 90 90`).

**Cost** is how much shorter an average race frame got with the item off,
measured on one overclocked 128 MB console at native 1280x720 with nearly all
effects on (48.8 ms a frame). Single rounds varied by 1 to 3 ms, so "~0" means
too small to measure and values below about 2 ms are rough. Costs marked * come
from earlier runs with other settings. Items can overlap, so do not add them up
blindly.

## Screen effects

| Address | Kind | Draws | Cost |
|---|---|---|---|
| `0x9BD70` | function | color filter: darker, more contrast, purple tint. This is the game's own look. The plugin always skips it and has the video output do the same, see "Color filter without its cost" | 6.4 ms |
| `0xAC82C` | call, `pop 16` | tint of the place: the whole frame times a color. Runs at the hillside road, not at the body shop | 1.8 ms |
| `0xA9180` | function | zoom blur with nitrous and at high speed (`NFSU2_SPEEDBLUR`) | small, see "Results" |
| `0xA6530` | function | raindrops on the camera, `Rain Drop`, see "Raindrops on the camera" | not measured |
| `0xA99F0` | function | `Depth of field`. Runs every frame, but its drawing half is skipped while two camera distances are 0, as they were in free roam and in a race. No visible change of its own (`NFSU2_POSTFX`), but see "Headlights": it leaves a setting on that the headlights need | 2.3 ms |

## Lights

| Address | Kind | Draws | Cost |
|---|---|---|---|
| `0x1C7130` | function, `ret 8` | car headlights (`NFSU2_HEADLIGHTS`) | 4.7 ms |
| `0xAC560` | function | the light pass, inside `eRenderLightFlares`: draws lamps into a texture, then adds it onto the frame. Not switched off as a whole | |
| `0xAC6E0` | call | that last step: car back lights and some street lights go with it | 2.9 ms |
| `0xAC5E7` | call | wipes the light texture first. The plugin replaces it with a cheaper clear | 2-4 ms * |
| `0xA8210` | function | street lights, not the lamps over road signs | ~0 |
| `0x206330` | function | car back lights | ~0 |
| `0x206690` | function | neon: the bright line on the car, and through `0x204810` -> `0x1FD860` the underglow on the road. Called in the light pass, at `0xAC65B` | ~0 |
| `0x208A20` | function | searchlights in the sky, and the crowd at the finish | ~0 |
| `0xAE54E` | call, `pop 4` | see-through queue: halos on oncoming headlights, burnout smoke | ~0 |

**How the headlights work.** `0x1C7130` draws nothing itself. It marks the world
objects inside the headlights' own view (view 9, set up by `0xA20F0`: about 143
degrees wide, reaching 100 m), and the world drawing then gives each marked
object the costlier `HEADLIGHTS` material. The reach is the float at `0x3996B0`,
read at `0xA242D` (the view) and `0xA2DB8` (1 / reach, for the vertex shader).
`NFSU2_HEADLIGHTRANGE` (10 to 100 meters) shortens both. At 50 m the look barely
changes (30 m is clearly darker) and about half as many objects are marked, but
one race on the console showed no gain: 0.1 ms, with an error of about 0.3 ms.
That race mostly ran at the game's 33.3 ms frame pacing, which hides savings.

## World and weather

| Address | Kind | Draws | Cost |
|---|---|---|---|
| `0xAE445` | call, `pop 8` | the world in the main view, `Real World` | ~10 ms * |
| `0x1FECC0` | function | sky | ~0 * |
| `0x20A570` | function | falling rain | 0.7 ms * |
| `0x1C8110` | function | tire marks on the road | ~0 * |

`0xAE445` calls `0x1C6EF0` (`ret 8`), which draws the world for every view: the
main one, the road reflection, the car reflections and the mirror.

## Cars

| Address | Kind | Draws | Cost |
|---|---|---|---|
| `0x2106F0` | function | all car models, without their lights and neons | 1.9 ms |
| `0x20BC50` | function, `ret 48` | the player's car and its shadow, without lights | 2.3 ms |
| `0x204D60` | function, `ret 48` | traffic cars, without lights | ~0 |

## Reflections

| Address | Kind | Draws | Cost |
|---|---|---|---|
| `0xAE01E` | call, `pop 8` | wet road: the world and street lights, `Road Reflection` | 1.1 ms |
| `0x210480` | function | wet road: the cars. Not visible on a dry road | ~0 |
| `0xAE0AE` | call | wet road: fades the reflected cars and world, `Road Reflection Darkener` | 0.6 ms |
| `0xAE19E` | call, `pop 8` | reflections on car paint and windows, `EnvMap %d` | 0.5 ms * |

## Rear-view mirror (races only)

| Address | Kind | Draws | Cost |
|---|---|---|---|
| `0xAE26A` | call, `pop 8` | the world in the mirror | ~0 * |
| `0xAE2E3` | call | a texture over the mirror picture that changes its brightness | ~0 * |
| `0xAE328` | call | the mirror's shape, in the alpha channel. Without it there is no mirror: **keep** | ~0 * |

## Shared helpers: do not switch off

| Address | Used for |
|---|---|
| `0xA44F0` | fullscreen color layers, 4 callers: `0xAE0AE`, `0xAE6F1`, `0xAC82C`, `0xAC969` |
| `0xAE6F1` | call, twice per frame: sets the frame's alpha to 0. The HUD needs the states it leaves behind (it blinks without the call) and alpha 0 at its start, but not the painting itself: see "Two detours less" |
| `0xA4100` | draws a fullscreen texture, 11 callers, among them the light pass and the mirror. It also sets "clamp" on all four texture stages, and later drawing counts on that: see "Two detours less" |
| `0x9D240` | `ret 4`: draws a queue of objects, several callers |
| `0x2ED000` | debug label for the drawing step that follows |

## Unknown

These run, but nothing visible changed when they were off:

| Address | Kind | Notes | Cost |
|---|---|---|---|
| `0xA9760` | function | last part of the light pass (`NFSU2_POSTFX`). Checked dry and in rain. **Expensive for something nobody could see**; not yet judged on a real console, where it may look different | 4.4 ms |
| `0x98F90` | function | first step of `Real World`; returns early below a threshold | ~0 * |
| `0x1CC760` | function | called right after the falling rain. Checked dry and in rain | ~0 * |
| `0x16D360` | function | called after `0x208A20` | not measured |
| `0x210280` | function | called after the car models | not measured |
| `0xAC280` | function | called in the light pass and for reflections, about 130 times a second | not measured |
| `0x206140` | function | light pass | not measured |
| `0x206190` | function | light pass and road reflection | 1.0 ms * |
| `0x204290` | function | road reflection. An earlier race test linked it to the car; not confirmed | ~0 * |
| `0xAE543` | call, `pop 4` | first of the two queues at the end of the frame | not measured |

These were never called, in free roam or in a race:

| Address | Kind | Notes |
|---|---|---|
| `0xAC969` | call | fullscreen color layer, a second tint |
| `0xAC8CA` | call | fullscreen texture; checked in a race only |

Visible in the game, but their code has not been found: the lamps over road signs.

## One frame, step by step (2026-12-24)

`0xAEA90` draws a frame, in this order:

1. `0xAEB9B`: the HUD function, first call. Sets the frame's alpha to 0 and draws
   nothing else in a race.
2. `0xAEBD2` -> `0xADF60`: works out what every view can see (`0xA1F30`), then
   draws the reflections, the mirror, the sky and the world.
3. `0xAC6F0`: the light pass, the tint, the color filter, raindrops on the camera.
4. `0xAEBF8`: the HUD function, second call: alpha to 0 again, then the HUD.
5. `0xAEDD6`: waits until the GPU has finished this frame. Then the Swap
   (`0xAEDDC`), a wipe of the new frame, and the game logic.

What each part costs, in ms per frame. Measured parked on .27 at native 720p, with
`NFSU2_STEPS = True`: a stopwatch that waits for the GPU before each of 67 calls.
CPU and GPU then no longer overlap, so the whole frame is longer than normal
(53.7 / 47.2 ms).

| Part | Hillside road | of it CPU | Body shop | of it CPU |
|---|---|---|---|---|
| World, main view (`0xAE445`, `0xAE458`) | 20.8 | 16.2 | 18.6 | 4.7 |
| Swap, wipe, game logic | 7.7 | 6.8 | 7.4 | 6.6 |
| Start of the frame: alpha wipe, what is visible | 5.4 | 5.4 | 3.4 | 3.4 |
| Alpha wipe before the HUD | 3.2 | 0 | 3.2 | 0 |
| Reflections on cars | 3.2 | 1.7 | 2.8 | 1.6 |
| Lights added to the frame (`0xAC6E0`) and wiped (`0xAC5E7`) | 2.7 | 0 | 4.0 | 0 |
| Road reflection | 2.6 | 1.4 | 2.5 | 0.7 |
| HUD | 2.0 | 1.0 | 2.1 | 1.0 |
| Tint | 1.8 | 0 | 0 | 0 |
| Rain, tire marks, sky, drops, halos, mirror | 3.1 | 1.6 | 2.0 | 1.0 |

The first alpha wipe costs the GPU 3.2 ms as well. It does not show here because the
CPU works out what is visible at the same time.

# How the plugin makes it faster

All of this is on by default. `= False` (or `= 0` for the two sizes) turns one off, to
compare or to track down a problem.

## CPU and GPU at the same time (`NFSU2_OVERLAP`)

The game never lets its two chips work on different frames. Two causes:

- **The wait at `0xAEDD6`.** With this frame's work finished, the GPU has nothing to
  do during the game logic and while the CPU works out what is visible: 8 to 11 ms of
  every frame. The plugin waits for the frame before instead. The engine is made for
  that: its per-frame memory has two halves (`0x96AD0` swaps them), and it waits for
  an idle GPU (`0x99120`) wherever it unloads or moves data. More than one frame ahead
  would break it, because there are only two halves.
- **A command buffer that is too small.** The game asks for 640 KB
  (`push 0xA0000` at `0xA2769`), but one frame at the hillside road writes 1.6 MB of
  commands. D3D then lets the CPU sleep until half of the buffer is free again: twice
  per frame, 9 ms in all. The plugin makes it 4 MB.

The price: what the pad does is seen one frame later. `NFSU2_FASTPAD` gives that frame
back, see "Pad input a frame earlier".

## Two detours less (`NFSU2_LEANPASSES`)

Works only while `NFSU2_POSTFX` is off, which is the default. The speed blur does not
mind: it mixes its picture in by a strength of its own (`SET_BLEND_COLOR`). Compared in
xemu at full blur, with and without the detours: the same picture.

- **Lamps.** The game draws lamps, back lights and neon into a picture of their own,
  then adds it to the frame. Only the glow step `0xA9760` needs that picture. Every
  lamp is itself an addition, so without that step they can go straight onto the
  frame. The full-screen add doubles the picture (texture x color x 2), so the plugin
  draws them twice. The add itself (`0xAC6E0`) still runs but paints nothing, because it
  leaves "clamp" set on all four texture stages. Without that the headlights' picture
  repeats on the wet road, as bright stripes left and right of the car.
- **Alpha wipes.** `0xAE6F1` paints alpha 0 over the whole frame, twice per frame.
  Nothing reads it: the wipe after the Swap leaves alpha 0, and the world is drawn
  without alpha. The call still runs, for the states it leaves behind, but paints one
  corner pixel only.

**Keep the frame's alpha at 0 until the HUD.** The round mini-map and the N2O gauge
use it as their mask. If the world writes alpha (color mask `0x01010101`), the map
turns square and the gauge shows full. Writing all four channels is no faster anyway.

## Pad input a frame earlier (`NFSU2_FASTPAD`)

The game reads the pads once per frame, at the end of the drawing (`0xAEE8D`), and
the next frame's logic uses them. It keeps the last two readings (`0x42F698`, counter at
`0x42FB90`). `0x1C2080` hands them out as "now" and "before", but it counts from the
place where the *next* reading will go. The two are therefore swapped, and every stick,
trigger and button counts one frame late.

The plugin changes three bytes at `0x1C209F`. "Fast pad" in the overlay (MODS tab)
switches it while driving. In xemu the front wheels react one frame earlier with it, and
menus still move one step per press. On .27 the steering "feels exactly right" with it on
(judged against off, at 30 fps with `NFSU2_OVERLAP`).

From the stick to the finished picture with two frame buffers, worked out from the order
of the code (the pad, the video output and the display come on top):

| | Frames | At 30 fps |
|---|---|---|
| The game's own way | 2 | 67 ms |
| With `NFSU2_OVERLAP` | 3 | 100 ms |
| With `NFSU2_OVERLAP` and `NFSU2_FASTPAD` | 2 | 67 ms |

A third frame buffer would add to it; how that is avoided is in the next section.

The game also has a dead zone of its own: nothing happens in the first 24 % of the
stick's travel, then it is linear.

## A third frame buffer (`NFSU2_THIRDBUFFER`)

With two buffers the GPU cannot begin a frame before the last one is on the screen. At
30 fps a frame that takes 34 ms is then shown after 50, and the one after it begins late
as well. With a third buffer the GPU goes on at once: a single slow frame does not show,
and a slow place costs only the time it really takes.

- **D3D** can do it: two back buffers in the parameters of CreateDevice and Reset, with a
  surface of the plugin's as the third (3.5 MB). It gets a GPU tile like the game's own
  buffers (`0x9B230` sets tiles 0 to 2, the plugin uses 3 to 5).
- **The game's pointers.** After a Swap the game exchanges its two buffers itself
  (`0xAEDFC`). The plugin skips that and points the game at D3D's next buffer instead: the
  target `0x3E8014` and the textures `0x3E9894` and `0x3E99B8`. The last one is read by
  the raindrops, the speed blur and the depth of field. The game's color filter used to
  leave a copy of the frame there; now they read the frame itself.
- **Delay.** With a third buffer alone the CPU runs further ahead, and what the pad does
  is seen 33 ms later. So after Swap n the CPU waits until frame n - 2 has been on the
  screen for 25 ms (`hold_back()`). A hook in D3D's vertical blank handler (`0x2F1E4E`)
  notes when each frame gets there.

**Measured on .27** (overclocked, 8.2 minutes in the city and the hills): of 14,744 frames only
44 were on the screen for more than two refreshes, almost all of them at three spots. At two
of these the GPU needs 37 to 42 ms, at the third the CPU needs 35. The picture followed the
pads after 75 ms, at those spots after up to 112.

Frame rate, and the time from reading the pads to the picture, **calculated** with a small
simulation of CPU, GPU and display:

| CPU / GPU time per frame | Two buffers | Three buffers |
|---|---|---|
| 21 / 26 ms: most places | 29.8 fps, 74 ms | 30.0 fps, 75 ms |
| 25 / 36 ms: slow streets in the city | 20.2 fps, 112 ms | 27.5 fps, 80 ms |
| 21 / 34 ms: body shop at stock clocks | 22.4 fps, 100 ms | 29.2 fps, 76 ms |
| 35 / 30 ms: hillside road at stock clocks | 28.1 fps, 49 ms | 28.2 fps, 47 ms |

It does not help where the CPU is the limit, as in the last line. In xemu every frame of a
race is shown for exactly two refreshes, 75 ms after its pads were read. The GPU there is
too fast to show the gain.

Up to two flips can now wait while the game is stopped, for up to four refreshes. Whatever
pauses the game and takes over the screen has to let them pass first (the overlay does,
`wait_last_flip()`).

## Frame rate and handling

The logic is not made for one frame rate. Each frame it moves the game on by the real
time since the last one (`0x1890C0`, step at `0x428A0C`), at least 1/60 s and at most
50 ms. So the game slows down only below 20 fps.

Checked in xemu with a scripted drive and fixed steps: half stick for half a second,
always from the same spot.

| Step | The car turns by |
|---|---|
| 1/60 s | 11.30° |
| 1/40 s | 11.36° |
| 1/30 s | 11.32° |
| 1/20 s | 11.19° |
| uneven | 11.28° |

The camera behaves the same at all of them too (5.90 to 5.92 m behind the car, swinging out
by 12.2 to 12.6°). With `NFSU2_FASTPAD` the drives at 20, 30 and 60 fps are at most
0.11° apart, without it 0.68°.

**The clock** (`0x4ADA0`) reads the CPU's cycle counter at `0x21ADCF` and divides it by a
fixed 733333333 Hz. On an overclocked CPU the game would run too fast (802 MHz: 9 %).
Cerbios corrects that with `AdvCPUSupport = True`: while the game loads, it replaces the
instruction (`0F 31`, rdtsc) with one it can answer itself (`CD 2A`). With
`NFSU2_TIMING = True` the log shows which one is there ("310f" is the game's own, "2acd"
is the one from Cerbios) and the game time in percent of real time. On .27 (802 MHz) it
says "2acd", and the game time in races is 100.0 % of real time on average.

## Color filter without its cost (`NFSU2_COLORFILTER`)

`0x9BD70` copies the frame, then draws it again through a small lookup texture
(64x64, filled by `0xA3CA0`). Per color channel, with x from 0 to 1:

    g = (1/k - 2) * (1 - 2x)
    curve(x, k) = x / (g + 1)          below x = 0.5
                  (g - x) / (g - 1)    from x = 0.5
    mix = curve(brightness, k3)
    out = mix * x + (1 - mix) * curve(x, k) + purple

The four k are the floats at `0x39D2E4` (red, green, blue, mix), moved towards
`0x39D2F4` by the second argument. The purple is `0x3994CC` (3 floats) times an
amount given by the first argument. Both arguments change from place to place.

The video output has a table of its own, 3 x 256 bytes, applied while the picture is
sent out. The plugin computes the curves into it with D3D's own function
(`0x2E9310`, SetGammaRamp), together with the tints of `0xAC82C` and `0xAC969`. The
GPU has no work left with either. Switched off (here or in the overlay's MODS tab), the
picture has no filter at all: the game's own never runs. Compared with it in one frozen
scene, 95 % of the pixels are within 3 of 255 (without any filter: 21). The HUD goes
through the table too, which it does not in the original.

## Results

Parked on .27 at native 720p, without vsync:

| Step | Hillside road | Body shop |
|---|---|---|
| Before: small models and headlights already cheaper | 48.3 ms | 42.1 ms |
| Overlap (640 KB buffer) and the two detours | 39.8 ms | 29.0 ms |
| 4 MB buffer, tint and color filter in the video output | 30.1 ms | 25.4 ms |

At the hillside road the CPU is now the limit (100 %, GPU 85 %), at the body shop the
GPU (100 %, CPU 83 %).

Driving around with vsync (late: on the screen for more than two refreshes):

| | Late frames | Seconds at 29 fps or more | Slowest second |
|---|---|---|---|
| Overclocked, **three frame buffers**, 8.2 min | 0.3 % | 99 % | 24 fps |
| Stock clocks, **three frame buffers**, 4.0 min | 3.1 % | 82 % | 26 fps |
| Overclocked, two buffers, 8.4 min | 4.0 % | 95 % | 22 fps |
| Overclocked, two buffers, fast pad, 4.0 min | 1.3 % | 100 % | 24 fps |
| Stock clocks, two buffers, fast pad, 5.2 min | 11.1 % | 84 % | 20 fps |

The first of these drives began without the speed blur: none of 4,061 frames was late. With
it (now the default) 0.4 % of 10,652 were.

The drives did not cover the same places. At the ones that both drives with three buffers
passed, 0.03 % of the frames were late overclocked (2 of 5,820) and 2.9 % at stock clocks
(116 of 3,967). Where frames were late at stock clocks, the GPU was the limit: busy all the
time, with 35 to 38 ms a frame.

With two buffers, overclocked, a few short stretches in the city fell to 22-27 fps, where
the GPU is the limit. At stock clocks, parked, the hillside road took 36.1 ms (the CPU is
the limit), and the body shop 49.9 ms: the GPU needs just over 33 there and then waited for
the next refresh.

## Frame pacing

- D3D's present interval is set when the device is reset (`0xA3B4D`). With its own
  antialiasing the game asks for "two refreshes, at once if late". The plugin turns the
  antialiasing off, and without it the game asks for 1: up to 60 fps, so easy places jumped
  between 30 and 60.
- In races the plugin now sets the live value (`0x2F76FC`) to 2, an even 30 fps.
  `NFSU2_60FPS = True` leaves the game's 1. The menus always keep theirs.
- Before its Swap (`0xAEDDC`) the game waits at `0xAEDD6` for a fence placed
  after the frame's last draw. `NFSU2_OVERLAP` waits for the frame before instead.
- Late frames shown at once, without waiting for the refresh, were tried and taken out
  again: average 41.3 -> 40.4 ms on the same route, and it tears.

## Small distant models (`NFSU2_MINSIZE`)

- The main world pass (`0xAE445` -> `0x1C6EF0`) draws every placed model in
  view, however small it looks: 3472 draws at the hillside road, about 1200 of
  them guardrail pieces, up to 700 m away. The body shop has 1639.
- `0x1C6FE8` is inside the loop over the visible models. There the plugin leaves
  out walls (`XW...`) and plants (`XT...`) that look smaller than 30 pixels
  (`NFSU2_MINSIZE`). Pieces with lamps stay, and so do terrain, houses, street lights
  and the horizon.
- Measured parked on .27 at native 720p, no vsync, ms per frame:

| What | Hillside road | Body shop |
|---|---|---|
| Whole frame, all three on | 52 | 48 |
| Small models left out | 2.1 less | 1.3 less |
| Wet road reflection of the world (`0xAE01E`) off | 1.2 less | 0.9 less |
| Headlights (`0x1C7130`) off | 6.5 less | 7.4 less |

## Headlights

The light is a 128x64 picture that the shaders project onto the world. Two
materials do it:

| Surface | Pixel setup | Vertex program |
|---|---|---|
| Walls, props, other lit objects (`HEADLIGHTS`) | table at `0x39AD60`: 3 steps, 3 texture stages | the world's, `0x3996D8`, 24 instructions |
| Wet road | not located: also 3 steps, with the reflection picture | `0x399860`, 26 instructions |

**Square tiles on the road.** The wet road reads the light picture through
texture stage 2. The only code that turns on smoothing for that stage is in the
depth of field pass (`0xA99F0`, at `0xA9E1C`), and it leaves it on. With the pass
skipped, every pixel of the small picture was a hard-edged tile. The plugin now
makes that setting in place of the pass. Confirmed on a real console.

**Cheaper headlights** (`NFSU2_FASTLIGHTS`). The same light in 2 steps and
2 texture stages, for the first material in the table. Measured parked at native
720p, with an earlier version that had the same number of steps:

| Place | Headlights in all | Saved |
|---|---|---|
| Hillside road | about 6.3 ms | about 2.2 ms |
| Body shop | about 7.7 ms | about 2.9 ms |

That earlier version lit the area behind the car. The current one does not: in xemu
its picture is the same as the game's own. With it the headlights cost 4.8 ms at the
hillside road and 5.1 ms at the body shop on .27. Whether a light shows there when
looking back has not been checked on a console.

## Detail levels (`NFSU2_FARLOD`)

Most models exist in several versions, by the letter in the name: `_1A` is the
full one, then `_1B`, `_1C`, and `_1Y` or `_1Z` the simplest (a pine tree has 64,
37 and 4 triangles). Every placed model has a record with three of them: full
(`+0x30`), middle (`+0x34`) and simplest (`+0x38`). `0x1C69C0` works out how large
the model looks and picks one:

- Reflections get the simplest version, the mirror the middle one.
- The main view gets the full or the middle one, never the simplest. A tree 900 m
  away still has all its leaves.

The plugin lets the main view use the simplest version too, for plants (`XT...`) that
look smaller than 80, by the game's own number (hook at `0x1C6AFD`).
Measured parked on .27 at native 720p, ms per frame:

| Simplest version for | Hillside road | Body shop | Visible |
|---|---|---|---|
| Distant plants (limit 80) | 1.4 less | 0.3 less | hardly |
| All distant models (limit 80) | 2.1 less | 0.9 less | not judged |
| Every plant, close ones too | 5.0 less | 3.0 less | yes: palms turn into boxes |

# Raindrops on the camera

In rain up to 20 drops run down the picture (10 with three or more players). For each of
them `0xA6530` copies the piece of the frame behind it into a small picture of 32x32
pixels, then draws that back at the same place, bent like by a lens.

Position and size are made for a 640x480 frame. At 1280x720 the drops fell on the top left
part of the picture only, at half their size. The plugin scales the positions to the frame
and makes the small picture 64x64 for frames wider than 1024 (its sides must be powers of
two). Nothing else uses that picture. Checked in xemu.

| Address | What |
|---|---|
| `0x9C230` | creates the small picture: memory, render target `0x3E6FC8`, texture `0x3EA24C` |
| `0x203150` | moves the drops, called once per frame |
| view + `0x64` | the rain of a view (the main view is `0x3F5B30`). Number of drops, then 24 bytes for each: x and y from 0 to 1, time left, lifetime, ... |
| `+0x1E4`, `+0x1F0` of the rain | under a roof (no drops), and how hard it rains from 0 to 1 |

# Testing

Things in the game that help with a debugger, for example xemu's gdb server:

| Address | What |
|---|---|
| `0x45AFF4` | 1: it rains all the time, as hard as the float at `0x3CD898` says (0 to 1) |
| `0x45B014` | 1: the drops on the camera do not dry up |
| `0x428E34` | 6 while driving (race or free roam) |
| `0x428EE8`, `0x3A4C64` | length of a game step in seconds, and the same x 60 (floats). With 0.00001 the world stands still while the game goes on drawing: two pictures can then be compared pixel by pixel |
| `0x39D348`, `0x39D34C`, `0x39D350` | speed blur: speed where it begins (25), where it is full (125), highest strength (0.65) |
| `0x3EA6E4` | speed blur: how much the nitrous adds, 0 to 1 |
| `[[0x4493E0] + 0x1C]` | the player's car. Its position (3 floats) is at `+0x50`, `+0x60`, `+0x510` and in `[car + 0x30] + 0x20`, its rotation at `+0x90` to `+0xFF`. Written all at once, the car stands at the new place |

**xemu is not the console.** Two faults seen in it are its own (version 0.8.139):

- After about 90 minutes of play, every raindrop shows the same old piece of the picture as
  a square. xemu's OpenGL renderer counts its draws in a signed 32-bit number (`draw_time`),
  and after the overflow it no longer updates pictures copied from the frame. Restart it.
- A black frame right after closing the overlay: xemu cannot give the game its render
  target back by itself. `gpu.dll` does it now (`find_title_target()`).

## Options

All off by default. The log is `E:\Cerbios\needforenhance2.log`.

| Option | Does |
|---|---|
| `NFSU2_TIMING = True` | writes frame times, waits, the delay from the pads to the screen and more to the log, about once a second |
| `NFSU2_NOVSYNC = True` | shows every frame at once, to measure the real frame time |
| `NFSU2_SKIP = ADDR ADDR:N ...` | switches functions off (addresses in hex, `:N` for `ret N`) |
| `NFSU2_PROFILE = ADDR ADDR:N ADDR@N ...` | in a race: switches functions, or calls (`@N` for `pop N`), off and on in turn and writes to the log what each one costs |
| `NFSU2_STEPS = True` | with `NFSU2_TIMING`: the stopwatch behind "One frame, step by step" |
| `NFSU2_SAMPLER = True` | with `NFSU2_TIMING`: samples what the CPU is doing, into `E:\Cerbios\nfe-cpu.bin` |
| `NFSU2_HEADLIGHTRANGE = 10` to `100` | how far the headlights reach, in meters |
