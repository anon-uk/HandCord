# TriCord
![License](https://img.shields.io/badge/license-GPLv3-green)
![Platform](https://img.shields.io/badge/platform-Nintendo%203DS-red)
![Downloads](https://img.shields.io/github/downloads/2b-zipper/TriCord/total?style=flat&color=blue)
[![Discord](https://img.shields.io/badge/Discord-%235865F2.svg?style=flat&logo=discord&logoColor=white)](https://discord.gg/quYy9fK8tJ)

Discord client for Nintendo 3DS.

## Disclaimer

> **This project is developed for educational purposes only.**
> This is an unofficial Discord client and is not affiliated with or endorsed by Discord Inc.

This software is provided **"as is"**, and you use it at your own risk. The use of this application is entirely the user's own responsibility. The developers assume no responsibility for:
* Any damages, data loss, or account-related issues.
* Violations of Discord's **Terms of Service (ToS)** resulting from the use of this software.

## Screenshots
![login](screenshots/1.png)
![serverlist](screenshots/2.png)
![hamburger](screenshots/3.png)
![chat](screenshots/4.png)

## Features
- QR code and email/password authentication
- Text messaging with GIF search, server emoji, SD card attachments, embeds, reactions, and replies
- Multi-account support
- Server, channel, and forum thread navigation
- Customizable [themes](THEME_FORMAT.md) and internationalization (EN/JA)

## Custom Themes
TriCord supports custom themes. You can create your own theme by following the **[Theme Format Specification](THEME_FORMAT.md)**.
Check out the [TriCord-Themes](https://github.com/2b-zipper/TriCord-Themes) repository for sample themes.

## Installation

On a modded 3DS, open **FBI → Remote Install → Scan QR Code** and scan this code for the TriCord Media CIA. It uses the existing TriCord title ID, so installing it replaces the installed TriCord app.

![FBI QR code for the TriCord Media CIA](screenshots/fbi-cia-qr.png)

The CIA and Homebrew Launcher build are also available in the [HandCord release](https://github.com/anon-uk/HandCord/releases/tag/v0.6.1-media.4).

1. Download the latest release (CIA or 3DSX)
2. Install via FBI (CIA) or place in `/3ds/` (3DSX)
3. Launch and log in with QR code or email/password

### Login Methods

**QR Code** — Scan using the Discord mobile app.

**Email / Password** — Enter your credentials directly on the bottom screen.

**token.txt** — If you cannot use the above methods, you can log in using your Discord token:
1. Create a file named `token.txt` at `sdmc:/3ds/TriCord/token.txt`
2. Paste your Discord token inside (plain text, no extra whitespace)
3. Launch TriCord — it will automatically read the token, log in, and delete the file

> ⚠️ Never share your Discord token with anyone. Treat it like a password.

### ⚠️ Security Notice
The account information is stored in `/3ds/TriCord/accounts`. **Although this file is encrypted, never share it with others.** Sharing this file may allow unauthorized access to your Discord account.

## Building from Source

### Prerequisites
- [devkitPro](https://devkitpro.org/wiki/Getting_Started) with devkitARM

### Build

```bash
git clone https://github.com/2b-zipper/TriCord.git
cd TriCord
./scripts/build-ffmpeg.sh
make -j$(nproc)
```

Output: `TriCord.3dsx`, `TriCord.cia`, `TriCord.elf`

## Libraries

### devkitPro Libraries (via devkitPro pacman)
- [libctru](https://github.com/devkitPro/libctru) (zlib License)
- [citro3d](https://github.com/devkitPro/citro3d) (zlib License)
- [citro2d](https://github.com/devkitPro/citro2d) (zlib License)
- [libcurl](https://curl.se/libcurl/) (curl License)
- [mbedtls](https://github.com/Mbed-TLS/mbedtls) (Apache-2.0 OR GPL-2.0-or-later)
- [zlib](https://zlib.net/) (zlib License)

### Bundled Libraries (included in `library/`)
- [RapidJSON](https://github.com/Tencent/rapidjson) (MIT License)
- [stb_image](https://github.com/nothings/stb) (Public Domain / MIT License)
- [qrcodegen](https://github.com/nayuki/QR-Code-generator) (MIT License)
- [mlspp](https://github.com/cisco/mlspp) (BSD 2-Clause License)
- [libdave](https://github.com/discord/libdave) (MIT License)
- [WebRTC AECM](https://github.com/webrtc-mirror/webrtc) (BSD 3-Clause License)
- [libopus](https://opus-codec.org/) (BSD 3-Clause License)
- [ThorVG](https://github.com/thorvg/thorvg) (MIT License)

### Media playback
- [FFmpeg](https://ffmpeg.org/) 7.1.3 (LGPL 2.1 or later). The build script downloads and builds the pinned source with the decoders used by TriCord.

### Additional Resources
- CA bundle: [cacert-2025-12-02.pem](https://curl.se/docs/caextract.html) (Mozilla's CA certificate bundle)
- [Twemoji](https://github.com/jdecked/twemoji) (CC-BY 4.0 / MIT License)

## Usage

**DM/Server/Channel List**
- D-Pad: Navigate | A: Select | B: Back

**Message View**
- D-Pad: Scroll | B: Back | X: Open Menu | Y: Text input
- Tap **+** on the bottom screen or hold **L** and press **Y** for GIF search, server emoji, and file attachments.
- In the GIF picker, select a result to preview it, press **A** to send, or press **Y** to search again.
- Open **Emoji and stickers** from **+**, or open the regular reaction picker with **A**. The two rightmost tabs show server emoji and stickers. Press **X** inside the picker to browse another joined server. Discord applies its normal permissions and subscription rules when sending expressions across servers.
- GIF attachments and supported provider links animate in chat, including links with captions. GIF-style video embeds can fall back to a short silent loop when a GIF rendition is unavailable. Turn **GIF autoplay** on or off under **Settings → Chat**.
- Select an attachment or a message with a direct HTTPS media link and press **A** or choose **X → Play media**. Toggle these controls under **Settings → Chat → Media playback**. Press **A** to pause or resume and **B** to return to chat.
- Playback supports H.264 and MPEG-4 video in MP4, VP8/VP9 in WebM, and common AAC, MP3, Ogg Opus/Vorbis, FLAC, and WAV audio. Playback downloads up to 64 MiB to temporary SD storage. Use low-resolution clips for smoother playback. External player pages such as YouTube require a separate player.
- Choose a file from the SD card, optionally write a caption, then select **Send**. TriCord supports one file per message up to 10 MiB, subject to Discord's upload limits and channel permissions.

**General**
- Start: Exit the app | Select: Open the hamburger menu | L+R: Toggle Debug Log | R+L: Toggle Stats Overlay

Enable **800 px top screen** under **Settings → Appearance**, then restart TriCord. This mode is offered on 3DS models with a wide-capable top screen.

Config: `sdmc:/3ds/TriCord/config.json`

## FAQ

### Is there a possibility of an account ban/suspension?
Because WebSockets are properly implemented, the risk is relatively lower compared to previous Discord clients for the 3DS. However, since it is an unofficial client, I cannot guarantee that the risk is zero. You should assume that there is always a risk of getting banned. As stated in the disclaimer, I take no responsibility for any account bans or suspensions.

### The app crashes while loading guilds
This is caused by your account being in too many servers. Please use a different account with fewer guilds. I plan to improve this as much as possible in the future.

### The app is laggy / crashes frequently
This is due to the 3DS hardware limitations, so there is nothing I can do about it. Especially on the Old 3DS, the RAM is half that of the New 3DS and the CPU is much weaker, making it prone to running slowly. I recommend using a New 3DS for the most comfortable experience. While I might add features exclusive to the New 3DS in the future, rest assured that I will never drop support for the Old 3DS.

### I have a question
Feel free to ask in our [Discord server](https://discord.gg/quYy9fK8tJ).

### I found a bug
Please report it by opening a [GitHub Issue](https://github.com/2b-zipper/TriCord/issues) or by visiting the bug-reports channel in our Discord server.

### I want to add or improve a translation
Please help us translate TriCord into your language on our [Crowdin project](https://crowdin.com/project/tricord). If your language is not listed, you can request it directly by clicking the "Request New Language" button on the Crowdin page.

## License
This project is licensed under the GNU General Public License v3.0 - see the [LICENSE](LICENSE) file for details.

The license texts of TriCord and everything it ships with are in [romfs/licenses](romfs/licenses), which is embedded in the `.3dsx` and `.cia`.

## Credits
- [2b-zipper](https://github.com/2b-zipper) for the main development
- [Str4ky](https://github.com/Str4ky) for the French translation
- [AverageJohtonian](https://github.com/AverageJohtonian) for the Spanish translation
- [RossoDev](https://github.com/RossoDev) for the Italian translation
- [MorrisTheGamer](https://github.com/MorrisTheGamer) for the German translation
- [ReisuErx](https://github.com/ReisuErx) for the Polish translation
- [wiretoscreen](https://github.com/wiretoscreen) for the Brazilian Portuguese translation
- [murloc-tinyfin](https://github.com/murloc-tinyfin) for the Simplified Chinese translation
- [Discord Userdoccers](https://github.com/discord-userdoccers/discord-userdoccers) for the documentation of the Discord API
- And all other contributors!
