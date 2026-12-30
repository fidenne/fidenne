<!-- SPDX-FileCopyrightText: 2026 The Aural Authors -->
<!-- SPDX-License-Identifier: LicenseRef-Fidenne-Freeware -->
<!-- Translated from README.md -->

<p align="center">
  <img src="/docs/user/images/fidenne-icon.png" width="128" height="128" alt="Fidenne icon">
</p>

<h1 align="center">Fidenne</h1>

<p align="center"><a href="README.md">한국어</a> | English | <a href="README.ja.md">日本語</a></p>

<p align="center">
  A music app for Windows, macOS and Android · Android is in testing<br>
  <a href="https://github.com/fidenne/fidenne/tree/core">Fidenne Core server source code for NAS and Ubuntu</a>
</p>

<p align="center">
  <b>Windows 0.1.0-Beta public beta — <a href="https://github.com/fidenne/fidenne/releases">Download</a> · <a href="https://fidenne.github.io/fidenne/windows.html">Install and use guide</a></b><br>
  <b>Mac · Public beta 1 · 0.8.8 — <a href="https://github.com/fidenne/fidenne/releases/tag/v0.8.8">Download</a> · <a href="https://fidenne.github.io/fidenne/install.html">Install and use guide</a></b>
</p>

<br>

<p align="center">
  <img src="/docs/user/images/fidenne-home.png" width="860" alt="Fidenne music page — now playing, today's listening, playlists, the bottom playback bar (album covers blurred)">
</p>

<br>

## What it is

Fidenne lets you listen to music on Windows, macOS and Android. On Windows and macOS, you can use DSP to shape the sound from your music app and send it to an external DAC.
Keep using Apple Music, Spotify, YouTube Music or the app you know, and choose DSP and an output mode suited to your DAC in Fidenne.
The music still plays in each service's own app, so play counts and ads stay with the service; Fidenne never blocks or skips ads.

<br>

## Platform status

