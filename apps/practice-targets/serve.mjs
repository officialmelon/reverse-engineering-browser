#!/usr/bin/env node
// Serves the practice targets on this computer only.
// Usage: node apps/practice-targets/serve.mjs [--port 7340]

import { randomBytes, timingSafeEqual } from "node:crypto";
import { readFileSync } from "node:fs";
import { createServer } from "node:http";
import { fileURLToPath } from "node:url";
import { parseArgs } from "node:util";
import { pages } from "./pages.mjs";
import { answers, generated, sign } from "./targets.mjs";

const read = (name) => readFileSync(new URL(name, import.meta.url));
const types = { js: "text/javascript; charset=utf-8", css: "text/css; charset=utf-8", wasm: "application/wasm" };
const files = { ...pages, ...generated, "/style.css": read("style.css"), "/wasm-page.js": read("wasm-page.js") };

function unlock(request, body, nonces) {
  let user, nonce;
  try { ({ user, nonce } = JSON.parse(body)); } catch { return [400, "Not JSON."]; }
  if (typeof user !== "string" || !nonces.delete(nonce)) return [403, "Unknown or used nonce."];
  const expected = Buffer.from(sign(user, nonce));
  const given = Buffer.from(String(request.headers["x-token"] ?? ""));
  if (given.length !== expected.length || !timingSafeEqual(given, expected)) return [403, "Bad token."];
  return [200, user === "admin" ? `Correct! ${answers.signer}` : `Signed in as ${user}. Only admin gets the flag.`];
}

export function createTargets() {
  const nonces = new Set();
  return createServer(async (request, response) => {
    const send = (status, body, type = "text/plain; charset=utf-8") => {
      response.writeHead(status, { "content-type": type, "cache-control": "no-store", "x-content-type-options": "nosniff" });
      response.end(body);
    };
    // Another site must not reach this server through a name of its own.
    if (!/^(127\.0\.0\.1|localhost)(:\d+)?$/.test(request.headers.host ?? "")) return send(403, "Local use only.");
    const path = request.url.split("?")[0];
    if (request.method === "GET" && path === "/api/nonce") {
      const nonce = randomBytes(8).toString("hex");
      nonces.add(nonce);
      if (nonces.size > 100) nonces.delete(nonces.values().next().value);
      return send(200, nonce);
    }
    if (request.method === "POST" && path === "/api/unlock") {
      let body = "";
      for await (const part of request) {
        body += part;
        if (body.length > 4096) return send(413, "Too long.");
      }
      return send(...unlock(request, body, nonces));
    }
    if (request.method !== "GET") return send(405, "Not allowed.");
    if (!Object.hasOwn(files, path)) return send(404, "Not found.");
    return send(200, files[path], types[path.split(".")[1]] ?? "text/html; charset=utf-8");
  });
}

if (process.argv[1] === fileURLToPath(import.meta.url)) {
  const { values } = parseArgs({ options: { port: { type: "string", default: "7340" } } });
  const server = createTargets();
  server.on("error", (error) => { console.error(`Could not start: ${error.message}`); process.exit(1); });
  server.listen(Number(values.port), "127.0.0.1", () =>
    console.log(`Practice targets: http://127.0.0.1:${server.address().port}/`));
}
