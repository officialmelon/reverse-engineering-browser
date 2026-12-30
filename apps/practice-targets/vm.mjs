// A small byte-register machine, shared by the JavaScript and WebAssembly VM
// levels. Each level numbers the operations differently.

export const operations = [
  "HALT", "LDI", "LEN", "INPUT", "TABLE", "XOR", "ADD", "MUL", "OR", "JNZ",
];

// Every instruction is three bytes: operation, register, operand.
export function assemble(lines, order) {
  const labels = new Map();
  const code = [];
  for (const line of lines) {
    if (line.endsWith(":")) labels.set(line.slice(0, -1), code.length);
    else code.push(line.split(" "));
  }
  return Uint8Array.from(code.flatMap(([name, a = "r0", b = "0"]) => {
    const operand = name === "JNZ" ? labels.get(b) : Number(b.replace("r", ""));
    return [order.indexOf(name), Number(a.replace("r", "")), operand];
  }));
}

// r2 ends at zero only for the one accepted input.
export function checker({ length, key, factor }) {
  return [
    "LEN r2", `LDI r5 ${length}`, "XOR r2 r5",
    "LDI r0 0", `LDI r1 ${key}`, `LDI r6 ${factor}`, "LDI r7 1",
    "next:",
    "INPUT r3 r0", "XOR r3 r1", "ADD r3 r0", "TABLE r4 r0", "XOR r3 r4", "OR r2 r3",
    "INPUT r3 r0", "MUL r1 r6", "ADD r1 r3",
    "ADD r0 r7", "LDI r3 0", "OR r3 r0", "XOR r3 r5", "JNZ r3 next",
    "HALT",
  ];
}

export function encode(answer, { key, factor }) {
  let state = key;
  return Uint8Array.from(Buffer.from(answer), (byte, index) => {
    const out = ((byte ^ state) + index) & 255;
    state = (state * factor + byte) & 255;
    return out;
  });
}
