# Brian Lara International Cricket 2007 browser port

Source for the existing original-game browser port and its Android engine integration.

[Browser player](https://games.mickykharbanda.com/brian-lara/play/).

## Source layout

- `recompiler/`: the authored host, x86 runtime, translator, game profile and build scripts, preserving the upstream MIT license.
- `player/`: the current local player and audio-worklet source.
- `tools/`: public-site staging and full/light Android asset-manifest tools.
- Top-level Python helpers and `port.patch`: executable analysis and earlier bring-up work.
- `docs/BRINGUP-HISTORY.md`: historical experiments, including failures that predate the current deployment.

Original game files, extracted executable pages, VM-state images, generated game C, compiled engines, packaged games, private saves and signing material are excluded. They remain local inputs on the owner's external drive.

## Build

Use the workflow in `docs/BRINGUP-HISTORY.md` to prepare the matching local installation and regenerate `recompiler/out_all/`. Build the authored runtime with `recompiler/build_web.sh` and Emscripten, or `recompiler/build_android.sh` with the Android NDK. The existing build scripts require a checkout path without spaces; use a directory alias when needed. The prepared player and game fixture can then be staged with `tools/stage_brian_lara.py`.

The original reference is [Dhaiwat10/cricket07-browser](https://github.com/Dhaiwat10/cricket07-browser/tree/7faa180f9ea9f35e1cc7310973906a339310e7fa). `recompiler/WHERE-THIS-CAME-FROM.md` records recovery of the working source tree. Upstream notices apply to their implementation; original game materials retain their ownership.

This repository packaging does not establish new device or gameplay verification. Keep observed browser, Android and full-match results separate when recording future changes.
