<!-- SPDX-FileCopyrightText: 2026 The Aural Authors -->
<!-- SPDX-License-Identifier: LicenseRef-Fidenne-Freeware -->
<!-- Translated from tools/release/public-root/README.md -->

<p align="center">
  <img src="/docs/user/images/fidenne-icon.png" width="128" height="128" alt="Fidenne icon">
</p>

<h1 align="center">Fidenne</h1>

<p align="center"><a href="README.md">한국어</a> | English | <a href="README.ja.md">日本語</a></p>

<p align="center">
  A Mac app that refines the sound of the music app you already use with DSP and sends it to your external DAC
</p>

<p align="center">
  <b>Public beta 1 · 0.8.7 — <a href="https://github.com/fidenne/fidenne/releases/latest">Download</a> · <a href="https://fidenne.github.io/fidenne/">Install and use guide</a></b>
</p>

<br>

<p align="center">
  <img src="/docs/user/images/fidenne-home.png" width="860" alt="Fidenne music page — now playing, today's listening, playlists, the bottom playback bar (album covers blurred)">
</p>

<br>

## What it is

Fidenne is a Mac app that refines the sound of the music app you already use with DSP and sends it to your external DAC.
Keep using Apple Music, Spotify, YouTube Music or the app you know, and choose DSP and an output mode suited to your DAC in Fidenne.
The music still plays in each service's own app, so play counts and ads stay with the service; Fidenne never blocks or skips ads.

<br>

## The path your sound takes

```
Player  →  Fidenne (EQ · Ostrum · Crossfeed · output conversion)  →  your DAC
Player  →  macOS  →  your DAC                                        (PCM Direct)
```

PCM Direct means Fidenne does not process the sound; it goes through macOS straight to the DAC.
The Playback Chain in the app shows at a glance which path is in use.

<br>

## What you can do

- Choose the output mode that suits your DAC — DSD (DoP) · PCM oversampling (44.1 to 768 kHz) · PCM Direct.
- Change EQ, Ostrum, Crossfeed and filters and hear the result right away.
- Check the path your sound takes and the processing in use in Playback Chain.
- Control the service app you already use from Fidenne and view track information and lyrics alongside it (playback stays in each service’s own app).
- Sound is never recorded.

<br>

## What's new in 0.8.7

- The line times you set in the Lyrics tab now apply to lyrics without timing too; a timed line is highlighted as the song plays and can be pressed to jump to it.
- The Hangul pronunciation line for Japanese lyrics is written as it sounds and joined by phrase.
- The first Collection notice appears once wherever you first open Collection. Until it had been seen, Apple Music plays were not counted, which left the **Bring back** and **Artists you found lately** shelves nearly empty; that is fixed.
- Fixed: Apple Music restarting a song or going silent for about 5 seconds on a song change, the app freezing on quick −/+ presses in lyrics sync, the wrong edition's cover in Now Playing, the AutoEQ page staying on **Applied** after **Reset** or a hand edit, and the Track info tab keeping the previous song's people.

## What's new in 0.8.6

**Rooms and convolution**
- The **DSP › Crossfeed & Convolution** page is now one page, and Convolution has four room cards (**Small room** · **Studio** · **Living room** · **Concert hall**) and **Off**; tap a card and you hear that room at once. Picking a room turns the crossfeed off, and **Turn crossfeed back on** puts it back. An impulse-response file of your own works as **My IR file**.
- Turning convolution on, or changing the room or IR file, while music plays is applied without restarting the engine.
- When you pick a new IR file, the **Gain** is set to that file's **Suggested value**. Picking the same file again keeps the value you typed.

**Screens and services**
- In **Video Settings** (the gear) › **Lyrics background**, choose **Plate** or **Whole video**. **Whole video** dims the picture itself instead of drawing a plate behind the words.
- Press a tile of **Suggested Groups** on the Collection home and “Saved the … group” appears with **View**, **Undo** and **Close**.
- An Apple Music chart song, album or playlist that is not in your library now opens its page in Music and tells you so.
- Fixed a repeated warning and the refusal messages in Convolution, and Stop no longer waits a long time when the output device is stuck starting.

