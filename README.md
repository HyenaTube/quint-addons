# Quint addons

The store of **Quint**, which adds music sources to the music card of a jailbroken PS5. Quint reads `catalog.json` from here.

*This is a "vibecoded" project with Opus 5.6, so don't expect 0 glitches. However, in my testing I couldn't find any.*

| | Addon | What it does | File |
|:-:|---|---|---|
| <img src="icons/cast.png" width="48" alt=""> | **Cast** 1.10 | Use this PS5 as a speaker: AirPlay from an iPhone, iPad or Mac, or play from apps on Android and PC that can cast to DLNA. Opens the PS5 to your home network for that. | [cast.qnt](https://github.com/HyenaTube/quint-addons/releases/download/cast-1.10/cast.qnt) |
| <img src="icons/gta6.png" width="48" alt=""> | **GTA VI Radio** 1.4 | Quint as a station on the radio wheel of GTA VI, playing whatever your other addons play. While the game runs, music plays only there. For game version 01.002.001. Changes the running game, not its files. | [gta6.qnt](https://github.com/HyenaTube/quint-addons/releases/download/gta6-1.4/gta6.qnt) |
| <img src="icons/pip.png" width="48" alt=""> | **Picture-in-Picture** 1.0 | Cast video from your phone into a small window over the running game: DLNA and Google Cast, with subtitles. Opens the PS5 to your home network for that. | [pip.qnt](https://github.com/HyenaTube/quint-addons/releases/download/pip-1.0/pip.qnt) |
| <img src="icons/radio.png" width="48" alt=""> | **Radio** 1.1 | Thousands of radio stations from all over the world, by country and genre. No account. Find stations and keep favourites in its settings. | [radio.qnt](https://github.com/HyenaTube/quint-addons/releases/download/radio-1.1/radio.qnt) |
| <img src="icons/spotify.png" width="48" alt=""> | **Spotify** 1.2 | Your Spotify playlists, liked songs and queue, and the PS5 as a device in the Spotify app. Needs Premium. Open its settings to log in with a code. Not an official app. | [spotify.qnt](https://github.com/HyenaTube/quint-addons/releases/download/spotify-1.2/spotify.qnt) |
| <img src="icons/subsonic.png" width="48" alt=""> | **Network Music** 1.1 | Your own music from a Subsonic server such as Navidrome. Open its settings to log in. | [subsonic.qnt](https://github.com/HyenaTube/quint-addons/releases/download/subsonic-1.1/subsonic.qnt) |
| <img src="icons/ytmusic.png" width="48" alt=""> | **YT Music** 1.1 | YouTube Music: mixes right away, your liked music and playlists after logging in with a code in its settings. Not an official app: a second Google account is safer. | [ytmusic.qnt](https://github.com/HyenaTube/quint-addons/releases/download/ytmusic-1.1/ytmusic.qnt) |

## Install

You need Quint on the PS5. Open the Quint tile on the PS5, go to **Store** and press **Install**. Or put a `.qnt` file on a USB drive, not into a folder, plug it in and press **Look now** in the Store.

- Tested on one PS5 with firmware 13.60. Not everything has been tried with a real account or device yet: playing with Spotify Premium, AirPlay from an iPhone, Network Music on the console, and dragging the Picture-in-Picture window with a controller.
- The Spotify and YT Music addons are not official apps and may break the services' terms. An account could be blocked; a second one is safer.
- An addon is a program that can do everything on the console. Only install addons of people you trust.

## First steps

- **Spotify, YT Music:** open the addon in **My addons** and press **Log in with a code**. You enter the code on your phone or PC.
- **Radio, Network Music:** find stations, or enter your server, in the addon's settings.
- **Cast:** pick the PS5 in an app that casts to DLNA, or as an AirPlay speaker.
- **GTA VI Radio:** start the game, play music from another addon and pick **Quint** on the radio wheel.
- **Picture-in-Picture:** start a game, then cast a video from your phone. The window shows over a game or app, not on the home screen. DLNA is better than Google Cast if the app has both; YouTube, Chrome and protected (DRM) streams do not work. Move and resize the window in the addon's settings; dragging it there needs a Quint newer than 0.5.1.
- **Cast and Picture-in-Picture together** show as one PS5 in DLNA apps: music goes to the music card, video to the window. Each also works alone.

## Make your own

[docs/STORE.md](docs/STORE.md) explains `.qnt` files, settings and how to run your own store. [api/openapi.json](api/openapi.json) is the API, and `addons/common/addon.hpp` does most of the work in C++; `addons/subsonic` is the simplest example.

## Build

On Ubuntu, or Ubuntu in WSL, with clang 18, make, Python 3, the [PS5 payload SDK](https://github.com/ps5-payload-dev/sdk) v0.50 (`PS5_PAYLOAD_SDK` has to point to it) and Rust `nightly-2026-10-03` with `rust-src`:

```bash
make                                          # build/store/ID/ for every addon
node tools/qnt.mjs store build/store out      # the .qnt files and a catalogue; needs Node 24
make pip                                      # Picture-in-Picture, after its libraries: see addons/pip/build.sh
```

The source of each released file is this repository at the release's tag.

## License

[GPL-3.0-or-later](LICENSE). [NOTICE](NOTICE) lists what came from where, [addons/rust/CRATES.txt](addons/rust/CRATES.txt) the Rust packages. Not made by, or connected to, Sony, Spotify, Google, Apple or Rockstar Games.
