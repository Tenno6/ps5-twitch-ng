# twitch-ng for PS5

Stream your jailbroken PS5 straight to Twitch, YouTube, or both at once, with
no PSN account link, no capture card and no PC in the middle. A payload runs on
the console, captures the screen and game audio, and sends them over an
encrypted connection. You control it from your phone's browser.

> Not affiliated with Sony Interactive Entertainment or Twitch. "PlayStation"
> and "PS5" are trademarks of Sony; "Twitch" is a trademark of Twitch
> Interactive; "YouTube" is a trademark of Google. Use at your own risk, and
> follow each platform's Terms of Service and Community Guidelines.

## Features

- **1080p at 59.94 fps**, H.264 video at up to 6 Mbps plus AAC stereo audio
  at 160 kbps, sent over RTMPS (encrypted) or plain RTMP.
- **Twitch, YouTube, or both at once**: the PS5 encodes once and sends the
  same stream to each. Each destination has its own connection and reconnects
  on its own, so a problem on one never interrupts the other.
- **Control page on your phone**: Go live, stop, and watch health stats
  (fps, bitrate, dropped frames, viewers).
- **Mic commentary with game ducking**: include your mic (a headset on the
  controller, the controller's own mic, or a USB headset or mic). The game
  plays at full volume and dips only while you talk; mic volume, how far the
  game dips, and a mute button are on the control page.
- **Scenes**: full-screen pictures viewers see instead of the game, like
  OBS scenes. Make your own on your phone (*Starting soon*, *Be right back*,
  an ending screen, anything) from templates, colors, gradients, your own photo
  and text, and switch to them with one tap. Choose what viewers hear on each
  (nothing, only your mic, or the game). Scenes can also show automatically when
  you leave the game (Home screen, other apps), when a game blocks capture,
  when the stream starts, and for a few seconds before it ends, so viewers
  never see your menus.
- **Title and category** (Twitch): set them from the page, or let the category
  follow the game you're playing.
- **Chat and moderation** (Twitch): read and send chat; delete messages, time
  out, ban and unban; chat settings, stream markers, raids and shoutouts. For
  YouTube, use YouTube Studio for the title and chat.
- **Your secrets stay on the console**: the stream keys and Twitch login are
  stored encrypted and tied to your PS5, so a copied file is useless elsewhere.
- **Works with Y2JB setups**: if your console's DNS blocks YouTube (as Y2JB
  needs), the stream server alone can be looked up through another DNS
  server, while the YouTube app stays blocked.
- **Recovers on its own**: reconnects if the network drops, and the control
  page comes back after rest mode.

## Requirements

- A jailbroken PS5 that can load ELF payloads (for example with an ELF loader,
  Payload Manager, or an autoloader). Tested on firmware **13.60**; other
  versions may work but are untested.
- For Twitch: an account with **two-factor authentication** turned on (Twitch
  requires it to create the app in step 1 below).
- For YouTube: a channel with live streaming enabled. The first time, YouTube
  asks you to verify the channel, and it can take up to 24 hours to turn on.
- A phone or PC on the same home network as the PS5.
- Enough upload speed: about 7 Mbps for the default 6 Mbps quality, or about
  4 Mbps for the lowest (3 Mbps) setting. Streaming to both Twitch and YouTube
  sends the stream twice, so double it.

## Install

