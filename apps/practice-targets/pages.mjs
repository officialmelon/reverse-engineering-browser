export const levels = [
  { path: "/1", title: "Wasm crackme", script: "/wasm-page.js", module: "/crackme.wasm", call: "check",
    label: "Password", task: "A WebAssembly function checks the password. Find the one it accepts.",
    hint: "It compares against a table in memory. Read the function, then run it backwards." },
  { path: "/2", title: "Obfuscated signer", script: "/signer.js",
    label: "User name", task: "This page signs its requests with a token. It refuses to sign for admin. Get the server to accept a request as admin.",
    hint: "The script unpacks a second script. Find what fills the x-token header." },
  { path: "/3", title: "JavaScript virtual machine", script: "/machine.js",
    label: "Password", task: "The check is a program for a virtual machine written in JavaScript. Find the password.",
    hint: "Find the loop that picks a handler. Work out what each handler does, then read the program." },
  { path: "/4", title: "Wasm virtual machine", script: "/wasm-page.js", module: "/machine.wasm", call: "run",
    label: "Password", task: "The same idea inside WebAssembly. Find the password.",
    hint: "A br_table picks the handler. Its operation numbers differ from level 3." },
];

const page = (title, body, attributes = "") => `<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>${title}</title><link rel="icon" href="data:,"><link rel="stylesheet" href="/style.css"></head>
<body${attributes}>${body}</body></html>
`;

export const pages = {
  "/": page("Practice targets", `<h1>Practice targets</h1>
<p>Four puzzles that run only on this computer. Take them apart any way you like.</p>
<ol>${levels.map(({ path, title, task }) => `<li><a href="${path}">${title}</a><br>${task}</li>`).join("")}</ol>`),
};
for (const [index, { path, title, script, module, call, label, task, hint }] of levels.entries()) {
  pages[path] = page(`Level ${index + 1}: ${title}`, `<p><a href="/">All levels</a></p>
<h1>Level ${index + 1}: ${title}</h1><p>${task}</p>
<form id="form"><label for="input">${label}</label><input id="input" autocomplete="off" spellcheck="false" maxlength="100" required>
<button>Try it</button></form><p id="result" role="status"></p>
<details><summary>Hint</summary><p>${hint}</p></details><script src="${script}"></script>`,
  module ? ` data-module="${module}" data-call="${call}"` : "");
}