The full list of changes is on the [releases page](https://github.com/fidenne/fidenne/releases/latest).

<br>

## What you need

- A Mac with Apple silicon (M1 or later) and **macOS 15 or later**. It does not open on an Intel Mac.
- An **external DAC is recommended.** With a wired DAC connected directly by USB, Fidenne takes hold of the device itself and sends it the processed sound. DSP (EQ · Ostrum · Crossfeed) and DSD · PCM output run on a **2-channel DAC that accepts at least one of the PCM rates the engine uses (44.1 to 768 kHz)**. DSD needs a DAC that can unpack DoP.
- Fidenne sends processed sound to built-in speakers, the 3.5 mm jack, AirPods and HDMI too. macOS mixes the sound once more before sending it to these devices, so the screen shows **via system mixer · not bit-perfect**. Devices that are not 2-channel, such as 4- and 8-channel audio interfaces, or accept none of the supported rates from 44.1 to 768 kHz use **PCM Direct**, without Fidenne processing.
- The app is free.

<br>

## Installation

This is 0.8.7 of public beta 1. Install it like this.

1. Download the `.dmg` file from the [releases page](https://github.com/fidenne/fidenne/releases/latest) of this repository.
2. Open the `.dmg` and drag Fidenne into the **Applications** folder. Do not run it straight from the disk image or the Downloads folder (the Safari extension would not show).
3. Open Fidenne from Applications and press **Open** if a confirmation window appears.
4. Follow the first-run setup. Allow the permissions macOS asks for.

Before the first playback, turn down the volume on your DAC and amplifier. Step-by-step instructions are in the [install and use guide](/docs/user/en/GUIDE.md).

<br>

## What Fidenne uses

A free app made by an individual, not affiliated with Apple, Spotify or Google.

- **Apple Music · Spotify** — Fidenne controls each app for you. Spotify's search and playlist screens work only with a Spotify Premium account and a Spotify developer key you create yourself, and that is optional. Every Spotify item there opens in Spotify through **OPEN SPOTIFY**. Without connecting, Fidenne still processes the sound of the Spotify app.
- **YouTube Music** — an experimental feature connected through a browser extension. It reads only the track on the page you opened and never touches ads. What it reads goes only to Fidenne on this Mac and nowhere else.
- **Lyrics · headphone measurements · song search and charts** — public data from LRCLIB, squig.link and Apple, fetched to this Mac. Copyright stays with the rights holders and the measurers.
- **Sound** — processed only on this Mac. Never recorded or sent anywhere.
- **Album covers and lyrics** — ordinary artwork and the lyrics lookup cache expire thirty days after last use. Spotify artwork expires thirty days after receipt. Lyrics and translations saved in the Lyrics tab stay until you delete them. Search and chart pictures stay in memory only.

The full list is in the [Privacy notice](/PRIVACY.en.md).

**How the browser extension uses information (Limited Use)** — Information received by the Fidenne extensions for Safari, Chrome and Edge is used only to tell Fidenne on this Mac what is playing now and pass the commands you press to the YouTube Music page. It is not sold, used for advertising, or passed to anyone else. The Safari extension is included in the Fidenne app. The Chrome extension’s use of information follows the Chrome Web Store User Data Policy, including the Limited Use requirements.

<br>

## Help

- [Install and use guide](/docs/user/en/GUIDE.md) — from installing to everyday use, in order.
- [User manual](/docs/user/en/MANUAL.md) · [Troubleshooting guide](/docs/user/en/TROUBLESHOOTING.md) · [Known limitations](/docs/user/en/KNOWN_LIMITATIONS.md)
- Contact: fidenne.support@gmail.com
- Rights and terms enquiries: fidenne.support+legal@gmail.com

## FAQ

**Is the source code public?**
No. Fidenne is a personal project, and the app's source code is not published. The app stays free.

**Is there an SDK for building extensions?**
One is planned, but it is not confirmed and there is no date yet. The licence under consideration is Apache-2.0. Details will follow when it is published.

## Issues

Bugs and suggestions are received as issues in this repository. For anything hard to write as an issue, use email: **fidenne.support@gmail.com**.
Please do not write security problems in a public issue; report them by the method in `SECURITY.en.md`.

When you report, attach the support file made by **Help → Create Diagnostics for a Problem Report…** in the app (it shows its content before anything is sent) to a mail and write one line on what happened. Do not post the support file in an issue.
**Send by Email** opens your mail app; with another mail service, **Copy Email Form** gives the address, subject and form to paste. The app version and macOS version are already in the form and the support file. The app sends nothing on its own.

<br>

<sub>Apple Music is a trademark of Apple Inc., Spotify of Spotify AB and YouTube Music of Google LLC. Fidenne is not affiliated with or endorsed by these companies.</sub>

<sub>Used under free-to-use terms — see `LICENSE`. Third-party components in the app are listed in the `THIRD_PARTY_NOTICES.md`.</sub>
