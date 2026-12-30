<p align="center"><img src="images/zynex-logo.png" width="220" alt="Zynex logo"></p>
<h1 align="center">Zynex Screen Recorder</h1>
<p align="center">A screen recorder for PS4 consoles running GoldHEN · YouTube: @tech_zynex</p>

## Features
- One-button recording to MP4 (H.264 video, AAC game sound)
- Recordings list and delete
- Save to internal storage or USB
- In-game shortcut: L1 + R1 + L3

> **Test version.** Recording works on the developer's PS4. Game sound in v01.03 is not yet confirmed.

## Install
1. Install the `.pkg` from Releases with GoldHEN's Package Installer.
2. Turn on **BinLoader Server** and **Plugin Loader** in GoldHEN.
3. Open Zynex, press Start Recording, then launch your game.

Restart the PS4 when updating. Stop recording before powering off.

## Limits
Only game sound is recorded, not home screen or system app sound.

## Build
See `scripts/build-zynex.sh`.

## Credits and licence
Zynex Screen Recorder is a modified version of [OrbisCast](https://github.com/thedavidweng/orbiscast) by its authors, changed in December 2026: MP4 output with sound, a new interface and name, and streaming removed from the interface. Thanks also to the projects OrbisCast builds on, including PBS-Payload.

Licensed under GPL-3.0. See `LICENSE`.
