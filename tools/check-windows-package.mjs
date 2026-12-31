// Runs a complete Windows package the way an agent uses it: over `reb-api mcp`,
// in real capture sessions on the practice targets.
//
// It opens the capture browser and moves the real mouse, so it refuses to run
// without REB_DESKTOP_TESTS=1. Use a machine nobody is working on.
//
// Usage: node tools/check-windows-package.mjs PACKAGE_FOLDER [OUTPUT_FOLDER]

import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { mkdirSync, writeFileSync } from "node:fs";
import { join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { setTimeout as sleep } from "node:timers/promises";
import { createTargets } from "../apps/practice-targets/serve.mjs";
import { answers } from "../apps/practice-targets/targets.mjs";

if (process.env.REB_DESKTOP_TESTS !== "1") {
  console.error("This opens a browser and moves the mouse. Set REB_DESKTOP_TESTS=1 on a machine nobody is using.");
  process.exit(2);
}
const root = resolve(process.argv[2] ?? ".");
const output = resolve(process.argv[3] ?? "package-check");
mkdirSync(output, { recursive: true });

const targets = createTargets();
await new Promise((ready) => targets.listen(0, "127.0.0.1", ready));
const site = `http://127.0.0.1:${targets.address().port}`;

const server = spawn(join(root, "bin", "reb-api.exe"), ["mcp", "--permission", "full", "--timeout", "300"], {
  stdio: ["pipe", "pipe", "inherit"],
});
const waiting = new Map();
let last = 0;
createInterface({ input: server.stdout }).on("line", (line) => {
  const message = JSON.parse(line);
  waiting.get(message.id)?.(message);
  waiting.delete(message.id);
});
server.on("exit", (code) => {
  for (const answer of waiting.values()) answer({ error: { message: `reb-api ended with ${code}` } });
  waiting.clear();
});

function request(method, params) {
  const id = ++last;
  const answer = new Promise((done) => waiting.set(id, done));
  server.stdin.write(`${JSON.stringify({ jsonrpc: "2.0", id, method, params })}\n`);
  return Promise.race([answer, sleep(400_000, { error: { message: `${method} did not answer` } }, { ref: false })]);
}

// Every answer is kept, so that a failure can be read afterwards.
async function call(name, args = {}) {
  const { result, error } = await request("tools/call", { name, arguments: args });
  const text = result?.content?.filter((part) => part.type === "text").map((part) => part.text).join("\n") ?? "";
  writeFileSync(join(output, `${String(last).padStart(3, "0")}-${name}.json`), text || JSON.stringify(error ?? result, null, 1));
  if (error || result.isError) throw new Error(`${name}: ${(error?.message ?? text).slice(0, 600)}`);
  let value = {};
  try { value = JSON.parse(text); } catch { /* an image, or text of its own */ }
  return { value, text, images: result.content.filter((part) => part.type === "image") };
}

// The first list of objects in an answer that have this field.
function rows(value, field) {
  if (Array.isArray(value) && value.some((item) => item?.[field] !== undefined)) return value;
  if (value && typeof value === "object") {
    for (const item of Object.values(value)) {
      const found = rows(item, field);
      if (found.length) return found;
    }
  }
  return [];
}

const act = (body) => call("browser_action", { body });
async function tryLevel(level, text, expected) {
  await act({ action: "navigate", url: `${site}/${level}` });
  await act({ action: "wait", until: "load" });
  await act({ action: "click", role: "textfield", name: level === 2 ? "User name" : "Password" });
  await act({ action: "type", text });
  await act({ action: "click", role: "button", name: "Try it" });
  let page = "";
  for (let round = 0; round < 10; round++) {
    page = (await call("get_browser_snapshot", { limit: 100 })).text;
    if (page.includes(expected)) return;
    await sleep(500);
  }
  throw new Error(`Level ${level} did not show "${expected}"`);
}

const results = [];
async function check(name, run) {
  try {
    await run();
    results.push([true, name]);
    console.log(`ok    ${name}`);
    return true;
  } catch (error) {
    results.push([false, name]);
    console.log(`FAIL  ${name}\n      ${error.message.replaceAll("\n", "\n      ")}`);
    return false;
  }
}
const end = () => call("session_action", { body: { action: "end", confirm: true } });

try {
  const hello = await request("initialize", {
    protocolVersion: "2025-06-18", capabilities: {}, clientInfo: { name: "package-check", version: "1" },
  });
  assert(hello.result, hello.error?.message);
  server.stdin.write(`${JSON.stringify({ jsonrpc: "2.0", method: "notifications/initialized" })}\n`);

  const started = await check("a session starts and records", async () => {
    const { value } = await call("start_live_session", { url: `${site}/1`, fresh_profile: true });
    assert.equal(value.capture_observed, true, "capture_observed is not true");
  });
  if (started) {
    await check("clicking and typing reach the page", () => tryLevel(1, "wrong", "Wrong."));
    await check("the right password is accepted", () => tryLevel(1, answers.crackme, "Correct!"));
    await check("a screenshot comes back", async () => {
      const { images } = await call("get_browser_screenshot");
      assert(images.length === 1 && images[0].data.length > 5000, "no picture");
      writeFileSync(join(output, "screenshot.jpg"), Buffer.from(images[0].data, "base64"));
    });
    await check("the Wasm module is stored, read and run offline", async () => {
      await call("wait_for_events", { type: "artifact_captured", timeout_ms: 3000 }).catch(() => {});
      const [module] = rows((await call("get_artifacts", { kind: "wasm", limit: 20 })).value, "artifact_id");
      assert(module, "no Wasm module was stored");
      const id = module.artifact_id;
      const code = (await call("get_wasm_pseudocode", { artifact_id: id, function: 0 })).text;
      assert(code.length > 200, "no pseudocode");
      const run = async (text) => (await call("run_wasm_function", { body: {
        artifact_id: id, sha256: module.sha256, export: "check", confirm_offline_execution: true,
        args: [{ type: "i32", value: "0" }, { type: "i32", value: String(text.length) }],
        memory_writes: [{ offset: 0, hex: Buffer.from(text).toString("hex") }],
        expect: { results: [{ type: "i32", value: text === answers.crackme ? "1" : "0" }] },
      } })).text;
      for (const text of [answers.crackme, "x".repeat(answers.crackme.length)]) {
        assert.match(await run(text), /"results_match":\s*true/, "the offline run gave another result");
      }
    });
    await check("a signed request is stored with the script that made it", async () => {
      await tryLevel(2, "ada", "Signed in as ada");
      const { value } = await call("get_requests", { wait_ms: 10000, limit: 200 });
      const row = value.requests?.find((item) => item.path?.endsWith("/api/unlock"));
      assert(row, "the request is missing");
      const scripts = rows((await call("get_artifacts", { kind: "javascript", limit: 100 })).value, "artifact_id");
      const texts = [];
      for (const script of scripts) texts.push((await call("get_artifact_text", { artifact_id: script.artifact_id })).text);
      assert(texts.some((text) => text.includes("addEventListener") || text.includes("Math.imul") && !text.includes("Function(")),
        "the unpacked inner script is missing");
    });
    await check("the Console runs code in the page", async () => {
      const { value } = await call("get_native_console");
      const target = rows(value, "id").find((item) => JSON.stringify(item).includes(site));
      assert(target && value.live?.binding_id || JSON.stringify(value).includes("binding_id"), "no document to connect to");
      const binding = JSON.stringify(value).match(/"binding_id":"(\d+)"/)[1];
      const live = await call("native_console_action", { body: {
        action: "connect_live", binding_id: binding, target_id: target.id, confirm_live: true } });
      const session = live.text.match(/"session_id":\s*"([^"]+)"/)[1];
      const answer = await call("native_console_action", { body: { action: "evaluate", session_id: session, target_id: target.id, source: "6 * 7" } });
      assert.match(answer.text, /42/);
    });
    await check("the summary reports no lost records", async () => {
      const { text } = await call("get_session_summary");
      assert.doesNotMatch(text, /"(queue_drops|sequence_gaps|no_events|wasm_without_artifacts)"\s*,\s*"severity":\s*"error"/);
      assert.match(text, /"artifact_receiver_connected":\s*true/, "the artifact receiver is reported as disconnected");
    });
    await check("the session ends", end);
  }

  await check("a virtual machine is recorded, replayed and read", async () => {
    await call("start_live_session", { url: `${site}/3`, fresh_profile: true, light_recording: true });
    try { await tryLevel(3, "reb{AAAABBBB}", "Wrong."); } finally { await end(); }
    let begun;
    for (let round = 0; round < 24 && !begun; round++) {
      try { begun = await call("vm_state_action", { body: { action: "start", confirm_offline_execution: true } }); }
      catch (error) { if (round === 23) throw error; await sleep(5000); }
    }
    let states;
    for (let round = 0; round < 10; round++) {
      states = (await call("get_vm_states", { wait_ms: 60000 })).value;
      if (states.job?.running === false) break;
    }
    assert.equal(states.job?.outcome, "followed", states.job?.error ?? JSON.stringify(states.job));
    const program = await call("get_vm_program", { replay: String(states.job.replay), limit: 100 });
    assert(program.text.length > 500, "the program is empty");
  });
} finally {
  server.stdin.end();
  await Promise.race([new Promise((done) => server.on("exit", done)), sleep(20_000)]);
  server.kill();
  targets.close();
  targets.closeAllConnections();
}

const failed = results.filter(([passed]) => !passed).length;
console.log(`${results.length - failed} of ${results.length} checks passed`);
process.exit(failed ? 1 : 0);
