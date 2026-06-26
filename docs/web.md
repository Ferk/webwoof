# WebAssembly build

Woof can be built as an Emscripten web app with the `woof` target.

```sh
embuilder build sdl3
emcmake cmake -S . -B build-web \
  -DWITH_SNDFILE=OFF \
  -DWITH_FLUIDSYNTH=OFF \
  -DWITH_XMP=OFF \
  -DWITH_DISCORD_RPC=OFF \
  -DWOOF_WEB_PRELOAD_FILES="/path/to/doom1.wad@/doom1.wad"
cmake --build build-web --target woof
```

The output is written to `build-web/src/`:

```text
woof.html
woof.js
woof.wasm
woof.data
```

Serve that directory over HTTP, then open `woof.html`:

```sh
python3 -m http.server 8000 --directory build-web/src
```

`woof.pk3` is preloaded automatically. IWADs are not bundled. When the page
does not find a preloaded WAD, it opens a client-side dialog where the user can
upload a local WAD or fetch one by URL. No server-side code is needed.

The WAD URL can also be provided in the page address. Same-origin relative URLs
are supported and are the easiest option when serving WADs next to `woof.html`:

```text
http://127.0.0.1:8000/woof.html?wad=freedoom2.wad
```

Absolute URLs work too:

```text
http://127.0.0.1:8000/woof.html?wad=https%3A%2F%2Fexample.com%2Fdoom1.wad
```

`iwad` is accepted as an alias for `wad`. Additional Woof arguments can be
passed with `args`:

```text
http://127.0.0.1:8000/woof.html?wad=doom1.wad&args=-warp%201%201
```

Remote URLs must be same-origin or allow browser CORS requests.

For fully bundled static builds, pass one or more files through
`WOOF_WEB_PRELOAD_FILES`. The value is a CMake semicolon-separated list of
Emscripten `--preload-file` arguments, so multiple files look like this:

```sh
-DWOOF_WEB_PRELOAD_FILES="/path/to/doom1.wad@/doom1.wad;/path/to/mod.wad@/mod.wad"
```

Current limitations:

- Audio is disabled for the Emscripten target. Woof's native audio code depends
  on OpenAL-soft extensions that are not available in Emscripten's browser
  OpenAL shim.
- The emsdk SDL3 port used here is 3.2.4 and lacks newer indexed texture palette
  APIs. The web build includes narrow compatibility shims so it compiles; a
  dedicated RGBA upload path would be the right follow-up for production use.
- The setup tool, native installers, desktop metadata, and manpage packaging are
  skipped for Emscripten.
