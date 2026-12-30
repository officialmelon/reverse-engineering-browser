// Encodes the two WebAssembly levels, so that no build tool is needed.

const I32 = 0x7f;

function leb(value) {
  const out = [];
  for (;;) {
    const byte = value & 127;
    value >>= 7;
    const last = (value === 0 && !(byte & 64)) || (value === -1 && (byte & 64));
    out.push(last ? byte : byte | 128);
    if (last) return out;
  }
}

function count(value) {
  const out = [];
  do {
    out.push((value & 127) | (value > 127 ? 128 : 0));
    value >>>= 7;
  } while (value);
  return out;
}

const text = (value) => [...count(value.length), ...Buffer.from(value)];
const vector = (items) => [...count(items.length), ...items.flat()];
const section = (id, body) => [id, ...count(body.length), ...body];

const get = (index) => [0x20, ...count(index)];
const set = (index) => [0x21, ...count(index)];
const constant = (value) => [0x41, ...leb(value)];
const load = (offset) => [0x2d, 0, ...count(offset)];
const store = (offset) => [0x3a, 0, ...count(offset)];
const ADD = 0x6a, MUL = 0x6c, AND = 0x71, OR = 0x72, XOR = 0x73, EQZ = 0x45, LT_U = 0x49;
const LOOP = [0x03, 0x40], BLOCK = [0x02, 0x40], END = 0x0b, RETURN = 0x0f;
const branch = (depth) => [0x0c, ...count(depth)];
const branchIf = (depth) => [0x0d, ...count(depth)];

function wasmModule({ name, parameters, locals, body, data }) {
  const code = [...vector([[...count(locals), I32]]), ...body, END];
  return Uint8Array.from([
    0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...section(1, vector([[0x60, ...vector(Array(parameters).fill([I32])), 1, I32]])),
    ...section(3, vector([[0]])),
    ...section(5, vector([[0, 1]])),
    ...section(7, vector([[...text("memory"), 2, 0], [...text(name), 0, 0]])),
    ...section(10, vector([[...count(code.length), ...code]])),
    ...section(11, vector(data.map(([offset, bytes]) =>
      [0, ...constant(offset), END, ...count(bytes.length), ...bytes]))),
  ]);
}

// check(pointer, length): 1 for the accepted input.
export function crackme({ table, key, factor, step }) {
  const [pointer, length, index, state, wrong, byte] = [0, 1, 2, 3, 4, 5];
  return wasmModule({
    name: "check", parameters: 2, locals: 4, data: [[1024, table]],
    body: [
      ...get(length), ...constant(table.length), XOR, ...set(wrong),
      ...constant(key), ...set(state),
      ...LOOP,
      ...get(pointer), ...get(index), ADD, ...load(0), ...set(byte),
      ...get(byte), ...get(state), XOR, ...get(index), ...constant(step), MUL, ADD,
      ...constant(255), AND, ...get(index), ...load(1024), XOR,
      ...get(wrong), OR, ...set(wrong),
      ...get(state), ...constant(factor), MUL, ...get(byte), ADD, ...constant(255), AND, ...set(state),
      ...get(index), ...constant(1), ADD, ...set(index),
      ...get(index), ...constant(table.length), LT_U, ...branchIf(0),
      END,
      ...get(wrong), EQZ,
    ],
  });
}

// run(length): interprets the bytecode at 2048 over the input at 0 and returns
// 1 when r2 is zero. Registers are bytes at 512, the table is at 1024.
export function interpreter({ code, table, order }) {
  const [length, pc, operation, a, b] = [0, 1, 2, 3, 4];
  const into = (...value) => [...get(a), ...value.flat(), ...store(512)];
  const other = [...get(b), ...load(512)];
  const both = (op) => into(get(a), load(512), other, op);
  const handlers = {
    HALT: [...constant(2), ...load(512), EQZ, RETURN],
    LDI: into(get(b)),
    LEN: into(get(length)),
    INPUT: into(other, load(0)),
    TABLE: into(other, load(1024)),
    XOR: both(XOR), ADD: both(ADD), MUL: both(MUL), OR: both(OR),
    JNZ: [...get(a), ...load(512), 0x04, 0x40, ...get(b), ...constant(3), MUL, ...set(pc), END],
  };
  const last = order.length - 1;
  return wasmModule({
    name: "run", parameters: 1, locals: 4, data: [[1024, table], [2048, code]],
    body: [
      ...LOOP,
      ...get(pc), ...load(2048), ...set(operation),
      ...get(pc), ...load(2049), ...set(a),
      ...get(pc), ...load(2050), ...set(b),
      ...get(pc), ...constant(3), ADD, ...set(pc),
      ...order.flatMap(() => BLOCK),
      ...get(operation), 0x0e, ...vector(order.map((_, index) => count(index))), ...count(order.indexOf("HALT")),
      ...order.flatMap((name, index) => [END, ...handlers[name], ...branch(last - index)]),
      END,
      ...constant(0),
    ],
  });
}
