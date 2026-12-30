// SPOILERS: this file holds the answers. Solve the levels first.

import { crackme, interpreter } from "./wasm.mjs";
import { obfuscate } from "./obfuscate.mjs";
import { assemble, checker, encode } from "./vm.mjs";

export const answers = {
  crackme: "reb{w4sm_1s_fun}",
  signer: "reb{s1gned_as_adm1n}",
  scriptVm: "reb{js_m4ch1ne}",
  wasmVm: "reb{br_table_b0ss}",
};

const KEYS = [1540483477, 2654435761, 305419896, 3735928559];

// The readable form of level 2's token, which the server checks against.
export function sign(user, nonce) {
  let left = KEYS[2] | 0;
  let right = KEYS[3] | 0;
  for (const character of `${user}|${nonce}`) {
    left = Math.imul(left ^ character.charCodeAt(0), KEYS[0]);
    left ^= left >>> 13;
    right = Math.imul(right + left, KEYS[1]) ^ (right >>> 7);
  }
  return [left, right].map((lane) => (lane >>> 0).toString(16).padStart(8, "0")).join("");
}

// The same function with its control flow flattened, as the page has it.
const signer = `
const $sign = function ($user, $nonce) {
  const $input = $user + S("|") + $nonce;
  let $left, $right, $index, $state = 41;
  for (;;) {
    switch ($state) {
      case 7: $left = Math.imul($left ^ $input.charCodeAt($index), ${KEYS[0]}); $state = 88; break;
      case 41: $left = ${KEYS[2]} | 0; $right = ${KEYS[3]} | 0; $index = 0; $state = 19; break;
      case 63: $right = Math.imul($right + $left, ${KEYS[1]}) ^ ($right >>> 7); $index++; $state = 19; break;
      case 19: $state = $index < $input.length ? 7 : 52; break;
      case 88: $left ^= $left >>> 13; $state = 63; break;
      case 52: return [$left, $right].map(function ($lane) {
        return ($lane >>> 0).toString(16).padStart(8, S("0")); }).join(S(""));
    }
  }
};
const $form = document.getElementById(S("form"));
const $result = document.getElementById(S("result"));
$form.addEventListener(S("submit"), async function ($event) {
  $event.preventDefault();
  const $user = document.getElementById(S("input"))[S("value")];
  if ($user === S("admin")) { $result[S("textContent")] = S("This page does not sign for admin."); return; }
  const $nonce = await (await fetch(S("/api/nonce")))[S("text")]();
  const $answer = await fetch(S("/api/unlock"), { method: S("POST"),
    headers: { [S("content-type")]: S("application/json"), [S("x-token")]: $sign($user, $nonce) },
    body: JSON.stringify({ user: $user, nonce: $nonce }) });
  $result[S("textContent")] = await $answer[S("text")]();
});
`;

const SCRIPT_ORDER = ["OR", "INPUT", "JNZ", "ADD", "HALT", "TABLE", "LDI", "MUL", "LEN", "XOR"];
const WASM_ORDER = ["TABLE", "XOR", "LEN", "HALT", "MUL", "INPUT", "OR", "LDI", "JNZ", "ADD"];
const scriptKey = { length: answers.scriptVm.length, key: 113, factor: 29 };
const wasmKey = { length: answers.wasmVm.length, key: 199, factor: 37 };

function machine() {
  const bytes = [...assemble(checker(scriptKey), SCRIPT_ORDER)];
  let mask = 165;
  const program = bytes.map((byte) => {
    const out = byte ^ mask;
    mask = (mask * 5 + byte) & 255;
    return out;
  });
  const handlers = {
    HALT: "$running = false;",
    LDI: "$registers[$a] = $b;",
    LEN: "$registers[$a] = $input.length;",
    INPUT: "$registers[$a] = $input.charCodeAt($registers[$b]);",
    TABLE: "$registers[$a] = $table[$registers[$b]];",
    XOR: "$registers[$a] ^= $registers[$b];",
    ADD: "$registers[$a] += $registers[$b];",
    MUL: "$registers[$a] *= $registers[$b];",
    OR: "$registers[$a] |= $registers[$b];",
    JNZ: "if ($registers[$a]) $pc = $b * 3;",
  };
  return `
let $mask = 165;
const $program = [${program}].map(function ($byte) {
  const $plain = $byte ^ $mask; $mask = ($mask * 5 + $plain) & 255; return $plain; });
const $table = [${[...encode(answers.scriptVm, scriptKey)]}];
let $registers, $pc, $running, $input;
const $handlers = [${SCRIPT_ORDER.map((name) => `function ($a, $b) { ${handlers[name]} }`)}];
document.getElementById(S("form")).addEventListener(S("submit"), function ($event) {
  $event.preventDefault();
  $input = document.getElementById(S("input"))[S("value")];
  $registers = new Uint8Array(8); $pc = 0; $running = true;
  while ($running) {
    const $at = $pc; $pc += 3;
    $handlers[$program[$at]]($program[$at + 1], $program[$at + 2]);
  }
  document.getElementById(S("result"))[S("textContent")] = $registers[2] ? S("Wrong.") : S("Correct!");
});
`;
}

export const generated = {
  "/crackme.wasm": crackme({ table: crackmeTable(), key: 90, factor: 33, step: 7 }),
  "/signer.js": obfuscate(signer, 2024),
  "/machine.js": obfuscate(machine(), 4242),
  "/machine.wasm": interpreter({
    code: assemble(checker(wasmKey), WASM_ORDER), table: encode(answers.wasmVm, wasmKey), order: WASM_ORDER,
  }),
};

function crackmeTable() {
  let state = 90;
  return Uint8Array.from(Buffer.from(answers.crackme), (byte, index) => {
    const out = ((byte ^ state) + index * 7) & 255;
    state = (state * 33 + byte) & 255;
    return out;
  });
}
