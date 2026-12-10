# Credits and licenses

twitch-ng's own code is licensed under the GNU General Public License v3.0 or
later (see `LICENSE`). It builds on the work below, whose licenses are kept
with it. For personal use none of these licenses ask anything of you; the notes
below say what applies if you **share** the source or the `.elf` files.

## Code included in this project

| Component | Used for | License | Where |
|---|---|---|---|
| [ps5-discord-ng](https://github.com/geodox/ps5-discord-ng) by geodox | Avcap2 capture (`common/stream_avcap.c`, copied and modified); game detection (`common/game_detect.c`, from `src/presence.c`); the approach and some declarations for loading the system TLS library (`common/tls.c`), the console-bound vault key (`common/vault.c`) and console notifications (`common/log.c`); each file says so at the top | MIT, Copyright (c) 2026 geodox | `common/LICENSE.ps5-discord-ng` |
| [cJSON](https://github.com/DaveGamble/cJSON) | JSON in the control daemon | MIT, Copyright (c) 2009-2017 Dave Gamble and cJSON contributors | `third_party/cjson/LICENSE` |
| [minih264](https://github.com/lieff/minih264) by lieff and contributors | H.264 encoder for custom scenes (`common/scene_enc.c`): turns a still picture into a looping clip | CC0-1.0 (public domain) | `third_party/minih264/LICENSE`; one change, noted in `third_party/minih264/SOURCE` |
| [faac](https://github.com/FreewareAdvancedAudio/faac) 3.0.1 (Freeware Advanced Audio Coder; FAAC developers, see its `AUTHORS`) | AAC-LC audio encoder (`libfaac` only), statically linked | LGPL-2.1-or-later | `common/LICENSE.faac` |
| [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) | Toolchain and runtime linked into every payload | GPLv3+ (files in `include/freebsd` are BSD) | in the SDK |

Root certificates in `common/ca_roots.h` (Amazon Root CA 1, Starfield Services
Root CA G2, GTS Root R1, GTS Root R4) are public CA certificates, copied from
the Ubuntu `ca-certificates` bundle. The "Be right back" clip (`assets/`) was rendered
with the DejaVu Sans font.

## If you publish this

- **Source only:** keep the license files above, and keep the credit comments
  at the top of `common/stream_avcap.c` and `common/game_detect.c`.
- **Binaries (`.elf`):** every payload links GPLv3 code from ps5-payload-sdk,
  so whoever receives a `.elf` may ask for the matching source under GPLv3:
  give them this repository at the same commit. faac is LGPL-2.1-or-later,
  which works with GPLv3. Because it is linked statically, send its license
  (`common/LICENSE.faac`) with the binary and point to its source (the
  pinned commit in `tools/fetch-deps.sh`); handing over this repository
  covers both. faac's README notes that using AAC may need
  patent licenses in some countries; that is on whoever distributes it.

## Not included, but learned from

- [shadPS4](https://github.com/shadps4-emu/shadPS4): camera API research only, nothing copied.
- [Stream8](https://github.com/lescanotomas/ps5-stream8),
  [ps5-web-stream](https://github.com/heydemoura/ps5-web-stream),
  [EVO-PLAYER-PS5](https://github.com/sainsaji/EVO-PLAYER-PS5):
  capture and codec research; nothing copied.
- [MediaMTX](https://github.com/bluenviron/mediamtx) and
  [FFmpeg](https://ffmpeg.org/): test server and relay during development, not
  part of the payload.
- Microphone research (nothing copied): [TokenStation5 PR #19](https://github.com/ThatRetiredDude/TokenStation5/pull/19)
  (DualSense mic through libSceAudioIn from a title on 13.60),
  [ps5upload `apps/play/docs/MIC.md`](https://github.com/phantomptr/ps5upload)
  and [PS5_PayloadSDK issue #2](https://github.com/renan-marcel/PS5_PayloadSDK/issues/2)
  (why a payload can't open the mic: no app identity), and shadPS4's
  `audioin` (call signatures and error codes). That led to using the PS5's own
  clip mix through libSceAvcap2 instead.
- [PlayBridge](https://github.com/ramalhoboss/PlayBridge) and
  [BVRE-PS5](https://github.com/Diner0l/BVRE-PS5): their notes on the
  libSceAvcap2 encoder parameter block (labels only; nothing copied).
- Twitch's developer documentation for the Device Code login and Helix API;
  YouTube's live-encoder and RTMPS guidance; Google's root certificate list.
