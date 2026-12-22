<!-- SPDX-FileCopyrightText: 2026 The Aural Authors -->
<!-- SPDX-License-Identifier: LicenseRef-Fidenne-Freeware -->
<!-- Translated from docs/user/EXPLANATIONS.md -->

# When you are curious

[한국어](../EXPLANATIONS.md) | English | [日本語](../ja/EXPLANATIONS.md)

Read this when you wonder "why does it do that?" For what is where, see the [User manual](MANUAL.md); for how to do something, see the
[Task guide](HOW-TO.md); if you are stuck, see the [Troubleshooting guide](TROUBLESHOOTING.md).

<a id="11-why-the-slope-limit-is-not-18-dboct"></a>
## Why does an overload warning appear?

The detector under the graph on the DSP page looks for places where your current settings make the sound too loud or the curve rise too steeply,
and warns about them. A warning alone does not change the sound.

AutoEq's own curves can slightly exceed these limits too. So the limits are not copied from AutoEq's numbers: the detector warns only about a narrow
boost that a single filter cannot produce, or a spot where both the combined curve and the boost-only curve are steep.
When a warning appears, you can choose how to fix it in **Suggest Correction… (보정 제안…)**.

<a id="12-why-the-boost-limit-is-62-db-and-above-10-khz-it-is-an-average"></a>
## Where does the boost warning start?

It appears where the fitted EQ curve goes above +6.2 dB, which is +6 dB plus the 0.2 dB margin AutoEq leaves when it builds a curve.
Above 10 kHz the band average is judged instead of a single point, because filters cannot follow the curve exactly there.

Clipping (the sound being cut off) is prevented not by this warning but by PCM headroom, below.

## How does EQ correction work?

Only one thing is automatic: **Prevent clipping — lower the preamp automatically (클리핑 막기 — Preamp 자동 낮춤)**, which is off by default. When on, if EQ, Ostrum and crossfeed
add up to more than 0 dB, it lowers only the Preamp by the amount needed. It never touches a band, and the curve keeps its shape.

Corrections that change bands happen only when you press **Apply Correction (보정 적용)** in **Suggest Correction… (보정 제안…)**. The window opens on **Industry convention (업계 관례)**: it lowers only the Preamp
and keeps the curve shape. If you choose **Improve (개선)** beside it, only the bands that cause an over-boost or a steep side are changed, by the smallest amount.
Improve changes the shape of the curve, so the window shows a warning and you decide whether to apply it. After applying, **Undo Correction (보정 되돌리기)** takes you back once.

## Why does Preamp go down?

Raising a range with EQ makes the whole sound louder and it may be cut off. Preamp lowers everything in advance by that much.
EQ files such as AutoEq's bring this value with them, so turning EQ on may make the sound a little quieter.

To make the shape easy to compare, the DSP graph is drawn without the Preamp. The Preamp is still applied to the sound.

<a id="2-why-there-are-three-gain-controls--pcm-headroom--eq-preamp--ostrum-headroom"></a>
## Why are there three settings that lower the volume?

All three lower the overall level, but they sit in different places and prevent different things.

- **PCM headroom**: at the very end of all processing, it prevents **clipping**. Automatic by default.
- **EQ Preamp**: at the very front of the EQ, it sets the EQ's level. It is the Preamp from the question above.
- **Ostrum Headroom**: inside Ostrum, it keeps Harmonics from being driven too hard. When a recommended value appears, you move it yourself. Only when you turn on **Automatically each time it changes (바뀔 때마다 자동으로)** beside it (off by default) does the knob follow the recommended value.

They are kept apart because lowering one to protect against one problem would change the sound of another. Automatic PCM headroom lowers only the boost
the first two have not already lowered, so the same amount is never lowered twice. Normally you do not need to touch any of the three.

## How is PCM Direct different from engine output?

With **PCM Direct**, Fidenne does not process the sound. The playback app's sound goes through macOS to the DAC, and the DAC's sample rate is not matched track by track
but set once at start (44.1 kHz for Spotify). If it differs from the track's, macOS converts it. EQ, Ostrum and crossfeed are not applied.

With **engine output** (DSD or PCM oversampling), the Fidenne engine processes the sound and sends it to the DAC. Even with EQ and the rest all off, the conversions that format needs
(upsampling, modulation, dither, headroom) still apply, so the character of the sound can vary with the filter and modulator you choose.

## Which devices can use engine output?

