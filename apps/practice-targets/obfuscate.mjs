// Turns the readable page scripts of these levels into the kind of script this
// project is used on. It handles only what those scripts use: names that start
// with $ are renamed, S("...") goes through a rotated string table, whole
// numbers are split, and the result is an encrypted layer run by Function.

function random(seed) {
  let state = seed >>> 0;
  return () => (state = (Math.imul(state, 1664525) + 1013904223) >>> 0) >>> 8;
}

function names(next) {
  const used = new Map();
  const taken = new Set();
  return (name) => {
    while (!used.has(name)) {
      const made = `_0x${(next() & 0xffffff).toString(16).padStart(6, "0")}`;
      if (!taken.has(made)) { taken.add(made); used.set(name, made); }
    }
    return used.get(name);
  };
}

export function obfuscate(source, seed) {
  const next = random(seed);
  const rename = names(next);
  const strings = [];
  let code = source.replace(/^\s*\/\/.*$/gm, "").replace(/S\("([^"]*)"\)/g, (_, value) => {
    if (!strings.includes(value)) strings.push(value);
    return `$text(#${strings.indexOf(value)}#)`;
  });
  const split = (value) => {
    const mask = next() & 0xffff;
    return `(0x${((value ^ mask) >>> 0).toString(16)}^0x${mask.toString(16)})`;
  };
  code = code.replace(/(?<![#\w$.])(\d+)(?![#\w.])/g, (_, value) => split(Number(value)));

  const turn = 1 + next() % (strings.length - 1);
  const key = 1 + next() % 255;
  const hidden = strings.map((value) =>
    Buffer.from(value).map((byte, index) => byte ^ ((key + index) & 255)).toString("base64"));
  const stored = [...hidden.slice(-turn), ...hidden.slice(0, -turn)];
  code = code.replace(/#(\d+)#/g, (_, index) => split(Number(index)));
  code = `(function(){const $list=${JSON.stringify(stored)};` +
    `for(let $n=${split(turn)};$n--;)$list.push($list.shift());` +
    `const $text=function($at){return Array.from(atob($list[$at]),function($c,$i){` +
    `return String.fromCharCode($c.charCodeAt(0)^((${split(key)}+$i)&255))}).join("")};` +
    `${code}})();`;
  code = code.replace(/\$\w+/g, rename).replace(/\s*\n\s*/g, "");

  const start = next() & 0x7fffffff;
  let stream = start;
  const layer = Buffer.from(code).map((byte) => {
    stream = (Math.imul(stream, 48271) + 11) >>> 0;
    return byte ^ (stream >>> 16 & 255);
  }).toString("base64");
  const [data, state, out, at] = ["d", "s", "o", "i"].map(rename);
  return `(function(${data},${state}){let ${out}="";${data}=atob(${data});` +
    `for(let ${at}=0;${at}<${data}.length;${at}++){${state}=(Math.imul(${state},0xbc8f)+0xb)>>>0;` +
    `${out}+=String.fromCharCode(${data}.charCodeAt(${at})^(${state}>>>0x10&0xff))}` +
    `Function(${out})()})("${layer}",0x${start.toString(16)});\n`;
}
