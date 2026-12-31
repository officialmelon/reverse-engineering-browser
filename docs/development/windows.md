# Reverse Engineering Browser on Windows x64

An experimental port. Use it only on pages you own or may test (`SAFETY.md`).

## Get it

Download `reverse-engineering-browser-windows-x64-complete` from the newest run
of the **Windows x64 complete package** workflow and unpack it, and the ZIP in
it, to a folder of its own. `Start.cmd` is at the top.

That workflow joins the newest results of two others, **Windows x64** (the
programs) and **Windows x64 Brave** (the browser, which takes hours), and then
uses the package in real capture sessions. Look at its result: the package is
there even when a check failed.

## Use it

- `Start.cmd` starts a capture session: the capture browser and Origin Trace.
  Close the capture browser to end it.
- `Start.cmd -Practice` opens four puzzles to take apart. It needs Node.js.
- `Start.cmd -Url https://example.com/` opens a page.
- `Start.cmd -Setup` adds shortcuts to the desktop and the Start menu.
- `Start.cmd -ConnectClaude` gives Claude Code the tools at Full access and a
  guide to reversing with them. Claude can then start and drive sessions of its
  own, and what they capture goes to the model provider.

While an agent clicks or types in the capture browser, it moves the real mouse
and brings that window to the front.

Sessions are kept in `%LOCALAPPDATA%\Origin Trace\sessions`.

## What differs from macOS

- Origin Trace opens as a Microsoft Edge app window. The agent panel of the Mac
  app is not there; use Claude Code or another MCP client.
- Offline replay needs Python 3 on `PATH`, and the replay program of the same
  browser build.
- The dumps of a page's globals beside the replay program are made on GitHub's
  machine. Its WebGL extensions are not those of your graphics card, so the replay
  of a page that uses WebGL can leave its recording.
- The worker that reads captured JavaScript runs with low integrity and no child
  processes, but Windows does not deny it the network or file reads.
- Shields filter lists are not supported.

## Build it

- The browser: `scripts\windows\build-brave.ps1`. It says what is missing.
- The C++ programs: `cmake -S . -B build/windows -A x64`, then
  `cmake --build build/windows --config Release`.
- The backend: `cargo build --release` in `apps\deobfuscator-worker` and in
  `apps\origin-trace-backend`.

The tests need `REB_NO_DESKTOP=1`. The one test that opens a browser and moves
the mouse runs only with `REB_DESKTOP_TESTS=1`.

How the parts talk to each other is in `docs/development/windows-ipc.md`.
