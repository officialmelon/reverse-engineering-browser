"use strict";

// Loads the module the page names and gives it the typed text.
const { module: source, call } = document.body.dataset;
const ready = WebAssembly.instantiateStreaming(fetch(source));

document.getElementById("form").addEventListener("submit", async (event) => {
  event.preventDefault();
  const { memory, [call]: run } = (await ready).instance.exports;
  const bytes = new TextEncoder().encode(document.getElementById("input").value).slice(0, 255);
  const input = new Uint8Array(memory.buffer, 0, 256);
  input.fill(0);
  input.set(bytes);
  const accepted = call === "check" ? run(0, bytes.length) : run(bytes.length);
  document.getElementById("result").textContent = accepted ? "Correct!" : "Wrong.";
});