The engine's PCM output is chosen from supported rates in the 44.1 and 48 kHz families (44.1 to 768 kHz), and a new configuration keeps the source rate by default. A DAC connected directly by USB can be used
if it is a 2-channel device that takes at least one of them (DSD only if that DAC can unpack DoP). A DAC that does not take 352.8 kHz can still be used by lowering the rate to one it takes.
A device that takes none of the supported rates from 44.1 to 768 kHz, or is not 2-channel (some dongles, 4- and 8-channel interfaces), is marked at the end of its name in the output device list and plays only in PCM Direct.

Fidenne processes the sound with EQ, Ostrum, crossfeed and filters and sends it to built-in speakers, the 3.5 mm jack, AirPods (Bluetooth) and HDMI too. macOS mixes the result through its system mixer before sending it to the device, so it is not bit-perfect (**via system mixer · not bit-perfect (시스템 믹서 경유 · 비트 퍼펙트 아님)**).
The engine processes at the highest supported rate from 44.1 to 768 kHz at or below the device's current rate, and macOS converts to the device rate if needed. macOS decides the device's rate and volume; the volume is the Mac's. For a bit-perfect output use an external DAC's integer PCM or DSD.

If you have not chosen a DAC yet, or it has not been confirmed, the app starts in PCM Direct. A DAC that accepts DSD can also be sent DSD.

## How is the output rate decided?

The **output rate** is the rate the engine sends to the DAC, and the filters and EQ also run at that rate. If you pick one, every song goes out at that rate.
With **Follow the source's rate family** on, the song's family is followed — a 44.1 kHz-family song (44.1 · 88.2 · 176.4 …) goes out in the 44.1 family and a 48 kHz-family song (48 · 96 · 192 …) in the 48 family,
avoiding a conversion that is not a whole multiple (such as 44.1 → 48). What you choose then is a multiple, and **Auto (highest the device takes)** is the highest multiple the DAC takes.
If a song's rate is not known yet or is only a guess, the family is not changed, and between songs that change family the DAC goes briefly quiet while it locks to the new rate.
Whether a higher rate sounds better has not been checked. At low rates the 24-bit noise margin may fall short of the reference, and the screen says so when it does.

## Why is there silence between songs?

Between songs where the rate changes, the DAC needs time to settle on the new rate, so digital silence is put in front so that the first sound of the new song is not cut.
**Unchanged** leaves the end of the song as it is and puts a short silence in front only when the rate changes. **Smooth** fades the last 0.02 s of a song.
If the first sound is still cut off, make the per-DAC wait (**Wait when the rate changes**) longer. This applies to PCM output of local files.

## Why can an EQ with filters in the treble sound different?

A digital EQ filter is an analog filter carried into the digital domain, and depending on how it is carried the curve bends near half the output rate (Nyquist) and differs from what you set.
The current version computes the coefficients to match their analog prototypes, so at high frequencies (especially above 16 kHz) the curve you set is closer to the real curve. An EQ with filters in the treble
can sound slightly different with the same settings. At 352.8 kHz and in DSD the difference is tiny; it is clearer at low rates such as 44.1 · 48 kHz.

## Why does the DAC rate stay when a track moves on by itself?

Changing a DAC's sample rate means stopping the sound for a moment and opening it again. Doing that while one track runs into the next could cut or pop the sound,
so Fidenne **does not touch sound you are hearing.** When a track moves on by itself and the rate differs, it keeps the current rate and macOS converts.

Matching the rate to a track happens only when you pick the track yourself, before any sound. The rate learned for each track is remembered by service and by evidence
(track · album) and used then. An album with a different release is not treated as the same memory.

## Why does Trellis sometimes stop playback?

Trellis chooses each bit while looking at the sound still to come, so the calculation is heavy. Sound has to reach the DAC at fixed moments;
if this Mac cannot finish the calculation by then, Fidenne stops playback and tells you why instead of sending broken sound. Switching to ‘Precise’,
‘Safe’ or CLANS makes the calculation lighter. Fidenne never changes the method for you; the choice is yours.

## How are Cardinal Sinc 128K and 64K different from other filters?

They are fixed-length sinc filters in the long-tap extension: 128K has about 131,000 taps (delay about 116 ms) and 64K about 65,500 (delay about 70 ms).
Both have a fixed cutoff of 22.05 or 24 kHz, and the twin with **follows source (레이트 연동)** at the end of its name (formerly **따라감**) lets the cutoff follow the song's rate.
On 44.1 and 48 kHz songs the twin has the same coefficients and sounds the same; it differs only on songs at other rates.
The longer the filter, the longer the sound takes to come out, so video may drift.

## Where is lyrics translation done?

