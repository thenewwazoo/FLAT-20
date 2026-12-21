<p align="center"><img src="assets/logo.png" width="256" alt="FLAT-20: circuit-level analog engine"></p>

# FLAT-20

_A robot tried putting an analog soul in your digital synth._

[Install it on the firmware hub here](https://thefirmwarehub.com/firmware/flat20/)

FLAT-20 is a component-level model of a revision 1 Korg MS-20 synthesizer running on the M-VAVE
FM-1. Its goal is to be a faithful, playable recreation of the real device, with zero (_audible_)
compromises to its output. It's based on published schematics and service documents. It has a very
small number of quality-of-life features but it mostly aims to be faithful to the real thing.

I picked the MS-20 because it's what Mr. Oizo uses on [Flat Beat] (hence the name), and because trying
to understand FM synthesis was making my brain hurt and stopped being fun. I don't have a real
MS-20, and don't plan to buy one, but I thought it would be fun to play with an analog synth. So
here we are.

This project is not affiliated with Korg and contains zero Korg code (except that which was stolen
for LLM training data sets, about which I cannot speak but have opinions).

[Flat Beat]: https://www.youtube.com/watch?v=qmsbP13xu6k

### Why slop?

This project is, first and foremost, an instrument. A real MS-20 sounds good, so if this project sounds
just like a real MS-20, then this project sounds good. And because it's an instrument, if it sounds
good and is fun to play, it _is_ good.

I have been writing code for a _long_ time, so I have no doubts about my own capability to write
this firmware myself. I also know it would have taken a _very_ long time to do myself, and I'd have
spent a lot of time caring about the structure and maintainability of the code because that would
have been necessary to be able to iterate enough to accomplish "sounds good". I would probably not
have paid as much for the firmware as the tokens cost, but I _definitely_ would not have sunk the
time into it. Because I am not a musician and there is likely not a market for this firmware (or
firmwares like it), this falls squarely into "hobby" territory.

I write code as a hobby (but no longer for work, as it turns out). This project is not "code as a
hobby", this project is "instrument as a hobby". As a result, this project is almost entirely LLM
generated, with prompting based on playing it live.

### How do you even know it sounds like an MS-20?

Youtube, baby.

## How does it work?

Quite well, actually! I have had a lot of fun playing along with MS-20 tutorials and tips-and-tricks
videos on Youtube.

Each screen roughly maps to a column or functional area of the MS-20 (click to enlarge):

<p align="center"><a href="docs/panel-diagram.png"><img src="docs/panel-diagram.png" width="800"></a></p>

Knobs on the screen map to knobs on the right side of the FM-1 (I'd really rather the square of
knobs map to the square screen, and the single row of knobs do volume, preset, etc, but I don't make
the rules...).

Screens show:

<p align="center"><img src="docs/screen.png" width="240" alt="FLAT-20's screen: the low-pass filter's page, its four knobs, a scope of what goes in and comes out, the lamps"></p>

* a **top row of dots** to orient you to the overall layout of the screens vis-a-vis the MS-20 front
panel
* a **title** that mostly maps to a column of knobs on the MS-20
* **four knobs** labelled like they are on the MS-20
* an **oscilloscope trace** that shows the generated waveform, the input/output across the filter, or
the ADSR shape, depending on the screen
* **lights** from the MS-20
* an **octave** indicator that changes to a **CPU %age** when CPU utilization exceeds 80%

## The patch panel

The easiest way is to use the [macOS app](mac/) (not built or distributed yet). Click on a jack and then
click on another jack to connect them. Option-click on a jack to stick a dummy plug in it.
Double-click on a jack to pull its cable.

You can also use the knobs on the patch screen to set up your patches. It's fiddlier but works just
fine.

NOTE that patches are not free! They're literally calculated from the circuits you're connecting, so
crazy patch configurations be too computationally intensive for the FM-1's tiny processor. If that happens, you get crackles and dropouts. That said, I've spend a lot of time trying to optimize for worst-case performance, so you've really gotta be doing something nuts for that to happen.

## Presets?

> **Pre-1.0, flashing new firmware will overwrite your saved presets**, but there are tools in
this repo to read and write presets so you can manage them that way if you want to save them across
versions.

There are a few presets, mostly right now just for testing and development:

* **0-16** are used for just testing and demonstrating features of the underlying engine.
* **17-26** roughly emulate well-known MS-20 styles that appeared through history.
* **27** is another demo.

The **SAVE** button works as expected with the above caveat. I don't have a good user story for preset management yet, sorry.

## Buttons?

* Holding the **SEL** button allows fine adjustments. Useful for things like adjusting the VCO2 pitch
or the MG frequency.
* **PLAY|STOP** holds the currently triggered key.
* **REC** is the momentary button
* **GLO** has global settings, for now just cool MG clock stuff that the MS-20 doesn't do in real life

Most of the other buttons don't do anything, or don't do anything interesting.

## Knobs?

Knobs that adjust pitch-related settings "snap" to reasonable harmonic values when turned coarsely
so you can land e.g.  on a perfect third or fifth without having to do fine adjustment.

**Algorithm** turns the wheel.

## What about MIDI?

Yeah, it does MIDI. That's mostly how I use it, actually.

The wheel on an MS-20 is not sprung and doesn't bend pitch like on a normal keyboard, which
surprised me. So that's just a patchable voltage input like on the real thing. You could use it to
bend pitch if you wanted.

The footpedal controls the MS-20's momentary switch.

## What's this about the modulation generator and clock stuff?

The MG (aka LFO) on the MS-20 is normally free-running. On a real device, there's no way to patch a
trigger into it, or even to make it trigger on keys. The **GLO**bal settings screen lets you do some
imaginary tricks:

* **SYNC OUT** replaces the left audio channel with a 2.5ms click that you can hook up to a Pocket
  Operator or a Volca. The click is timed with the MG.
* **MG CLOCK** lets you clock the MG with the incoming MIDI clock, so you can line your wubs up with
  your beat
* **MG PHASE** lets you line up the clock with the MG's peak or zero

I don't know why any of this might be useful, but I thought it was cool.

## Any more documentation?

Fuck yeah. Claude will fuckin' write pages and pages of impossible-to-read slop. You want it? [Here
you go, more "detail" than you likely will ever care about.](SLOP.md)
