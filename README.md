<div align="center">

<img src="docs/assets/icon.png" alt="CoffeeFlix icon" width="140">

# CoffeeFlix

**A media app for the Wii U: YouTube, Twitch, Jellyfin, radio, podcasts and your own files, all on the TV or the GamePad.**

[![Website](https://img.shields.io/badge/website-roastedd.github.io%2FCoffeeFlix-6f4e37?logo=safari&logoColor=white)](https://roastedd.github.io/CoffeeFlix/)
[![Latest release](https://img.shields.io/github/v/release/Roastedd/CoffeeFlix?label=latest&color=2ea44f)](https://github.com/Roastedd/CoffeeFlix/releases/latest)
[![Downloads](https://img.shields.io/github/downloads/Roastedd/CoffeeFlix/total?color=blue)](https://github.com/Roastedd/CoffeeFlix/releases)
![Platform: Wii U](https://img.shields.io/badge/platform-Wii%20U%20(Aroma%20%2F%20Tiramisu)-009ac7)
![Languages: 11](https://img.shields.io/badge/languages-11-blue)
[![License: PolyForm Noncommercial](https://img.shields.io/badge/license-PolyForm%20NC%201.0.0-orange)](LICENSE.md)
[![Ko-fi](https://img.shields.io/badge/support-Ko--fi-ff5e5b?logo=ko-fi&logoColor=white)](https://ko-fi.com/ubecatstudio)
[![PayPal](https://img.shields.io/badge/support-PayPal-003087?logo=paypal&logoColor=white)](https://www.paypal.me/katsupop)

[**Website**](https://roastedd.github.io/CoffeeFlix/) ·
[**Download**](https://github.com/Roastedd/CoffeeFlix/releases/latest) ·
[Features](#what-it-does) ·
[Install](#installing) ·
[Controls](#controls) ·
[Formats](#formats-and-tips) ·
[Build](#building) ·
[Report a problem](https://github.com/Roastedd/CoffeeFlix/issues) ·
[Support](#support)

<img src="docs/assets/shots/home.jpg" alt="CoffeeFlix Home screen" width="90%">

<table>
  <tr>
    <td><img src="docs/assets/shots/youtube.jpg" alt="YouTube"></td>
    <td><img src="docs/assets/shots/player.jpg" alt="Video player"></td>
    <td><img src="docs/assets/shots/channel.jpg" alt="A YouTube channel"></td>
  </tr>
  <tr>
    <td><img src="docs/assets/shots/radio.jpg" alt="Internet radio"></td>
    <td><img src="docs/assets/shots/podcasts.jpg" alt="Podcasts"></td>
    <td><img src="docs/assets/shots/reader.jpg" alt="Comic and book reader"></td>
  </tr>
</table>

<sub><i>Screenshots from the app.</i></sub>

</div>

**Visit the project page: [roastedd.github.io/CoffeeFlix](https://roastedd.github.io/CoffeeFlix/)** for downloads, the feature board and the roadmap.

CoffeeFlix is free. If you enjoy it, you can [buy me a coffee on Ko-fi](https://ko-fi.com/ubecatstudio). ☕

> [!IMPORTANT]
> **Official sources.** The only official downloads are the [releases on this repository](https://github.com/Roastedd/CoffeeFlix/releases) and [roastedd.github.io/CoffeeFlix](https://roastedd.github.io/CoffeeFlix/). Builds offered anywhere else under this name are not from me.

## Contents

- [What it does](#what-it-does)
- [Installing](#installing) · [Controls](#controls) · [Settings](#settings) · [Formats and tips](#formats-and-tips)
- [Building](#building) · [Translations](#translations)
- [Support](#support) · [License](#license) · [Credits](#credits)

## What it does

| | |
| --- | --- |
| ▶️ **YouTube** | No sign-in needed. Subscriptions live on your SD card, and so does the *For you* feed, which learns from what you watch without sending anything anywhere. You get channel pages (videos, Shorts, live, playlists), search, *Watch later*, history, captions and [SponsorBlock](https://sponsor.ajay.app) skipping. Chapters show on the seek bar and in a list, an *Up next* panel sits beside the video, comment times are tappable, and a search page keeps your history (forget one search with Y, or clear them all). Pick 360p to 1080p from the player; 720p is the default. Videos with dubbed audio play in their original language, and the player lists the dubs if you'd rather hear one. |
| 🎞️ **Jellyfin** | Sign in with Quick Connect or a password. Continue watching, next up, seasons and episodes, server subtitles, and your progress syncs back to the server. When an episode ends, the next one starts after a countdown you can cancel (and YouTube can do the same with its suggested video). |
| 🎮 **Twitch** | Sign in with a code from your phone, see the channels you follow, and watch live channels and past broadcasts at the quality you choose. Chat has emotes and its own on-screen keyboard. |
| 📻 **Radio** | The 40,000+ stations of radio-browser.info, by country or genre, with the song that's playing. Keep favorites with a heart, add your own station by its stream address, and find what you played lately. BBC local radio and UK stations play too. |
| 🎙️ **Podcasts** | Search Apple's directory, subscribe, and pick up episodes where you left off. |
| 🎵 **Navidrome** and other Subsonic servers | Your own music library, with cover art. |
| 🗂️ **Your own files** | Videos (with `.srt` subtitles), music, photos, and comics and books (CBZ, EPUB) from the SD card, from a Windows, Mac or NAS share (SMB), or from a DLNA server such as Plex, which it finds on its own. Photos open fast, even 24-megapixel ones, and play as a slideshow with music that follows the people in the picture. You can also send files to the SD card from your phone or computer over Wi-Fi (*My Media > Receive files*), and move files and folders around in *My Media*. Many more file types play, such as Windows Media, old phone videos, Flash video and RealMedia. |
| 📀 **DVDs you own** | Play your own disc images (`.iso`, including split images) and `VIDEO_TS` folders from *My Media*, with a title picker, chapters, subtitles and the audio language you choose. Copy-protected discs aren't played. |
| 🕹️ **Your Wii U games** | A Games section with your installed games and their pictures, a *Recently played* row on Home, and games start straight from CoffeeFlix. |
| 👥 **Profiles and Kids profiles** | Everyone gets their own picture, history and settings. A Kids profile only shows the channels you pick, a grown-ups' code (PIN or button combination) gets you out, and screen time limits can differ on school days and weekends. |
| ✨ **Make it yours** | Choose the page CoffeeFlix opens on, hide the sections you don't use, a greeting and a birthday surprise, quiet sounds with their own volume, and a sleep timer that fades the sound out. |
| 📱 **GamePad as a remote** | Browse on both screens, then control playback from the GamePad while the video plays on the TV. |
| 🏠 **Home and search** | A Home screen and search that cover all of the above, and music that keeps playing while you browse. |
| 🌍 **11 languages** | In English, Tagalog, Spanish, French, German, Italian, Portuguese, Dutch, Japanese, Chinese and Korean. It follows the Wii U's language, or you can pick one under *Settings > Language*. |

## Installing

1. Download the zip from the website or the releases page.
2. Extract it to the root of your SD card. The app ends up in `sd:/wiiu/apps/coffeeflix/`.
3. Start CoffeeFlix from the Wii U Menu. You need [Aroma](https://aroma.foryour.cafe).

Still on Tiramisu? Download `coffeeflix-tiramisu.zip` from the releases page instead, extract it the same way and start CoffeeFlix from the Homebrew Launcher. It's newer and less tested than the Aroma version, so please report any problems.

For local media, put files in the `Videos`, `Music`, `Photos` and `Books` folders the app creates next to itself.

### Connecting things

- **Jellyfin**: enter your server's address, like `http://192.168.1.20:8096`, then approve the Quick Connect code from the Jellyfin app on your phone, or type your password.
- **Network shares**: *My Media > Network shares > Add share*. Enter the computer's IP address (or `\\host\share`), the share name and your login; leave the login empty for guest shares.
- **DLNA servers** appear under *My Media > Media servers* once sharing is turned on in the server.
- **Each Wii U user signs in on their own**: Jellyfin and YouTube sign-ins belong to the Wii U user who started CoffeeFlix, so everyone in the house can use their own accounts. Settings, network shares and what's saved on the SD card are shared.
- **Your YouTube subscriptions**: get `subscriptions.csv` from [Google Takeout](https://takeout.google.com) (*YouTube and YouTube Music > subscriptions*), or a NewPipe or LibreTube export saved as `subscriptions.json`. Put it in `sd:/wiiu/apps/coffeeflix/` and choose *Settings > Import YouTube subscriptions*.

## Controls

The GamePad (including the touch screen), Pro Controller, Classic Controller and Wii Remote all work.

| Button | Anywhere |
|--------|----------|
| D-Pad / left stick | Move |
| A | Select |
| B | Back. At the top of a section it opens the sidebar; press it again to go Home |
| X | The action shown at the bottom right. On a YouTube video it opens a menu: go to the channel, subscribe, *Watch later*, *Not interested* |
| Y | On a YouTube video: *Not interested* |
| + | *Now Playing*, while music or radio plays in the background |

| Button | Video player |
|--------|--------------|
| A | Play / pause |
| D-Pad left / right | Back / forward 10 seconds |
| L, ZL / R, ZR | Back / forward 30 seconds |
| Y | Subtitles |
| X | Audio track (on YouTube, the language) |
| D-Pad up / down | Show the controls: quality, subtitles and, on YouTube, *Subscribe* |
| B | Close |

In photos, L and R flip through pictures, A zooms and Y starts a slideshow. In the reader, L and R turn pages and Y switches between fitting the page and the width. Books reopen where you stopped.

## Settings

Language, accent color, sounds, screensaver, default quality for YouTube, Jellyfin and Twitch, 60 fps video, how the Wii U decodes video, subtitles and captions, SponsorBlock, your region, and importing or exporting YouTube subscriptions. They're saved in `sd:/wiiu/apps/coffeeflix/coffeeflix.json`.

## Formats and tips

The Wii U decodes H.264 in hardware, up to 1080p. Everything else (HEVC, VP8/VP9, MPEG-1/2/4) is decoded on the CPU and is only smooth at 480p or so. If a local file stutters, convert it:

```bash
ffmpeg -i input.mkv -map 0 -c:v libx264 -profile:v high -level 4.0 -pix_fmt yuv420p \
  -preset medium -crf 21 -vf "scale=-2:720" -c:a aac -b:a 192k -c:s copy output.mkv
```

Audio can be MP3, AAC, FLAC, Vorbis, Opus, ALAC, WavPack, WAV, AC-3, Windows Media Audio, AIFF or Monkey's Audio (surround is mixed down to stereo). Subtitles can be embedded SRT, ASS, WebVTT or mov_text, or an `.srt` file next to the video. Jellyfin plays what the Wii U can handle directly and has the server convert the rest.

If a video stutters, lower the quality from the player. 60 fps video is off by default because it's twice the work for the console; YouTube only has 30 fps versions of 60 fps videos up to 480p.

If the Wii U's hardware decoder gives no picture, the player switches to a safer mode by itself (hardware decoding without B-frames, then software decoding) and remembers it. You can change it back under *Settings > Video decoding*.

**If something goes wrong**, CoffeeFlix writes a log of every run to `sd:/wiiu/apps/coffeeflix/coffeeflix.log`, and keeps the one before as `coffeeflix-previous.log` (the one you want after a freeze). Please attach it when you report a problem.

## Building

GitHub Actions builds every push ([build.yml](.github/workflows/build.yml)). Pushing a numeric `v*` tag prepares a **draft** release with a source manifest and checksums. Public release requires device testing and explicit approval; see [the release process](docs/RELEASING.md).

To build it yourself, Docker is enough:

```bash
tools/docker-build.sh            # the first run also builds FFmpeg-wiiu and libsmb2 into deps/
tools/docker-build.sh DEBUG=1    # debug build
```

With devkitPro installed (`wut`, `wiiu-sdl2*`, `wiiu-curl`, `ppc-jansson`, `ppc-tinyxml2`, `ppc-giflib`, `ppc-libzip`, `ppc-libjpeg-turbo`), run `tools/build-deps.sh` once and then `make`. `WIIU_IP=192.168.x.x tools/deploy.sh` copies a build to a Wii U running an FTP server.

FFmpeg-wiiu is patched during the build; the patches are in [tools/patches](tools/patches).

### Choosing a developer build

A developer update server can offer multiple local checkouts at once:

```bash
tools/dev-update.sh --no-build --also-project /path/to/another/checkout
```

With Developer updates enabled, **Settings > Updates > Build to install** lists the signed builds offered by that server. Select a build, download it, then choose **Install and close**. Cancel a pending download or staged installation before selecting another build. Automatic updates only update the current build variant; they do not switch variants.

Each checkout identifies its variant in `src/core/build_variant.hpp`. Build each checkout before offering it. Older clients receive the server's primary build once, gaining the chooser after installation. The installed application still occupies one Wii U slot.

### Translations

The interface text is English in the code, wrapped in `tr("...")`, and each language has a file in [content/lang](content/lang) that maps it to that language. `tools/i18n.py` shows what each language is missing and catches mistakes, and `tools/i18n.py update` adds new text to every file. Corrections from native speakers are welcome.

## Support

CoffeeFlix is free and made in my spare time. If it's become part of your Wii U setup and you'd like to say thanks, you can [support it on Ko-fi](https://ko-fi.com/ubecatstudio) or [chip in via PayPal](https://www.paypal.me/katsupop). Bug reports and ideas in the [issues](https://github.com/Roastedd/CoffeeFlix/issues) help just as much.

## License

CoffeeFlix is source-available under the [PolyForm Noncommercial License 1.0.0](LICENSE.md). You can use it, change it and share it for anything noncommercial. Selling it or building it into a commercial product needs permission.

The libraries, fonts and data it includes keep their own licenses. They're listed in [content/licenses](content/licenses/NOTICES.txt), which also ships inside the app (*Settings > Licenses*). FFmpeg and libsmb2 are LGPL: you can change them and rebuild CoffeeFlix with your versions using this repository.

## Credits

- [devkitPro](https://github.com/devkitPro): the toolchain, wut and the Wii U SDL2 port
- [FFmpeg](https://github.com/FFmpeg/FFmpeg), and [FFmpeg-wiiu](https://github.com/GaryOderNichts/FFmpeg-wiiu) by GaryOderNichts for hardware H.264
- [libsmb2](https://github.com/sahlberg/libsmb2) by Ronnie Sahlberg
- Inter by Rasmus Andersson (SIL OFL) and Material Icons by Google (Apache 2.0)
- The [radio-browser.info](https://www.radio-browser.info) station directory
- [SponsorBlock](https://sponsor.ajay.app) segment data (CC BY-NC-SA 4.0)
- Boot sound: "Game-Main-Menu-Fluids" by [LightMister](https://freesound.org/people/LightMister/sounds/769925/) (CC0)
- CoffeeFlix began as a fork of [cafemp](https://github.com/whateveritwas/cafemp) by whateveritwas and has since been rewritten.