| Platform | Version | Status | What you need |
|---|---|---|---|
| Windows | 0.1.0-Beta | Public beta (first version) | Windows 11, 64-bit (x64), recommended |
| Mac | 0.8.8 | Public beta 1 | A Mac with Apple silicon, macOS 15 or later |
| iPhone · iPad (Fidenne Remote) | 0.8.1 | [Free · App Store](https://apps.apple.com/us/app/fidenne-remote/id6830150482) | Remote for Mac |
| Android (Fidenne Remote) | — | In testing | — |

The Windows and Mac versions are numbered separately. Some features came to the Windows version first (for example, receiving the sound of just one streaming app), and some are only in the Mac version (Fidenne Inlet, Audio Unit, the Safari extension and others). What each version includes is in the [install and use guide](https://fidenne.github.io/fidenne/).

<br>

## The path your sound takes

```
Player  →  Fidenne (EQ · Ostrum · Crossfeed · output conversion)  →  your DAC
Player  →  Windows · macOS  →  your DAC                              (PCM Direct)
```

PCM Direct means Fidenne does not process the sound; it goes through the operating system straight to the DAC.
The Playback Chain in the app shows at a glance which path is in use.

<br>

## What you can do

- Choose the output mode that suits your DAC — DSD (DoP) · PCM oversampling (44.1 to 768 kHz) · PCM Direct.
- Change EQ, Ostrum, Crossfeed and filters and hear the result right away.
- Check the path your sound takes and the processing in use in Playback Chain.
- Control the service app you already use from Fidenne and view track information and lyrics alongside it (playback stays in each service’s own app).
- **Windows** · **App only** captures the Spotify or Apple Music desktop app. For YouTube Music it captures the browser, so you may hear other Chrome or Edge tabs too. Apple Music plays inside Fidenne without VB-Cable. Streaming DSP needs the original audio kept apart from the processed sound. If you have a spare output device, choose it under **Input/Output** as **Auxiliary output for DSP (unused device)** — nothing to install. Turn off any speakers on that device, but leave it unmuted in Windows. Without a spare device you can use VB-Cable (free). If Fidenne can’t isolate the original audio, Automatic mode plays the stream without DSP.
- Sound is never recorded.

<br>

## Windows 0.1.0-Beta

The first public beta of the Windows version. What it includes, and what this version does not have, are in the [release notes](https://github.com/fidenne/fidenne/releases/tag/windows-v0.1.0) and the [Windows install and use guide](https://fidenne.github.io/fidenne/windows.html).

## What's new in Mac 0.8.8

**From Windows to Mac**

Mac 0.8.8 includes selected features from Fidenne for Windows 0.2.0. Play music from a separate Fidenne Core through your Mac. Remote controls and lyrics take priority over queued cover images. Editing the EQ table now takes less work per band. [Release notes](https://github.com/fidenne/fidenne/releases/tag/v0.8.8)

## What's new in Mac 0.8.7

- The line times you set in the Lyrics tab now apply to lyrics without timing too; a timed line is highlighted as the song plays and can be pressed to jump to it.
- The Hangul pronunciation line for Japanese lyrics is written as it sounds and joined by phrase.
- The first Collection notice appears once wherever you first open Collection. Until it had been seen, Apple Music plays were not counted, which left the **Bring back** and **Artists you found lately** shelves nearly empty; that is fixed.
- Fixed: Apple Music restarting a song or going silent for about 5 seconds on a song change, the app freezing on quick −/+ presses in lyrics sync, the wrong edition's cover in Now Playing, the AutoEQ page staying on **Applied** after **Reset** or a hand edit, and the Track info tab keeping the previous song's people.

## What's new in Mac 0.8.6

**Rooms and convolution**
- The **DSP › Crossfeed & Convolution** page is now one page, and Convolution has four room cards (**Small room** · **Studio** · **Living room** · **Concert hall**) and **Off**; tap a card and you hear that room at once. Picking a room turns the crossfeed off, and **Turn crossfeed back on** puts it back. An impulse-response file of your own works as **My IR file**.
- Turning convolution on, or changing the room or IR file, while music plays is applied without restarting the engine.
- When you pick a new IR file, the **Gain** is set to that file's **Suggested value**. Picking the same file again keeps the value you typed.

**Screens and services**
- In **Video Settings** (the gear) › **Lyrics background**, choose **Plate** or **Whole video**. **Whole video** dims the picture itself instead of drawing a plate behind the words.
- Press a tile of **Suggested Groups** on the Collection home and “Saved the … group” appears with **View**, **Undo** and **Close**.
- An Apple Music chart song, album or playlist that is not in your library now opens its page in Music and tells you so.
- Fixed a repeated warning and the refusal messages in Convolution, and Stop no longer waits a long time when the output device is stuck starting.

The full list of the Mac version's changes is on the [releases page](https://github.com/fidenne/fidenne/releases).

<br>

## What you need

**Windows**
- **Windows 11, 64-bit (x64), is recommended and is the only supported system.** Fidenne may also run on Windows 10, but some features may not work there and Windows 10 is not supported.
- There is no 32-bit (x86) version and no ARM version. The installer installs only on x64 Windows; it does not install on ARM PCs.
- An external USB DAC is recommended. DSD is sent as DoP in exclusive mode.

**Mac**
- A Mac with Apple silicon (M1 or later) and **macOS 15 or later**. It does not open on an Intel Mac.
- An **external DAC is recommended.** With a wired DAC connected directly by USB, Fidenne takes hold of the device itself and sends it the processed sound. DSP (EQ · Ostrum · Crossfeed) and DSD · PCM output run on a **2-channel DAC that accepts at least one of the PCM rates the engine uses (44.1 to 768 kHz)**. DSD needs a DAC that can unpack DoP.
- Fidenne sends processed sound to built-in speakers, the 3.5 mm jack, AirPods and HDMI too. macOS mixes the sound once more before sending it to these devices, so the screen shows **via system mixer · not bit-perfect**. Devices that are not 2-channel, such as 4- and 8-channel audio interfaces, or accept none of the supported rates from 44.1 to 768 kHz use **PCM Direct**, without Fidenne processing.

The app is free in both versions.

<br>

## Installation

**Windows 0.1.0-Beta**

When Smart App Control is on in Windows 11, it blocks this unsigned installer and prevents installation. We don’t currently support this configuration. We’re considering a signed installer for a future release.

1. Download `Fidenne-0.1.0-Beta.15281-win-x64-distribution-setup.exe` from [Releases](https://github.com/fidenne/fidenne/releases).

   35,575,322 bytes · SHA-256 `2f3ce64d60225bc0dc3f19c421bcd8a21f012f3bcb99d550a66f98ad56abe210`

2. This beta installer is unsigned. If Windows SmartScreen warns you, choose **More info → Run anyway** only after verifying that the file came from the official release.
3. No administrator rights are needed. After installing, the app updates itself from within, and it asks you before installing an update.

Before the first playback, turn down the volume on your DAC and amplifier. The steps in detail, and what stays after uninstalling, are in the [Windows install and use guide](https://fidenne.github.io/fidenne/windows.html); known problems in this beta are in the "Windows 0.1.0-Beta" section of [Known limitations](/docs/user/en/KNOWN_LIMITATIONS.md).

**Mac 0.8.8**

1. Download the `.dmg` file from the [releases page](https://github.com/fidenne/fidenne/releases/tag/v0.8.8) of this repository.
2. Open the `.dmg` and drag Fidenne into the **Applications** folder. Do not run it straight from the disk image or the Downloads folder (the Safari extension would not show).
3. Open Fidenne from Applications and press **Open** if a confirmation window appears.
4. Follow the first-run setup. Allow the permissions macOS asks for.

Before the first playback, turn down the volume on your DAC and amplifier. Step-by-step instructions are in the [install and use guide](/docs/user/en/GUIDE.md).

<br>

## What Fidenne uses

A free app made by an individual, not affiliated with Apple, Spotify or Google.

- **Apple Music · Spotify** — Fidenne controls each app for you. On Mac, Spotify's search and playlist screens work only with a Spotify Premium account and a Spotify developer key you create yourself, and that is optional. The Mac version will remove the Spotify account connection in its next update: Spotify’s developer terms are changing (effective January 2027), which narrows what other apps can offer through a Spotify account. Every Spotify item there opens in Spotify through **OPEN SPOTIFY**. Without connecting, Fidenne still processes the sound of the Spotify app. Windows has no Spotify account connection; sound processing, song information and lyrics still work for songs you play in the Spotify app.
- **YouTube Music** — an experimental feature connected through a browser extension. It reads only the track on the page you opened and never touches ads. What it reads goes only to Fidenne on this computer and nowhere else.
- **Lyrics · headphone measurements · song search and charts** — public data from LRCLIB, squig.link and Apple, fetched to this computer. Copyright stays with the rights holders and the measurers.
- **Sound** — processed only on this computer. Never recorded or sent anywhere.
- **Album covers and lyrics** — ordinary artwork and the lyrics lookup cache expire thirty days after last use. Spotify artwork expires thirty days after receipt. Lyrics and translations saved in the Lyrics tab stay until you delete them. Search and chart pictures stay in memory only.

The full list is in the [Privacy notice](/PRIVACY.en.md).

**How the browser extension uses information (Limited Use)** — Information received by the Fidenne extensions for Safari, Chrome and Edge is used only to tell Fidenne on this computer what is playing now and pass the commands you press to the YouTube Music page. It is not sold, used for advertising, or passed to anyone else. The Safari extension is included in the Fidenne app. The Chrome extension’s use of information follows the Chrome Web Store User Data Policy, including the Limited Use requirements.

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
A streaming service SDK preview is available. Copy the entire [SDK folder](https://github.com/fidenne/fidenne/tree/main/sdk/service-extension), including NOTICE.txt and LICENSES, and follow the [guide](https://github.com/fidenne/fidenne/blob/main/sdk/service-extension/GUIDE.ko.md) or [AI prompts](https://github.com/fidenne/fidenne/blob/main/sdk/service-extension/PROMPTS.ko.md), both in Korean. Each SDK file’s SPDX notice or accompanying .license file specifies its licence. In-app use requires a compatible Fidenne for Windows 0.2.0 or later host. The preview does not confirm that a compatible build has shipped or that sign-in and playback work with a live service.

## Issues

Bugs and suggestions are received as issues in this repository. For anything hard to write as an issue, use email: **fidenne.support@gmail.com**.
Please do not write security problems in a public issue; report them by the method in `SECURITY.en.md`.

When you report, attach the support file made in the app (on Windows, **Settings › Diagnostics & feedback**; on Mac, **Help → Create Diagnostics for a Problem Report…**; it shows its content before anything is sent) to a mail and write one line on what happened. Do not post the support file in an issue.
**Send by Email** opens your mail app; with another mail service, **Copy Email Form** gives the address, subject and form to paste. The app version and operating system version are already in the form and the support file. The Windows beta can also send diagnostics and feedback from the app. In **Settings › Diagnostics & feedback**, **Report a Problem** shows what will be sent, and it is encrypted and sent to the developer only when you press **Send**. A problem report carries the diagnostic bundle (records of numbers and codes, with no song names, file paths or accounts) plus your text and reply address; feedback carries only your text and reply address. An exit report also includes a minidump if one remains, and the window tells you before you send. The storage server deletes a report once the developer collects it, and after 90 days at the latest. If you do not want to send, just do not press **Send**; you can also create a support file under **Other ways, such as email** in the same window and attach it to an email.

<br>

<sub>Apple Music is a trademark of Apple Inc., Spotify of Spotify AB and YouTube Music of Google LLC. Fidenne is an independent app. It is neither affiliated with nor endorsed by Spotify, Apple or YouTube. All trademarks belong to their respective owners and are used solely for identification.</sub>

<sub>Used under free-to-use terms — see `LICENSE`. Third-party components in the app are listed in the `THIRD_PARTY_NOTICES.md`.</sub>
