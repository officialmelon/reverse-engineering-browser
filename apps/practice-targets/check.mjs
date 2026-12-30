// Checks that every level accepts its answer, refuses near misses and does not
// give the answer away. Usage: node apps/practice-targets/check.mjs

import assert from "node:assert/strict";
import { runInNewContext } from "node:vm";
import { createTargets } from "./serve.mjs";
import { answers, sign } from "./targets.mjs";

const server = createTargets();
await new Promise((ready) => server.listen(0, "127.0.0.1", ready));
const root = `http://127.0.0.1:${server.address().port}`;
const near = (answer) => [
  "", "x", answer.slice(0, -1), `${answer}x`, answer.toUpperCase(),
  ...Array.from(answer, (_, index) => `${answer.slice(0, index)}~${answer.slice(index + 1)}`),
];

// Runs a page script against the little of the DOM it uses.
async function page(script) {
  const elements = { form: {}, input: { value: "" }, result: { textContent: "" } };
  let submit;
  elements.form.addEventListener = (_, listener) => { submit = listener; };
  runInNewContext(await (await fetch(root + script)).text(), {
    atob, document: { getElementById: (id) => elements[id] },
    fetch: (path, options) => fetch(root + path, options),
  });
  return async (value) => {
    elements.input.value = value;
    await submit({ preventDefault() {} });
    return elements.result.textContent;
  };
}

async function wasm(path) {
  const { instance } = await WebAssembly.instantiateStreaming(fetch(root + path));
  const { memory, check, run } = instance.exports;
  return { memory, accepts(value) {
    const input = new Uint8Array(memory.buffer, 0, 256);
    input.fill(0);
    input.set(Buffer.from(value));
    return (check ? check(0, value.length) : run(value.length)) === 1;
  } };
}

try {
  for (const path of ["/", "/1", "/2", "/3", "/4", "/style.css", "/wasm-page.js", "/crackme.wasm", "/signer.js", "/machine.js", "/machine.wasm"]) {
    const response = await fetch(root + path);
    assert.equal(response.status, 200, path);
    const body = Buffer.from(await response.arrayBuffer());
    for (const answer of Object.values(answers)) assert(!body.includes(answer), `${path} shows an answer`);
  }

  const crackme = await wasm("/crackme.wasm");
  assert(crackme.accepts(answers.crackme));
  for (const wrong of near(answers.crackme)) assert(!crackme.accepts(wrong), wrong);
  // Solvable from the module alone: undo the check from the table in memory.
  let state = 90;
  const found = Array.from(new Uint8Array(crackme.memory.buffer, 1024, 16), (value, index) => {
    const byte = ((value - index * 7) & 255) ^ state;
    state = (state * 33 + byte) & 255;
    return String.fromCharCode(byte);
  }).join("");
  assert.equal(found, answers.crackme);

  const signer = await page("/signer.js");
  assert.match(await signer("ada"), /^Signed in as ada/);
  assert.match(await signer("admin"), /does not sign/);
  const unlock = async (user, nonce, token) => {
    const response = await fetch(`${root}/api/unlock`, {
      method: "POST", headers: { "x-token": token }, body: JSON.stringify({ user, nonce }),
    });
    return [response.status, await response.text()];
  };
  const nonce = await (await fetch(`${root}/api/nonce`)).text();
  assert.deepEqual(await unlock("admin", nonce, sign("admin", nonce)), [200, `Correct! ${answers.signer}`]);
  assert.equal((await unlock("admin", nonce, sign("admin", nonce)))[0], 403, "a nonce works once");
  const second = await (await fetch(`${root}/api/nonce`)).text();
  assert.equal((await unlock("admin", second, "0".repeat(16)))[0], 403);

  const machine = await page("/machine.js");
  assert.equal(await machine(answers.scriptVm), "Correct!");
  for (const wrong of near(answers.scriptVm)) assert.equal(await machine(wrong), "Wrong.", wrong);

  const wasmMachine = await wasm("/machine.wasm");
  assert(wasmMachine.accepts(answers.wasmVm));
  for (const wrong of near(answers.wasmVm)) assert(!wasmMachine.accepts(wrong), wrong);

  assert.equal((await fetch(`${root}/targets.mjs`)).status, 404);
  console.log("Practice targets check passed");
} finally {
  server.close();
  server.closeAllConnections();
}
