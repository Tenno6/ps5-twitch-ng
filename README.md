# ps5-twitch

Stream a jailbroken PS5 straight to Twitch from the console, with no PSN
account link and no capture card. The payload captures the screen with
libSceAvcap2, encodes audio to AAC, and sends FLV over RTMPS to Twitch.
Tested on firmware 13.60 only.

## Layout

| Folder | What it is |
|---|---|
| `twitch-ng/` | The daemon: streaming plus a control page on port 8098 (go live, "Be right back", title/category, chat, mod tools) |
| `common/` | Shared code: capture, AAC, FLV, RTMP/RTMPS, TLS, Twitch API, vault, game and focus detection |
| `tools/` | Page embedder, dependency script, "Be right back" clip generator, PC-side tests |
| `assets/` | The "Be right back" clip |
| `third_party/cjson/` | Vendored cJSON; the faac AAC encoder comes from `tools/fetch-deps.sh` |

## Build

Needs [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) (default `~/ps5-payload-sdk`, or set `PS5_PAYLOAD_SDK`), meson, ninja, git and python3.

```sh
tools/fetch-deps.sh                     # once: clones and builds faac (add --host for the PC tests)
make -C twitch-ng BUILD=1               # -> twitch-ng/twitch-ng1.elf
make -C twitch-ng PREVIEW=0 BUILD=1     # -> twitch-ng/twitch-ng-nopreview1.elf (no Twitch preview card)
```

The preview card embeds Twitch's player, which only works when the control
page is opened through a domain name over HTTPS, not a bare IP. Use the
no-preview build if you open the page by IP.

Payload Manager keeps the first upload of a name, so give every new build a new `BUILD` number.

## Use

1. Load the `.elf` (ELF sender, Payload Manager, or an autoloader).
2. Open `http://<PS5 IP>:8098` from a phone or PC on the same network.
3. Setup tab: create a free Twitch app at dev.twitch.tv (the page explains
   how), paste its Client ID, log in with the code shown, and save your
   stream key. The key and login are stored encrypted on the console
   (`/data/twitch-ng/vault.bin`), tied to that console.
4. Stream tab: Go live.

The control page has no password. Keep port 8098 on your home network only;
never forward it to the internet.

See `CREDITS.md` for licenses.
