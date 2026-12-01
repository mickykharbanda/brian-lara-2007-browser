# Brian Lara International Cricket 2007 browser port

The local WebAssembly build starts the original game code in Chrome. Chrome reaches the interactive main menu. Match gameplay is still pending. The port uses the [Cricket 07 browser reference](https://github.com/Dhaiwat10/cricket07-browser/tree/7faa180f9ea9f35e1cc7310973906a339310e7fa) for x86-to-C translation, the Windows API host, browser storage, and WebGPU infrastructure.

## Results

- The retail installer yielded 1,143 files. The demo yielded 206. The extracted retail tree uses the installer’s Data subdirectories and component overrides for shader, particle, and test files.
- The retail and demo executables are StarForce-wrapped. The supplied NoCD executable was separately packed. Its unpacker ran under a CPU emulator with synthetic Windows imports and yielded readable x86 code, including a startup trampoline that points to the recovered entry at 0x005accaa.
- The reconstructed analysis PE loads 245 import slots, including one repeated symbol. Ghidra exported 6,774 functions. The translator generated C for 14,644 entries, including inferred entries, and flagged 1,005 instructions across 183 generated functions. Some flagged instructions come from inferred entries in non-code data.
- Chrome imported the analysis executable into private browser storage, initialized WebGPU, and reached the recovered game entry. Increasing the guest heap reservation from 256 MiB to 512 MiB fixed its first startup allocation failure.
- Chrome reaches `CricketMain`, creates a Direct3D 9 device, initializes gamepad input, and reads game and shader assets. The headless build records one Present call with one draw. Correct Windows error handling for invalid handles moves startup past the previous indirect-jump failure. The Windows XP call at `0x020109d8` now routes to the host’s thread-local `GetLastError`. Chrome reopens `HSDExpFrontend.bin` and then reports an out-of-bounds access. The headless trace shows the preceding cleanup path returning with an incorrect stack pointer and altered callee-saved registers. The menu object table is subsequently null and its allocations run out of bounds. The menu and a match are still pending. Letting the recovered cleanup routine continue past the Windows mutex imports reproduced an invalid computed jump before it could restore the stack.
- The intro movie uses a DirectDraw multimedia COM class that the host lacks. The checksum-checked `brianlara.patches.json` skips the intro during bring-up. OpenAL reports no playback device while audio support is unfinished.
- `inspect_effects.py` inventories the 34 compiled D3DX9 effect files. The runtime can read effect metadata and parameters. Applying shader passes and translating the required shaders remain unfinished.
- `work/import-gaps.txt` lists remaining Windows imports. The Direct3D 9 and DirectInput 8 interfaces are partially implemented. The existing renderer and input backend are reusable where their interfaces fit.
- `blic_2007_disk_check.exe` contains a small utility shell and an unidentified 18,915,370-byte overlay. 7-Zip did not recognize it as an archive, and a scan found no structurally valid nested PE header.

## Front-end crash follow-up

- The byte-checked branch correction at `0x00423e00` restores the per-object cleanup loop and its normal return. The headless build now gets through both reads of the front-end data and into title and player asset loading.
- `extract_loading_textures.py` extracts 601 loading textures, two 60 Hz front-end animation files and 66 shared player textures. Pass each original BAG followed by the `work/retail-game/Data` and `work/boot-fixture/Data` destinations.
- The runtime falls back to shared player assets when a team-specific read has no matching file and generates mipmaps for uncompressed 32-bit textures. The optional title video is skipped while movie playback support is pending.
- The next headless failure occurs during effect loading at guest target `0x384fd1c1`. See `work/boot-node-mipmaps.log`. The expanded browser fixture can exceed the local Chrome storage quota. The browser diagnostics that raise the quota apply only to a disposable test profile.

## Effect and menu loader follow-up

- The effect list insertion replacement allows the game to finish creating player mesh buffers. Mesh optimization currently preserves input order. Shader passes remain incomplete.
- The Windows host now signals explicit thread exits and handles overlapped reads synchronously at the requested offset, publishing their completion status and byte count.
- In the headless ABI test, preserving the menu callback's stack and callee-saved registers removed the out-of-bounds archive registration crash. The next failure is a null indirect call at return site `0x00549fd0` after opening the loading archive. See `work/boot-node-overlapped-probe.log`.
- The Chrome mesh test reached the loader-thread exit and showed a black canvas. It did not reach the menu or a playable match.

## Menu render follow-up

- The two menu startup calls now preserve x86 callee-saved registers. The rebuilt headless run gets past the null archive call and continues to poll input.
- The window host queues the initial application activation when the game thread first queries focus. The effect host now handles device loss and reset callbacks for its CPU-side effect state.
- The Chrome diagnostic build presents roughly 60 frames per second after initialization with automatic local asset loading. Its captured canvas remains black. Shader and final target compositing still need verification. The diagnostic Chrome profile raised its local storage quota for the full startup fixture. No full match has been played.

- The Direct3D 9 menu shader now decodes its declaration instructions and reads position, color, and texture coordinates from the active vertex format. The Chrome frame-400 trace records all 12 draws without the earlier unsupported opcode. Chrome's regular canvas is still black. The opt-in `?inspect-offscreen` diagnostic shows a dark partial composite. The normal and diagnostic runs are saved in `work/boot-browser-d3d9-dcl-normal.log` and `work/boot-browser-d3d9-dcl.log`.

- The title shader's pretransformed vertices now use pixel coordinates. WebGPU scales the final offscreen composition onto the normal canvas. Chrome displays the title art and “Press Enter To Begin” automatically. The screenshot is `work/render-title.png`.
- The recompiler now enters each recovered function at its declared entry address, including functions with shared blocks at lower addresses. This fixes the controller setup routine entering its cleanup code before binding controls.

- The browser fixture includes the retail HSD menu archives. The title-to-menu transition now reaches the profile dialog and the main menu after selecting Continue. The Windows host supplies the free-space query used when finding profiles. The recompiler registers the recovered profile dialog callback. See `work/render-profile-cont-input-2.png` and `work/boot-browser-profile-cont.log`.

- Chrome reached the England versus West Indies match setup, including keyboard-side assignment, squad selection, and the Sir Vivian Richards stadium settings. The local fixture adds the selected stadium, pitch, and commentary archives. The pitch-path compatibility fallback currently selects the Hard archive for this test route. Chrome opens both archives before a packed initialization routine called by the match-scene constructor aborts. See `work/boot-browser-match-pitch.log` and the named stack in `work/boot-node-match-pitch.log`.

- Match-scene construction enters the recovered binary's packed dispatcher from the base constructor at `0x004454e0`. The dispatcher reads slot 16, computes target `0x384fd1c1`, and traps because that target is outside the recovered executable. A headless diagnostic that bypassed the constructor immediately hit the same dispatch failure in the scene-object registration helper at `0x00446ce0`. The bypass was reverted. See `work/boot-node-match-ctor-probe-long.log`.

- A fresh Google Chrome run reached the start of a six-over England versus West Indies Custom ODI and stopped before the first ball. The headless replay in `work/replay-match-loading.sh` reached the same dispatch trap. Returning pending status for overlapped reads with completed data left the failure unchanged, so that experiment was reverted. See `work/match-loop-baseline.log` and `work/match-loop-async-probe.log`.

- A match-entry memory capture showed that writes had overwritten part of the packed dispatcher page at `0x00cc6000`, including its stack reservation. Restoring the page from the loaded executable just before match-scene construction gets past the invalid dispatch. Restoring the stack-size word alone did not suffice. See `work/match-x86-wasm-edges.log` and `work/match-x86-restored-edges.log`.

- The packed constructor also returned with the stack eight bytes below the expected address and altered callee-saved registers. Enforcing the caller ABI at the constructor and scene registration calls preserves the `Stadium.pcm` and `Pitch.pcm` arguments and the scene object pointers. The later match path calls `D3DXLoadSurfaceFromSurface`. The host now handles full-surface copies at matching dimensions, including format conversion to 32-bit RGB formats using the existing texture decoder.

- The updated local Chrome build gets past those failures. The next failure occurs in the match material assignment path. A headless diagnostic recorded an out-of-range replacement material pointer in `f_00508eb0`. See `work/boot-browser-match-surface-copy.log` and `work/match-loop-material-probe.log`.

## Local files

- `work/ICC2007-analysis.exe` is a reconstructed PE for the recompiler. It uses inferred section bounds and entry point. It has not been validated as a standalone Windows executable.
- `work/functions.json` is the Ghidra export. Ghidra completed despite a missing macOS decompiler helper.
- `work/retail-game/` contains local extracted game files and the analysis PE.
- `work/boot-fixture/` contains the analysis PE and a subset of game data for browser startup tests.
- `work/boot-browser-final-frontend.log` records Chrome startup after the Windows import fix. `work/boot-node-final-frontend.log` records headless startup with the full extracted folder. `work/boot-node-arena-trace.log` records diagnostic register values from the preceding build. The latest startup checks are `work/boot-browser-bounded-shaders.log` and `work/boot-node-bounded-shaders.log`. The Chrome check exits with an error when the game crashes.

## Local Wine reference

The isolated profile under `work/wine-reference/` uses the Wine 10 engine already bundled with Ashes 2009 on this Mac. The retail executable starts `PROTECT.exe` and did not reach the game in this profile. The supplied alternate `ICC2007.exe` gets past Hardware Setup with the staged display settings in `hardware-defaults.reg`.

Wine's built-in D3DX rejected a startup texture. Using Microsoft's 32-bit `d3dx9_27.dll` from the game's bundled DirectX cabinet moved the same launch past texture loading and shader initialization. Wine's debugger listed a visible `Brian Lara Int` Direct3D window, and process sampling confirmed activity on the rendering thread. A match was not played in this profile. The browser still has the separate match-scene dispatcher failure described above.

To repeat the Wine launch with the existing staging files, run this from `browser-port`:

```sh
reference="$PWD/work/wine-reference"
wrapper="$HOME/Applications/Ashes 2009.app/Contents"
engine="$wrapper/SharedSupport/wine"
export WINEPREFIX="$reference/prefix"
export DYLD_FALLBACK_LIBRARY_PATH="$wrapper/Frameworks"
export PATH="$engine/bin:$PATH"
export WINEDLLOVERRIDES='d3dx9_27=n,b'
cd "$reference/game"
"$engine/bin/wine64" 'G:\ICC2007.exe'
```

See `work/wine-reference/launch-defaults.log` for the built-in D3DX failure and `work/wine-reference/launch-native-d3dx.log` for the working override.

A read-only snapshot of the running Wine process confirmed that the match dispatcher table at `0x011b0270` matches the browser image, including slot 16. The native process relocates dispatcher code and rewrites some loaded thunks to generated code. For example, the native jump at `0x01ec04d3` leads to a generated stub at `0x01ea0248`, which resumes the game at `0x00429540`. The match thunk at `0x01ec044a` was still unchanged in the snapshot. The snapshot did not capture a native match transition, so it cannot establish which code that thunk generates during a match.

A headless probe that exposed the Wine CPU feature flags instead hit an unsupported `xorpd` instruction during startup. The probe was reverted and the served browser build was preserved. See `work/match-loop-wine-cpuid-probe.log`.

Wine loads the supplied `blc2k7.dll` during startup. The local Unicorn probe in `work/recover-wine-companion.py` reproduced its initialization using exports from the installed Wine profile. It rewrote 2,380 image pages and allocated a second dispatcher image. The match thunk and failing table entry remained identical. An isolated constructor run with those images and synthetic Windows calls did not return within the instruction limit.

The browser's match constructor starts with the same exception handler address as the Wine game thread. The replay also showed two earlier waits using a Windows mutex handle from the recovered image. Temporarily mapping that value to a real guest mutex made both waits succeed, and the match still stopped at `0x384fd1c1`. The experimental changes were reverted. See `work/match-loop-sync-probe.log` and `work/match-loop-mutex-probe.log`.

## Rebuild

1. Create a Python environment with `pefile`, `capstone`, and `unicorn`. Run `unpack_probe.py /absolute/path/to/ICC2007.exe` with the supplied NoCD copy. The script checks its SHA-256.
2. Run `rebuild_analysis_pe.py` in the same Python environment.
3. Clone the reference at the commit linked above, at a path without spaces. Run `git apply /absolute/path/to/browser-port/port.patch` and copy `brianlara.h` into `profiles/`.
4. Copy the existing Ghidra export to `work/functions.json` in the checkout or regenerate it with the upstream `ghidra/export.sh`.
5. Run `python3 recover_dispatch.py work/unpacked-mapped.bin work/functions.json work/functions-dispatch.json` in this workspace. The saved `work/functions-branches.json` also adds cross-function branch targets collected from the translator output. In the reference checkout, run `python3 translator/x86toc.py /absolute/path/to/ICC2007-analysis.exe /absolute/path/to/functions-branches.json out_all --all --per-file 300 --patches /absolute/path/to/brianlara.patches.json`.
6. With Emscripten active, run `PROFILE=profiles/brianlara.h EXTRA_CFLAGS=-DRC_BRIAN_LARA OPT=-O1 ./build_web.sh`.
7. Run `python3 web/serve.py --port 8017` and open `http://localhost:8017/?exe=ICC2007-analysis.exe&autoplay&4x3&log`. The local server lists and serves `work/boot-fixture/` automatically. The launcher loads the files into Chrome without a folder picker.

The compiled local test is preserved under `work/runtime/`. To serve it, run `python3 work/runtime/web/serve.py --port 8018` from this directory and use the URL from step 7 with port 8018. No files were deployed. `work/boot-browser.cjs` checks automatic startup with desktop and phone-sized Chrome windows and leaves gameplay unverified. Run it with `node work/boot-browser.cjs` and Playwright installed, or set `BRIAN_PLAYWRIGHT` to its module path. Keep the extracted game files, generated C, and derived WebAssembly local.
