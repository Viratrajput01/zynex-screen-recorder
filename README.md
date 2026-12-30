<p align="center"><img src="images/zynex-logo.png" width="220" alt="Zynex logo"></p>
<h1 align="center">Zynex Screen Recorder</h1>
<p align="center">A screen recorder for PS4 consoles running GoldHEN · YouTube: @tech_zynex</p>

![Zynex interface](screenshot.jpg)

## Features
- One-button recording to MP4 (H.264 video, AAC sound)
- Records all sound: games, system apps and home screen
- Recordings list and delete
- Save to internal storage or USB
- In-game shortcut: L1 + R1 + L3

> **Records everything:** in-game sound, system apps and home screen (theme music and menu clicks). Confirmed on the developer’s PS4.

## Install
1. Install the `.pkg` from Releases with GoldHEN's Package Installer.
2. Turn on **BinLoader Server** and **Plugin Loader** in GoldHEN.
3. Open Zynex, press Start Recording, then launch your game.

Restart the PS4 when updating. Stop recording before powering off.

## Build
See `scripts/build-zynex.sh`.

## Made by ZYNEX
Zynex Screen Recorder is made by **ZYNEX** ([@tech_zynex](https://youtube.com/@tech_zynex) on YouTube): the new interface, MP4 recording with all system sound, and USB saving.

📺 **Please subscribe to [my YouTube channel](https://youtube.com/@tech_zynex?sub_confirmation=1)** for more PS4 homebrew!

## Support me
☕ [Support me on Ko-fi](https://ko-fi.com/tech_zynex)

## Credits and licence
Zynex Screen Recorder is a modified version of [OrbisCast](https://github.com/thedavidweng/orbiscast) by its authors, changed in December 2026: MP4 output with sound, a new interface and name, and streaming removed from the interface. Thanks also to the projects OrbisCast builds on, including PBS-Payload. The system sound buffer layout comes from [ps4-bt-audio](https://github.com/XB-01/ps4-bt-audio) and [btaudio4](https://github.com/alexutzusoft/btaudio4).

Licensed under GPL-3.0. See `LICENSE`.
