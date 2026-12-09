# Credits and licenses

This project streams a jailbroken PS5 to Twitch (see `twitch-ng/`). It builds on
the work below. For personal use none of these licenses ask anything of you;
the notes on each say what applies if you **share** the source or the `.elf`
files.

## Code included in this project

| Component | Used for | License | Where |
|---|---|---|---|
| [ps5-discord-ng](https://github.com/geodox/ps5-discord-ng) by geodox | Avcap2 capture (`common/stream_avcap.c`, copied and modified); game detection (`common/game_detect.c`, from `src/presence.c`); the approach for loading the system TLS library and its function IDs (`common/tls.c`) and the console-bound vault (`common/vault.c`) | MIT, Copyright (c) 2026 geodox | `common/LICENSE.ps5-discord-ng` |
| [cJSON](https://github.com/DaveGamble/cJSON) | JSON in the control daemon | MIT, Copyright (c) 2009-2017 Dave Gamble and cJSON contributors | `third_party/cjson/LICENSE` |
| [fdk-aac](https://github.com/mstorsjo/fdk-aac) (Fraunhofer FDK AAC) | AAC audio encoder, statically linked | Fraunhofer FDK AAC license (no patent license granted) | `third_party/fdk-aac/NOTICE` |
| [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) | Toolchain and runtime linked into every payload | GPLv3+ (files in `include/freebsd` are BSD) | in the SDK |

Root certificates in `common/ca_roots.h` (Amazon Root CA 1, Starfield Services
Root CA G2) are public CA certificates, copied from the Ubuntu
`ca-certificates` bundle. The "Be right back" clip (`assets/`) was rendered
with the DejaVu Sans font.

## If you publish this

- **Source only:** keep the license files above, and keep the credit comments
  at the top of `common/stream_avcap.c` and `common/game_detect.c`.
- **Binaries (`.elf`):** every payload links GPLv3 code from ps5-payload-sdk, so
  the matching source must be offered under GPLv3. The Fraunhofer FDK license
  is generally considered incompatible with the GPL, so before publishing
  binaries, replace fdk-aac with an LGPL encoder such as
  [faac](https://github.com/FreewareAdvancedAudio/faac) (the encoder sits behind
  `common/aac_enc.h`, so only `common/aac_enc.c` changes). If fdk-aac stays,
  binaries must ship with its full license text and its source, and
  Fraunhofer's name may not be used to promote the project.

## Not included, but learned from

- [shadPS4](https://github.com/shadps4-emu/shadPS4): camera API research only, nothing copied.
- [Stream8](https://github.com/lescanotomas/ps5-stream8),
  [ps5-web-stream](https://github.com/heydemoura/ps5-web-stream),
  [EVO-PLAYER-PS5](https://github.com/sainsaji/EVO-PLAYER-PS5):
  capture and codec research (camera notes in the plan doc).
- [MediaMTX](https://github.com/bluenviron/mediamtx) and
  [FFmpeg](https://ffmpeg.org/): test server and relay during development, not
  part of the payload.
- Twitch's developer documentation for the Device Code login and Helix API.