With translation on, Fidenne tries these in order and drops to the next when one does not work: (1) the AI provider you chose with your own API key (only if you turned it on) →
(2) the Apple model on this Mac (Apple Intelligence, no key, the lyrics never leave the Mac) → (3) macOS translation → (4) the original.
Only (1) sends the lyric lines and the title · artist directly to the chosen provider, and charges go to your account. (2) to (4) send nothing out of the Mac.
Fidenne never quietly switches to another provider because one failed. What goes out is in the [privacy policy](../../../PRIVACY.en.md).
Translations are for your own listening on this Mac; if you publish lyrics or translations elsewhere, that is your responsibility. Lyrics remain the property of their rights holders.

## Why is Fidenne Inlet installed separately?

Fidenne Inlet is a virtual audio device that music apps can send sound to as if it were a speaker. On macOS such a device is loaded
by the system audio service, not by an app, so it cannot live inside the app; it has to be in the system folder
(`/Library/Audio/Plug-Ins/HAL`). That is why installing it asks for an administrator password once and restarts the audio service,
which briefly stops all sound. Other virtual audio devices are installed the same way.

Inlet is the only thing installed, and Fidenne checks its signature again right before installing it. To remove it, press
**Remove… (제거…)** in **Input/Output · Diagnostics (입출력 · 진단) › Input and output devices (입력과 출력 장치)**.

If you would rather not install anything, choose **System tap (시스템 탭)** in the first-run setup. It needs no installation, but macOS
hands the sound over converted to 48 kHz. Inlet is recommended because it receives the playing app's original sample rate.

## Where does an update connect to?

An update check reads the new-version notice file on github.com. GitHub sometimes hands this file or the new version over to
`release-assets.githubusercontent.com`. For the app's other connections, a pointer to another address is followed only when that
address is allowed. For updates the app checks only the first address, and the update tool (Sparkle) follows what comes after it
itself, so this one place is the exception where the app cannot check the pointer again. A downloaded new version is installed only
when its signature checks out, and only when you choose to install it in the update window. What goes out is in the
[privacy policy](../../../PRIVACY.en.md).

## Why must the Safari extension be opened from the Applications folder?

The Safari extension is inside the Fidenne app, and Safari finds it when the app is in a proper place such as the Applications folder.
An app opened straight from the downloaded .dmg or from the Downloads folder is run by macOS from a separate temporary copy, and Safari
cannot show its extension. Fidenne notices this and says `The Safari extension appears in Safari only after you move Fidenne to the Applications folder and open it again.`
(move Fidenne to the Applications folder and open it again for the extension to appear in Safari).

## Why do multichannel files go out unprocessed?

Fidenne's EQ · Ostrum · crossfeed · filters are made for two channels. A 5.1 · 7.1 · 7.1.4 file is sent sample for sample to the speakers of a multichannel output device, matched by channel name, with no downmix and no processing.
If the device does not accept that many channels, Fidenne does not quietly reduce to two; it says why and stops. To listen on headphones, pick a spatial Audio Unit yourself in the **Multichannel input plug-in** of **DSP › Plug-in**; the two channels it returns continue to EQ and the output. The processing is the chosen plug-in's own.

## Why does multichannel input receive at 48 kHz?

When receiving as **Multichannel (다채널)** (Input/Output · Diagnostics › Input › Fidenne Inlet › **Channel (채널)**, beta), the input rate is fixed at 48 kHz and does not restart for each song. This path does not use the per-song rate matching, so a 2-channel song is also received at 48 kHz and goes through the plug-in. To keep the original rate, leave it at **2 channels (2채널)**. Through a plug-in the sound is processed; sent to a multichannel output device without a plug-in, the received samples are not changed and the volume is set on the output device.

## Why does the video play without sound?

The video page in Album Mode is a screen for listening to music, so it mutes the video and moves it to the music's position. It matches only when the page can report the video's position, and says so when there is nothing to match.
If a web page tries to turn the video's sound back on, it is muted again unless a person pressed it. The videos you used for songs are remembered only on this Mac.


## Why does Subtitle over the video show the video larger on a narrow screen?

In video only, the **Lyrics column** takes its own width beside the video, and the video keeps its width-to-height shape in the space that is left. On a narrow window such as a laptop that space is small, so the video is small. **Subtitle over the video** puts the lyrics on top of the picture, so the video can use the whole window. Which is better depends on the screen width and your taste, so you choose it yourself with **Lyrics in the big view**.

## Why does a YouTube Music press go to that browser?

When more than one browser is connected, Fidenne treats the YouTube Music tab you brought to the front last as the place you used most recently. A tab that becomes visible by itself, or only plays sound, does not count; only the tab you clicked forward does. Bringing it forward plays and stops nothing by itself; only the next press that chooses a song uses that tab.

## Common questions about the Windows version

