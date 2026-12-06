// Music bed for the SuperDB 2.2 trailer: synthesized and deterministic, no samples.
// Impacts, risers and UI sounds are NOT here: scripts/sfx.mjs lays earshot-made SFX on top (bun run audio).
import fs from "node:fs";
const TL = JSON.parse(fs.readFileSync(new URL("../src/timeline.json", import.meta.url), "utf8"));
const SR = 44100, N = Math.floor(TL.total * SR), beat = 60 / TL.bpm, TAU = Math.PI * 2;
const bus = () => [new Float32Array(N), new Float32Array(N)];
const music = bus(), drums = bus(), send = bus();
let seed = 7;
const noise = () => ((seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0) / 2147483648) - 1;
const mtof = (m) => 440 * 2 ** ((m - 69) / 12);
const lp = () => { let y = 0; return (x, f) => (y += (1 - Math.exp((-TAU * f) / SR)) * (x - y)); };
function voice(out, start, dur, fn, { pan = 0, rev = 0 } = {}) {
  const s = Math.floor(start * SR);
  for (let k = 0; k < dur * SR && s + k < N; k++) {
    const v = fn(k / SR, k / SR / dur);
    const l = v * Math.min(1, 1 - pan), r = v * Math.min(1, 1 + pan);
    out[0][s + k] += l; out[1][s + k] += r; send[0][s + k] += l * rev; send[1][s + k] += r * rev;
  }
}
const kick = (t, g = 0.75) => { let ph = 0; voice(drums, t, 0.45, (x) => { ph += (TAU * (44 + 130 * Math.exp(-x * 30))) / SR; return Math.tanh(Math.sin(ph) * 1.8) * Math.exp(-x * 8) * g; }); };
const snare = (t, g = 0.3) => { const a = lp(), b = lp(); voice(drums, t, 0.4, (x) => { const n = noise(); return ((a(n, 7000) - b(n, 900)) * Math.exp(-x * 14) + Math.sin(TAU * 185 * x) * Math.exp(-x * 25) * 0.6) * g; }, { rev: 0.5 }); };
const hat = (t, g = 0.07, pan = 0.2) => { const a = lp(); voice(drums, t, 0.07, (x) => { const n = noise(); return (n - a(n, 6500)) * Math.exp(-x * 75) * g; }, { pan }); };
const impact = (t, g = 1) => {
  let ph = 0; const a = lp(), b = lp();
  voice(drums, t, 3.2, (x) => { ph += (TAU * (29 + 85 * Math.exp(-x * 5))) / SR; return Math.tanh(Math.sin(ph) * 1.5) * Math.exp(-x * 1.5) * 0.7 * g; });
  voice(drums, t, 2.2, (x) => a(noise(), 300 + 6000 * Math.exp(-x * 9)) * Math.exp(-x * 3.5) * 0.55 * g, { rev: 0.9 });
  voice(drums, t, 1.6, (x) => { const n = noise(); return (n - b(n, 5000)) * Math.exp(-x * 3) * 0.09 * g; }, { rev: 0.6 });
};
const riser = (a, b, g = 0.2) => { const f1 = lp(), f2 = lp(); let ph = 0; voice(music, a, b - a, (x, p) => { ph += (TAU * (90 + 900 * p * p * p)) / SR; return (f2(f1(noise(), 200 + 9000 * p * p), 200 + 9000 * p * p) * 1.6 + Math.sin(ph) * 0.3) * p ** 2.5 * g; }, { rev: 0.4 }); };
const braam = (t, midi, dur = 2.4, g = 0.2) => {
  for (const [off, pan] of [[0, 0], [0.13, -0.6], [-0.11, 0.6], [12.07, 0.2], [-12, 0]]) {
    let ph = 0; const a = lp(), b = lp(); const f = mtof(midi + off);
    voice(music, t, dur, (x) => { ph = (ph + f / SR) % 1; const cut = 150 + 2600 * Math.min(1, x * 7) * Math.exp(-x * 1.4); return Math.tanh(b(a(ph * 2 - 1, cut), cut) * 2.4) * Math.min(1, x * 40) * Math.min(1, (dur - x) * 12) * Math.exp(-x * 1.1) * g; }, { pan, rev: 0.45 });
  }
};
const pad = (t, notes, dur, g) => notes.forEach((m, i) => [-0.09, 0.09].forEach((d, j) => {
  let ph = (i * 0.37 + j * 0.51) % 1; const a = lp(); const f = mtof(m + d);
  voice(music, t, dur + 0.4, (x) => { ph = (ph + f / SR) % 1; return a(ph * 2 - 1, 700 + 900 * (x / dur)) * Math.min(1, x * 3) * Math.min(1, Math.max(0, (dur + 0.4 - x) / 0.4)) * g; }, { pan: j ? 0.7 : -0.7, rev: 0.4 });
}));
const pluck = (t, m, g, pan) => { let ph = 0; const a = lp(); const f = mtof(m); voice(music, t, 0.3, (x) => { ph = (ph + f / SR) % 1; return a((ph < 0.5 ? 1 : -1) * 0.5 + ph - 0.5, 500 + 6000 * Math.exp(-x * 16)) * Math.exp(-x * 11) * g; }, { pan, rev: 0.5 }); };
const bass = (t, m, dur) => { let ph = 0, p2 = 0; const a = lp(); const f = mtof(m); voice(music, t, dur, (x) => { ph += (TAU * f) / SR; p2 = (p2 + f / SR) % 1; return (Math.sin(ph) * 0.8 + a(p2 * 2 - 1, 260 + 900 * Math.exp(-x * 12)) * 0.55) * Math.min(1, x * 200) * Math.min(1, (dur - x) * 40) * 0.22; }); };

