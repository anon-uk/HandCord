# HandCord
![License](https://img.shields.io/badge/license-GPLv3-green)
![Platform](https://img.shields.io/badge/platform-Nintendo%203DS-red)
![Version](https://img.shields.io/badge/version-1.0.0-5865F2)

Full-featured Discord client for Nintendo 3DS, forked from and expanding upon [TriCord](https://github.com/2b-zipper/TriCord).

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
- **Authentication & Multi-Account**: QR code login, email/phone + password with 2FA/SMS, `token.txt`, and instant account switching
- **Full Chat Experience**: Markdown, replies with **Jump to Reply**, edits, deletes, **Message Forwarding**, **Pin / Unpin & Pinned Messages viewer**, **In-channel & Server Message Search**, spoilers, interactive bot components & modals, and reactions
- **Auto-Playing GIFs & Rich Media**: Inline auto-playing GIFs for Discord CDN attachments, Tenor, Giphy, Klipy, Imgur `.gifv`, and MP4/WebM `gifv` loops, plus built-in FFmpeg video & audio playback (H.264/MPEG-4/VP8/VP9/AAC/MP3/Opus/Vorbis/FLAC/WAV) and SD card file uploads
- **Friends & Direct Messages**: Dedicated **Friends** screen (`Online`, `All`, `Pending`, `Blocked`), Send/Accept/Decline friend requests, Remove/Block/Unblock users, Start new DMs, and Close DMs
- **Polls & Expressions**: Vote on polls, **Create Polls** directly from the `+` composer, GIF search picker, server emojis, and animated APNG/Lottie stickers
- **Server, Channel & Thread Management**: Server folders, **Member List** (sorted by online status), **Create / View / Join / Leave Threads**, **Join Server via Invite**, **Create Invite**, **Leave Server**, and per-server/per-channel mute & notification settings
- **Profiles, Custom Status & Inbox**: **Custom Status** text, full **User Profile** viewer (bio, pronouns, accent banner, role chips, mutual servers, DM/Friend/Block actions), `@mention` & `#channel` composer pickers, and **Mentions Inbox** with one-tap jump to message
- **Voice Chat & Calls**: Voice channels and DM calls with Opus audio, DAVE E2EE, WebRTC echo cancellation, mic gain, and per-user volume controls
- **Customizable UI**: Dark, Light, and custom JSON [themes](THEME_FORMAT.md), optional 800 px wide top screen mode, and multi-language support

## Custom Themes
HandCord supports custom themes. You can create your own theme by following the **[Theme Format Specification](THEME_FORMAT.md)**.
Place theme `.json` files in `sdmc:/3ds/HandCord/themes/`.

## Installation

HandCord uses its own 3DS Title ID (`0x48C0D` / `CTR-N-HCRD`), so it installs cleanly alongside TriCord without overwriting it.

On first launch, HandCord **automatically migrates** your existing accounts, settings, `token.txt`, and custom themes from `sdmc:/3ds/TriCord/` into `sdmc:/3ds/HandCord/` (leaving your TriCord folder intact).

On a modded 3DS, open **FBI → Remote Install → Scan QR Code** and scan this code for the HandCord CIA:

![FBI QR code for the HandCord CIA](screenshots/fbi-cia-qr.png)

1. Download the latest `HandCord.cia` or `HandCord.3dsx` from [Releases](https://github.com/anon-uk/HandCord/releases)
2. Install `HandCord.cia` via **FBI**, or place `HandCord.3dsx` in `sdmc:/3ds/`
3. Launch **HandCord** and log in with QR code, email/password, or `token.txt`

### Login Methods

**QR Code** — Scan using the Discord mobile app.

**Email / Phone & Password** — Enter your credentials directly on the bottom screen.

**token.txt** — If you cannot use the above methods, you can log in using your Discord token:
1. Create a file named `token.txt` at `sdmc:/3ds/HandCord/token.txt`
2. Paste your Discord token inside (plain text, no extra whitespace)
3. Launch HandCord — it will automatically read the token, log in, and delete the file

> ⚠️ Never share your Discord token with anyone. Treat it like a password.

### ⚠️ Security Notice
Account information is stored in `sdmc:/3ds/HandCord/accounts`. **Although this file is encrypted using the 3DS hardware keyslot, never share it with others.**

## Usage

**Navigation (Global)**
- **Select**: Open the Hamburger Menu (**Servers**, **Friends**, **Mentions Inbox**, **Join Server**, **Settings**, **About HandCord**, plus Account Switcher & **Status / Custom Status** via **Y** on the account card)
- **Start**: Exit the app | **L+R**: Debug Log | **R+L**: Stats Overlay

**DM / Server / Channel List**
- **D-Pad**: Navigate | **A**: Select | **B**: Back
- **X**: Context menu (Servers: Mute, Notifications, Mark Read, **Join Server**, **Leave Server**; Channels: **Pinned Messages**, **Search**, **Members**, **Threads**, **Create Thread**, **Create Invite**, Mute; DMs: **Pinned Messages**, **Search**, **Close DM**)

**Message View**
- **D-Pad**: Scroll | **B**: Back | **Y**: Type message
- **X**: Message menu (**Reply**, **Jump to Reply**, **Forward Message**, **Pin / Unpin**, **Start Thread**, **View Profile**, **React**, **Play media**, **Edit**, **Delete**)
- Tap **+** (or hold **L + Y**): Composer & Tools (**GIFs**, **Emoji & Stickers**, **Attach File**, **Mention @User**, **Link #Channel**, **Create Poll**, and **Channel Tools** → Pinned Messages, Search Messages, Members, Threads, Create Invite)
- Toggle **GIF autoplay** and **Media playback** under **Settings → Chat**, and **800 px top screen** under **Settings → Appearance**.

**Friends & Mentions Inbox**
- **Friends**: **L / R** switches tabs (`Online`, `All`, `Pending`, `Blocked`), **A** messages/accepts/unblocks, **X** opens user actions, **Y** adds a friend by username.
- **Mentions Inbox**: **A** jumps straight to the mentioned message in its channel, **Y** refreshes.

Config & Logs: `sdmc:/3ds/HandCord/settings.json` and `sdmc:/3ds/HandCord/handcord.log`

## Building from Source

### Prerequisites
- [devkitPro](https://devkitpro.org/wiki/Getting_Started) with `devkitARM`, `3ds-dev`, `3ds-curl`, `3ds-mbedtls`, `3ds-zlib`
- `makerom` and `bannertool` on `PATH` (for `.cia` builds)

### Build

```bash
git clone https://github.com/anon-uk/HandCord.git
cd HandCord
./scripts/build-ffmpeg.sh
make -j$(nproc)
```

Output: `HandCord.3dsx`, `HandCord.cia`, `HandCord.elf`

## Libraries
- **devkitPro**: `libctru`, `citro3d`, `citro2d`, `libcurl`, `mbedtls`, `zlib`
- **Bundled**: RapidJSON, stb_image, qrcodegen, mlspp, libdave, WebRTC AECM, libopus, ThorVG
- **Media**: FFmpeg 7.1.3 (LGPL 2.1+)
- **Resources**: Mozilla CA bundle (`cacert-2025-12-02.pem`), Twemoji

## License
This project is licensed under the GNU General Public License v3.0 — see [LICENSE](LICENSE) and `romfs/licenses/` for details.

## Credits
- [anon-uk](https://github.com/anon-uk) — HandCord development, media playback, GIF autoplay, and expanded Discord features
- [2b-zipper](https://github.com/2b-zipper) — Original [TriCord](https://github.com/2b-zipper/TriCord) creator and lead developer
- [Str4ky](https://github.com/Str4ky) (French), [AverageJohtonian](https://github.com/AverageJohtonian) (Spanish), [RossoDev](https://github.com/RossoDev) (Italian), [MorrisTheGamer](https://github.com/MorrisTheGamer) (German), [ReisuErx](https://github.com/ReisuErx) (Polish), [wiretoscreen](https://github.com/wiretoscreen) (Brazilian Portuguese), [murloc-tinyfin](https://github.com/murloc-tinyfin) (Simplified Chinese)
- [Discord Userdoccers](https://github.com/discord-userdoccers/discord-userdoccers) — Discord API documentation