1. Download `twitch-ng.elf` from the
   [Releases](../../releases) page, or build it yourself (see
   [Building from source](#building-from-source)). Use
   `twitch-ng-nopreview.elf` if you'll open the control page by IP address,
   which is the usual case (see [Preview](#preview)).
2. Send it to the PS5 with your payload loader. It keeps running in the
   background until you power off or reboot the console.
3. To start it automatically after each jailbreak, add it to your
   autoloader's list.

**Updating to a new version:** reboot the PS5 (a full restart, not rest
mode), jailbreak as usual, and load the new `.elf` instead of the old one, or
replace the file your autoloader starts. Don't load a new version on top of a
running one after the console has been in rest mode: in testing, swapping
payloads after a rest-mode wake once shut the console off.

When it starts, the PS5 shows a "Twitch control page" notification. Open
`http://<your PS5's IP address>:8098` on your phone. Find the IP in
**Settings → Network → Connection Status → View Connection Status**.

## First-time setup

Open the control page and go to the **Setup** tab. Under **Where to stream**,
turn on Twitch, YouTube, or both, then set up each one you use.

### Twitch

1. **Create a Twitch app** (one time, free). Open
   [dev.twitch.tv/console/apps/create](https://dev.twitch.tv/console/apps/create)
   and fill in:
   - **Name:** anything unique, e.g. `yourname-ps5-stream`
   - **OAuth Redirect URL:** `http://localhost`
   - **Category:** Broadcaster Suite
   - **Client Type:** Public

   Click **Create**, open the app, and copy its **Client ID**.
2. **Paste the Client ID** into the Setup tab and save.
3. **Log in**: tap **Log in with Twitch**. The page shows a code; open
   [twitch.tv/activate](https://www.twitch.tv/activate), enter the code, and
   approve.
4. **Save your stream key**: copy it from
   **twitch.tv → Creator Dashboard → Settings → Stream** and paste it into
   the Setup tab. It's stored encrypted on the PS5 and never shown again.

Twitch asks you to approve these permissions, each used by one part of the
page: `channel:manage:broadcast` (title, category, markers),
`user:write:chat` (sending chat), `moderator:manage:chat_messages`,
`moderator:manage:banned_users`, `moderator:manage:chat_settings`
(moderation), `channel:manage:raids`, `moderator:manage:shoutouts` and
`moderator:read:chatters` (raids, shoutouts, chatter list).

To try it without going public, turn on **Test mode** in the Setup tab first.
Twitch then treats the stream as a bandwidth test that viewers can't see.
(Test mode only applies to Twitch.)

### YouTube

1. In [YouTube Studio](https://studio.youtube.com), choose
   **Create → Go live → Stream**.
2. Copy the **Stream key** and paste it into the YouTube card on the Setup
   tab. It's stored encrypted on the PS5.
3. With YouTube's default settings (Auto-start on), the stream goes live as
   soon as the video arrives. Set the title, privacy (public, unlisted,
   private) and chat in YouTube Studio or the YouTube Studio app.

To test without going public, set the stream to **Private** or **Unlisted** in
YouTube Studio first.

### Microphone

1. On the PS5, press the **Create** button, open the options (the sliders
   icon), and under **Video Clips** turn on **Include Your Mic's Audio**.
   The stream uses the same audio feed the PS5 records its clips with, so
   this setting is what puts your mic into it.
2. Pick the mic in **Settings → Sound → Microphone → Input Device**.
3. On the control page's Setup tab, turn on **Include my mic in the stream**.
   It switches live, even mid-stream. The Stream tab then has a **Mute mic**
   button and a level meter that lights up while you talk.
4. Set **Lower the game while I talk** (default -12 dB, or off) and **Mic
   volume** (default +8 dB) on the Setup tab. **Fine-tune ducking** there
   adjusts how loud you must talk to trigger it (the white mark on the Stream
   tab's mic meter shows that level), how fast the game dips, how long it
   holds through pauses, and how fast it comes back, with a reset button.
   Changes apply live.

Tested with a USB headset (a wireless headset's USB dongle). A headset on the
controller and the controller's own mic go through the same PS5 mix, so they
should behave the same. The PS5 setting in step 1 also puts your mic into the
PS5's own saved clips; turn it off again if you don't want that.

How it works: a payload can't open the mic directly (the PS5 only allows that
for apps), so this reads two of the PS5's capture feeds at once: the clip mix
(game plus mic) and the game alone. Lined up to the sample, subtracting one
from the other leaves just your voice, so the stream gets the game at full
volume, ducked while you talk, plus your voice at the level you set. If the
feeds ever stop lining up, it falls back to the PS5's own mix (game a bit
quieter, no ducking) rather than letting the game play twice.

### Streaming to both

Turn on both under **Where to stream**, and **Go live** sends to each. The
Health card shows every destination's state, bitrate and reconnects. Twitch's
[simulcasting guidelines](https://help.twitch.tv/s/article/simulcasting-guidelines)
allow this (unless you've signed an exclusivity agreement), as long as Twitch's
quality is as good as elsewhere (it's the same stream here) and you don't use
Twitch to send viewers to the other stream: no links, titles, chat commands or
panels promoting it.

## Using it

| Tab | What you can do |
|---|---|
| **Stream** | Go live and stop; switch between the game and your scenes; mic mute; health stats; what's playing |
| **Channel** | Stream title, category search, auto-category on/off, stream markers |
| **Chat** | Live chat with badges. Tap a message to delete it, time the user out, or ban them |
| **Mod** | Chat modes (slow, followers-only, subscribers-only, emote-only, unique messages), clear chat, raids, shoutouts, unban, who's in chat |
| **Setup** | Where to stream (Twitch, YouTube or both), stream keys, Twitch login, mic, scenes and when they show, video bitrate, servers, test mode |

Settings save as soon as you change them and are kept across restarts.

### Scenes

Make scenes in **Setup → Scenes → New scene**:

1. Start from a template (*Starting soon*, *Be right back*, *Ending*,
   *Technical difficulties*, or blank) and give it a name.
2. Pick a background: a color, a gradient, or a photo from your phone
   (cropped to 16:9; you can darken it so text stands out).
3. Edit the text: type it, drag it around on the picture, and change its
   size, color, font, bold and shadow. Add as many lines as you like.
4. Choose what viewers hear while it's up: **nothing**, **only your mic**
   (the game is removed; needs the mic on), or **the game** (and your mic).
5. Save. The page draws the picture and uploads it, and the PS5 turns it
   into video once, which takes about a second.

You can have up to 8 scenes, plus the built-in *Be right back*. On the
**Stream** tab, tap a scene to show it and **Game** to go back. Under
**When to show them** you choose which scene shows:

- when you leave the game (Home screen, other apps), or nothing, so viewers see the Home screen;
- when a game blocks capture;
- when the stream starts, either until you tap Game or for a set time;
- when you stop the stream, for a few seconds before it ends. Tap **Stop now** to end it at once.

Scenes are always full screen: the PS5 hands over the game as finished video,
so text or pictures can't be drawn on top of gameplay. A scene uses very little
bandwidth, about 0.1–1.5 Mbps depending on how detailed the picture is.

### Quality

Choose the video bitrate in the Setup tab: **6 Mbps** (best, default),
**4.5 Mbps**, or **3 Mbps** for a weak upload. Resolution is always
1920×1080 at 59.94 fps.

### Preview

The standard build has a **Preview** card on the Stream tab that shows Twitch's
own player, so you can see what viewers see. Twitch only allows its player on
a page opened through a domain name over HTTPS, not a bare IP address. If you
open the control page as `http://192.168.x.x:8098`, the preview shows an error,
so use the **no-preview** build. If you put the page behind your own HTTPS
reverse proxy on your home network, the standard build's preview works.

## Security

- **The control page has no password.** Anyone on your network can open it.
  Keep port 8098 on your home network only: never forward it on your router
  or expose it to the internet.
- The stream keys and Twitch tokens are encrypted on the console
  (`/data/twitch-ng/vault.bin` and `youtube.bin`) with a key derived from
  that console's ID.
- Twitch login uses Twitch's device-code flow with a public client, so there's
  no client secret to protect.
- Encrypted connections are verified against the certificate authorities
  Twitch and YouTube use, and against the server's hostname.

## Troubleshooting

**The control page doesn't open.** Check that your phone is on the same
network as the PS5, and that you used port 8098. If the PS5 was in rest mode,
give it a few seconds after waking. If it still doesn't open, send the payload
again.

**"Be right back" stays on while I'm in the game.** Some games block screen
capture (the same scenes where the PS5's own Share button blocks recording).
The stream shows "Be right back" until capture is allowed again.

**Sending a new build runs the old one.** Some loaders (Payload Manager) keep
the first upload of a file name. Give each new build a different file name.

**The category doesn't change with my game.** The daemon reads the game's name
from the console and searches Twitch's categories for it. The Channel tab
shows what happened (for example "no Twitch category found"). If there's no
match, set the category by hand there.

**YouTube: "points to 127.0.0.1 (or 0.0.0.0) on this PS5's DNS".** Your
console's DNS blocks YouTube, which is common with Y2JB (it needs the YouTube
app kept offline), whether the block is set on the console, in a DNS payload
such as nanoDNS, or on your network. That also blocks the YouTube stream
server. On the Setup tab, under **DNS server for streaming**, enter a DNS
server that doesn't block YouTube, such as `1.1.1.1`, `8.8.8.8` or your
router's address. Only the stream server's address is looked up there; the
console's own DNS, and so the YouTube app, stays blocked.

**My voice isn't in the stream.** Check the PS5 setting in
[Microphone](#microphone) step 1 (**Include Your Mic's Audio**), the input
device in **Settings → Sound → Microphone**, and that the mic isn't muted on
the controller or headset. On the Stream tab, the mic meter should move while
you talk.

**The mic meter says "mic (no ducking)".** The game feed couldn't be opened
next to the mic mix, so the stream sends the PS5's own mix (your voice is in
it, the game is a bit quieter and doesn't dip). It tries again every 30 s.

**The mic meter says "not lining up: plain mix".** The two feeds stopped
matching, so, rather than playing the game twice, the stream sends the PS5's
own mix until they match again. If it stays that way, stop and start the
stream.

**The game dips when I'm not talking** (fans, TV sound, keyboard). Under
**Fine-tune ducking**, move **Sensitivity** right until the white mark on the
mic meter sits just above where the meter rests while you're quiet.

**YouTube says "server refused to publish".** The YouTube stream key is wrong
or was reset in YouTube Studio, or live streaming isn't enabled on the channel
yet (it can take up to 24 hours the first time). Paste the current key again.

**The stream stutters or drops frames.** Lower the bitrate in the Setup tab,
or use a wired connection. When streaming to both, your upload has to carry
the stream twice; the Health card shows each destination's upload rate and
dropped frames, so you can see which one is struggling.

**Logs.** The daemon writes `/data/twitch-ng/daemon.log` on the PS5 (it keeps
adding to it and starts a new file past 512 KB, keeping the previous one as
`daemon.log.1`), plus `boot.log`, one line per startup step, which shows how
far it got if a start ever fails. Read them over your FTP server.

## Building from source

You need Linux (or WSL) with
[ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) installed (default
`~/ps5-payload-sdk`, or set `PS5_PAYLOAD_SDK`), plus `meson`, `ninja`, `git`
and `python3`.

```sh
git clone <this repository> ps5-twitch && cd ps5-twitch
tools/fetch-deps.sh                     # once: downloads and builds faac
make -C twitch-ng BUILD=1               # -> twitch-ng/twitch-ng1.elf
make -C twitch-ng PREVIEW=0 BUILD=1     # -> twitch-ng/twitch-ng-nopreview1.elf
```

`BUILD` is added to the file name, so each build can get a new name for
loaders that keep the first upload. `tools/fetch-deps.sh --host` also builds
faac for your PC, which the tests in `tools/host_*.c` use.

### Project layout

| Path | What it is |
|---|---|
| `twitch-ng/` | The daemon (`main.c`) and the control page (`web/index.html`, embedded at build time) |
| `common/` | Capture, AAC encoding, FLV muxing, RTMP/RTMPS (one connection per destination), TLS, Twitch API, encrypted vault, game and focus detection, HTTP server, mic separation and ducking (`mic_mix.c`), DNS fallback (`net_resolve.c`), scene clip encoder (`scene_enc.c`) |
| `twitch-ng/scenes.c` | Custom scenes: storage, upload, rules (files in `/data/twitch-ng/scenes/`) |
| `assets/` | The built-in "Be right back" clip |
| `tools/` | Dependency script, page embedder, clip generator, PC-side tests: `host_rtmp_test.c` (one or two destinations, game/scene switching), `scene_clip.c` (picture to scene clip), `host_daemon/run.sh` (the daemon and control page on a PC with the PS5 parts simulated), `host_streamer/` (the streamer with a simulated capture) |
| `third_party/cjson/` | cJSON (vendored); faac is fetched by `tools/fetch-deps.sh` |
| `third_party/minih264/` | minih264 H.264 encoder for scenes (vendored, CC0; see its `SOURCE`) |

## License

twitch-ng is free software under the **GNU General Public License v3.0 or
later** (see [`LICENSE`](LICENSE)). It includes or builds on:

- [ps5-discord-ng](https://github.com/geodox/ps5-discord-ng) by geodox (MIT):
  screen capture and game detection
- [faac](https://github.com/FreewareAdvancedAudio/faac) (LGPL-2.1-or-later):
  AAC encoder
- [cJSON](https://github.com/DaveGamble/cJSON) (MIT)
- [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) (GPLv3+):
  toolchain and runtime

See [`CREDITS.md`](CREDITS.md) for the details and what to include if you
share builds. AAC and H.264 are patented formats; whether you need a patent
license depends on where you live and what you do with it.
