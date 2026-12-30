# Reverse Engineering Browser on Windows x64

An experimental port. Use it only on pages you own or may test (`SAFETY.md`).

## Put it together

GitHub Actions makes two downloads, because the browser takes many hours and the
rest takes minutes:

1. `origin-trace-windows-x64`, from the **Windows x64** workflow. It holds this
   file, `Start.cmd` and everything but the browser.
2. `reverse-engineering-browser-windows-x64`, from the **Windows x64 Brave**
   workflow. It holds a folder `browser`.

Unpack the first, then put the `browser` folder beside `Start.cmd`, so that
`browser\brave.exe` is there.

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
