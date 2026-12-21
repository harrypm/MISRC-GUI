# MISRC GUI in a browser tab (simulator only)

A WebAssembly build of `misrc_gui` with no hardware: Test Gen (the simulated
device: colour bars as CVBS on CH1, tape FM RF on CH2) and Player mode. The
GUI, panels and decoders are the desktop code, built with Emscripten.

Status: proof of concept. See "Open items" below.

## Build (Windows, macOS, Linux)

Needs emsdk (https://emscripten.org/docs/getting_started/downloads.html),
CMake, Ninja, Meson, pkg-config, Python 3, curl and tar. On Windows use an
MSYS2 or WSL shell; on macOS Homebrew provides the tools.

```sh
source <emsdk>/emsdk_env.sh      # Windows cmd: <emsdk>\emsdk_env.bat
web/build-deps-web.sh            # once: deps into .deps/install-web
web/build-web.sh                 # misrc_gui.js + .wasm into build-web/site
python3 web/serve.py             # http://127.0.0.1:8080/
```

`web/serve.py` sends the COOP/COEP headers threads need. Any other static
server works too: `web/coi-serviceworker.js` adds the headers by itself after
one reload (this is how it runs on GitHub Pages, which cannot set headers).

Command-line options go in the URL: `index.html?args=<options>`, for example
`?args=--select-device%20Simulated%20--auto-capture%20--panel-view%20b:video`.
Without `args` the page starts Test Gen capturing.

Player mode: the "Open FLAC..." button (bottom left), or drag a FLAC onto a
channel row. `index.html?file=<url>` fetches a file from the same site (a
small bundled sample) and opens it as `misrc_gui <file>` does. Files are
read into the tab's memory and never leave the computer.

## What differs from the desktop build

- No USB or capture devices: hsdaoh is a zero-device stub
  (`web/hsdaoh_stub`), libusb (FX3, DdD), RTL-SDR, CXADC, Magewell and the
  ALSA/V4L2/MediaFoundation/AVFoundation paths are not built.
- No CLI tools, no tests, no headless capture mode.
- No network modes in practice: a page cannot open raw TCP/UDP sockets.
  The network code is compiled but has nothing to connect to; the H.264
  Monitor video decoder (OpenH264) and FFmpeg are left out.
- No pop-out windows (one canvas): panels use the in-app full screen.
- Ring buffers: wasm has no mmap aliasing, so the second half of each ring is
  a copy kept equal on every write (`common/ringbuffer.c`), and the rings are
  small (64 MB RF, `common/buffer_manager.c`) because wasm32 memory is 4 GB at
  most and each ring is held twice.
- soxr 0.1.3 is patched (`web/patches/soxr-wasm-fnptr.py`): wasm traps on an
  indirect call whose function type differs from the call's.
- The desktop `while (!WindowShouldClose())` loop is kept: ASYNCIFY lets
  raylib's web `WindowShouldClose()` yield to the browser every frame.
- Threads are Web Workers (needs a cross-origin isolated page, see above).
- Settings live in the page's memory file system and are lost on reload.

## Open items

- Player mode reads the whole file into memory (Emscripten's GLFW drop path
  and `?file=` both use the in-memory file system), so a capture has to fit
  in the 4 GB wasm32 memory with everything else; keep it to a few hundred
  MB. Large captures need on-demand reads (WasmFS + OPFS, or a worker-side
  reader). The GUI's own Browse button (zenity / kdialog on Linux) does not
  work in the page yet; the "Open FLAC..." button stands in for it.
- Settings persistence (IDBFS), audio output check, keyboard focus on mobile,
  touch input, Safari and Firefox checks.
- Size: about 4.5 MB of wasm (1.8 MB gzipped) plus 0.5 MB of JS.
