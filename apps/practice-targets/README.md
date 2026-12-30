# Practice targets

Four small puzzles to take apart with Origin Trace. They are project-owned, run
only on `127.0.0.1` and need nothing but Node.js.

```sh
node apps/practice-targets/serve.mjs
```

Open `http://127.0.0.1:7340/` in the capture browser. `--port` picks another
port.

| Level | What it is | What it practises |
| --- | --- | --- |
| 1 | A password check in WebAssembly | Wasm capture, pseudocode, offline runs |
| 2 | An obfuscated script that signs its requests | Source layers, deobfuscation, request stacks |
| 3 | A virtual machine in JavaScript | Dispatchers, recording, guest VM states |
| 4 | A virtual machine in WebAssembly | `br_table` dispatch samples, guest VM states |

**Spoilers:** [targets.mjs](targets.mjs) holds the answers, and the files beside
it show how each level is made. An agent that is asked to solve a level should
work from the captured session and not read this folder.

`node apps/practice-targets/check.mjs` checks that every level accepts its
answer, refuses near misses and does not send the answer to the page.