The answers below are for the Windows version 0.1.1-Beta. The installation steps are in [Install and use guide «Windows version»](GUIDE.md#windows-version--installing-and-first-launch).

### Why does a blue "Windows protected your PC" screen appear when I open the installer?

When Smart App Control is on in Windows 11, it blocks this unsigned installer and prevents installation. We don’t currently support this configuration. We’re considering a signed installer for a future release.

This beta installer is unsigned. If Windows SmartScreen warns you, choose **More info → Run anyway** only after verifying that the file came from the official release.

### Do I need administrator rights to install?

No. Fidenne installs into your own user folder (`%LOCALAPPDATA%\Programs\Fidenne`), so no administrator password is needed.
At the end of the installation, though, Windows may ask once whether a firewall rule may be added (a rule that lets devices on the same network reach Fidenne on this PC, private networks only).
One rule lets Fidenne Remote reach your PC on the same network. If you decline, installation finishes, but the firewall may block the remote.

### What stays after I uninstall?

When you uninstall under Settings › Apps › Installed apps, the uninstall window shows the checkbox **Also remove my settings, library records, sign-ins and cookies**.

- **Always removed**: the program, its Start menu and desktop shortcuts, the "Start Fidenne when I sign in to Windows" entry, the connection that Fidenne registered in Chrome and Edge for the browser extension, and the firewall rules Fidenne added.
- **Kept when the box is unticked (default)**: `%APPDATA%\Fidenne` and `%LOCALAPPDATA%\Fidenne`, which hold your settings, library records, playlists, cache and diagnostic records, the sign-ins stored in Windows Credential Manager, and the sign-in cookies of the Apple Music and video pages (WebView2). A later install picks them up again.
- **When the box is ticked**: both folders (sign-in cookies included) and Fidenne's entries in Credential Manager are deleted too.
- **Kept either way**: diagnostic .zip files you made (in Downloads), the Fidenne extension you added to your browser (remove it in the browser), and VB-Cable if you installed it.

### How do I get updates?

To check manually, choose **Settings › General › About › Check for Updates…**. With GitHub access and automatic checks enabled, Fidenne checks every 4 hours. It checks about 30 seconds after launch if it has never checked automatically or the last automatic check was at least 4 hours ago. To stop automatic checks, turn off **Check for new versions automatically (every 4 hours)** in **Settings › Services & privacy › Network destinations**. Fidenne asks before installing and verifies the update signature first.

### How is the sound of streaming apps received?

Choose an input under **Input/Output › How streaming sound is taken**. **Automatic** (the default) applies DSP to app audio or VB-Cable input only when the original audio can be isolated. **Whole system** includes other apps and notifications.

**App only** captures the Spotify or Apple Music desktop app. For YouTube Music it captures the browser, so you may hear other Chrome or Edge tabs too. Apple Music plays inside Fidenne without VB-Cable. Streaming DSP needs the original audio kept apart from the processed sound. If you have a spare output device, choose it under **Input/Output** as **Auxiliary output for DSP (unused device)** — nothing to install. Turn off any speakers on that device, but leave it unmuted in Windows. Without a spare device you can use VB-Cable (free). If Fidenne can’t isolate the original audio, Automatic mode plays the stream without DSP. To route Spotify or your browser through VB-Cable, set the app’s output to **CABLE Input** in the Windows volume mixer.

Whichever way you use, the received sound is processed only on this PC and never leaves it.

### Which features are only in the Mac version?

Windows does not include Bluetooth for the remote, the Safari extension, library import via the Mac Music app or MusicKit, a separate video settings page or ad blocking. Open **Video** in album view to register a search site. After the mobile app launches, use Fidenne Remote on an iPhone or iPad on the same network to control playback. On Windows it is off by default. Turn it on in **Settings › Services & privacy** and pair your device.

The Mac's virtual audio device Fidenne Inlet is not there either; the Windows version uses the ways of receiving sound above instead. Other limits are in [Known Limitations](KNOWN_LIMITATIONS.md).

### How do I report a problem on Windows?

The Windows beta can also send diagnostics and feedback from the app. In **Settings › Diagnostics & feedback**, **Report a Problem** shows what will be sent, and it is encrypted and sent to the developer only when you press **Send**. A problem report carries the diagnostic bundle (records of numbers and codes, with no song names, file paths or accounts) plus your text and reply address; feedback carries only your text and reply address. An exit report also includes a minidump if one remains, and the window tells you before you send. The storage server deletes a report once the developer collects it, and after 90 days at the latest. If you do not want to send, just do not press **Send**; you can also create a support file under **Other ways, such as email** in the same window and attach it to an email. fidenne.support@gmail.com
The steps are under **Windows version** in [Task guide §20](HOW-TO.md#20-send-a-support-file-when-something-goes-wrong).
