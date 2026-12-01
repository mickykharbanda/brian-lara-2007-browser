# The recompiler checkout

This is the Brian Lara build tree. It used to live in `/private/tmp/cricket07-reference.bVbMd2`,
and on 18 November 2026 macOS's temp-file cleanup **deleted 15 source files out of it mid-session**
(`com.h`, `input.c`, `netplay.c`, `pshader.c`, `sched.c`, `settings.c`, `texconv.c`, `web.c`,
`widescreen.c`, `profile.h`, `render.h`, `window.c`, `watch.c`, `runtime/simd.h`), and damaged
`.git` so the tree was no longer a repository. The build failed on the first missing header.

They were recovered from `work/native-state/src/`, a snapshot of the modified tree. Only
`host/widescreen.c` differed from the upstream engine in `OYT/cricket07-public/engine`; everything
else was identical to upstream, so nothing was lost. `host/main_android.c` and
`host/window_android.c` are NOT here on purpose: they are Android-only, the web build globs
`host/*.c`, and they fail to compile without the NDK.

Do not move this back to /tmp.

## Building

`build_web.sh` does not quote the profile path, so a path with spaces breaks it. Build through the
space-free symlink instead:

    ln -sfn "/Users/micky/Desktop/Brian Lara 2007/browser-port/recompiler" ~/blara-recompiler
    cd ~/blara-recompiler
    source ~/emsdk/emsdk_env.sh
    PROFILE=profiles/brianlara.h EXTRA_CFLAGS=-DRC_BRIAN_LARA \
      EXTRA_LINK="-sINITIAL_MEMORY=33554432" OPT=-O1 ./build_web.sh

Then copy `build_web/www/recomp.{js,wasm}` into `work/runtime/build_web/www/`, which is what the
player and `tools/stage_brian_lara.py` read.