// D minor: Dm | Bb | F | C, one bar each. All timing comes from the timeline.
const prog = [[38, [62, 65, 69, 74]], [34, [58, 62, 65, 70]], [41, [60, 65, 69, 72]], [36, [60, 64, 67, 72]]];
const bar = beat * 4, intro = TL.starts[1], { drop, montage, finale, total } = TL;
for (let i = 0; i * bar < total - 1; i++) {
  const t = i * bar, [root, notes] = prog[i % 4];
  const open = t >= finale;
  pad(t, notes, bar, t < intro ? 0.018 : open ? 0.04 : 0.028);
  if (t >= intro && t < montage) for (let k = 0; k < 8; k++) bass(t + (k * beat) / 2, root + (k === 6 ? 12 : 0), beat / 2 - 0.02);
  if (open && t < total - 1) bass(t, root, Math.min(bar, total - 1 - t));
  if (t >= drop && t < montage) for (let k = 0; k < 16; k++) pluck(t + (k * beat) / 4, notes[[0, 2, 1, 3, 2, 3, 1, 2][k % 8]] + 12, 0.06, Math.sin(k * 1.9) * 0.7);
  if (open) for (let k = 0; k < 8; k++) pluck(t + (k * beat) / 2, notes[k % 4] + 12, 0.055, k % 2 ? 0.6 : -0.6);
}
const kicks = [];
for (let t = drop; t < montage; t += beat) { kick(t, 0.62); kicks.push(t); }
for (let t = drop; t < montage; t += beat / 2) hat(t + beat / 4, 0.08, Math.round(t * 4) % 2 ? 0.4 : -0.4);
for (let t = drop + beat; t < montage; t += beat * 2) snare(t);
// montage: every beat is a hit, then a snare roll into the finale
for (let k = 0, t = montage; t < finale - 0.01; k++, t += beat) { kick(t, 0.8); snare(t, 0.34); braam(t, 38 + [0, 0, 3, 3, 5, 5, 7, 12][k % 8], 0.45, 0.12); }
for (let t = finale - 2; t < finale; t += beat / 4) snare(t, 0.07 + (t - finale + 2) * 0.13);
// cold open
for (let t = 0.5; t < intro - 1.4; t += 1.5) braam(t, 38, 1.4, 0.16);
for (let t = 0; t < intro - 1; t += beat) kick(t + 0.02, 0.16);
braam(intro, 38, 3.8, 0.24); braam(finale, 38, 4, 0.2);

// side-chain the music against the kick
for (const t of kicks) { const s = Math.floor(t * SR); for (let k = 0; k < 0.3 * SR && s + k < N; k++) { const g = 0.35 + 0.65 * (k / (0.3 * SR)) ** 0.7; music[0][s + k] *= g; music[1][s + k] *= g; } }
function reverb(input, delays) {
  const out = new Float32Array(N);
  for (const n of delays) { const b = new Float32Array(n); let p = 0, d = 0; for (let i = 0; i < N; i++) { const y = b[p]; d += 0.4 * (y - d); b[p] = input[i] + d * 0.85; out[i] += y; p = (p + 1) % n; } }
  for (const n of [556, 441, 341]) { const b = new Float32Array(n); let p = 0; for (let i = 0; i < N; i++) { const y = b[p], x = out[i] + y * 0.5; b[p] = x; out[i] = y - x * 0.5; p = (p + 1) % n; } }
  return out;
}
const wet = [reverb(send[0], [1687, 1931, 2203, 2539, 3011]), reverb(send[1], [1733, 1987, 2251, 2593, 3067])];
const mix = [0, 1].map((c) => { const m = new Float32Array(N); let dc = 0; for (let i = 0; i < N; i++) { const v = music[c][i] + drums[c][i] + wet[c][i] * 0.13; dc += 0.0025 * (v - dc); m[i] = v - dc; } return m; });
// loudness: scale by a high percentile, then soft-clip
const mags = Float32Array.from(mix[0], Math.abs).sort();
const gain = 0.8 / mags[Math.floor(N * 0.995)];
const pcm = Buffer.alloc(N * 4);
let peak = 0, sq = 0;
for (let i = 0; i < N; i++) for (let c = 0; c < 2; c++) {
  const t = i / SR;
  const v = Math.tanh(mix[c][i] * gain) * 0.89 * Math.min(1, t * 20) * Math.min(1, (TL.total - t) / 1.2);
  peak = Math.max(peak, Math.abs(v)); sq += v * v;
  pcm.writeInt16LE(Math.round(v * 32767), i * 4 + c * 2);
}
const h = Buffer.alloc(44);
h.write("RIFF", 0); h.writeUInt32LE(36 + pcm.length, 4); h.write("WAVEfmt ", 8); h.writeUInt32LE(16, 16); h.writeUInt16LE(1, 20); h.writeUInt16LE(2, 22); h.writeUInt32LE(SR, 24); h.writeUInt32LE(SR * 4, 28); h.writeUInt16LE(4, 32); h.writeUInt16LE(16, 34); h.write("data", 36); h.writeUInt32LE(pcm.length, 40);
fs.writeFileSync(new URL("../public/audio/music.wav", import.meta.url), Buffer.concat([h, pcm]));
console.log("peak", peak.toFixed(3), "rms dB", (10 * Math.log10(sq / (N * 2))).toFixed(1));
