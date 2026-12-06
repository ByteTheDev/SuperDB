// Lays the earshot-made SFX (public/audio/sfx/*.wav) over the music bed at cue times
// derived from src/timeline.json and the scene code, then writes public/audio/mix.wav.
import fs from "node:fs";
import { spawnSync } from "node:child_process";
const TL = JSON.parse(fs.readFileSync(new URL("../src/timeline.json", import.meta.url), "utf8"));
const dir = new URL("../public/audio/", import.meta.url).pathname;
const [, title, speed, cmds, crash, montage, finale] = TL.starts;
const beat = 60 / TL.bpm;
// [file, time (s), gain, optional trim-start (s)]
const cues = [];
const add = (f, t, g = 1, ss = 0) => cues.push([f, Math.max(0, t), g, ss]);

// cold open: three slams (letters land ~0.1s after each line's start), riser into the title
[0.5, 2, 3.5].forEach((t) => add("impact_hit", t + 0.1, 0.8));
add("riser", title - 3.83, 0.6);
// every cut: whoosh just before, hit on the downbeat; the title and finale get the big explosion
for (const s of [title, finale]) { add("whoosh", s - 0.2, 0.7); add("explode", s, 0.9); }
for (const s of [speed, cmds, crash, montage]) { add("whoosh", s - 0.2, 0.6); add("impact_hit", s, 0.85); }
// title wordmark pieces
add("impact_hit", title + 0.35, 0.5); add("tick", title + 1.0, 1);
// speed: bars fill
[1.0, 1.4, 2.6, 3.0].forEach((d) => add("tick", speed + d, 1.2));
add("whoosh", speed + 0.3, 0.4);
// commands: one tick per chip popping in
for (let i = 0; i < 12; i++) add("tick", cmds + 0.9 + i * 0.22, 1.1);
// crash: keys while each command is typed, then the result lands
const typed = [[0.5, 47, 38], [2.1, 24, 38], [2.7, 21, 38]];
for (const [a, n, rate] of typed) for (let k = 0; k < n; k += 2) add("key", crash + a + k / rate, 0.45);
add("glitch", crash + 2.1 + 24 / 38, 0.5);                       // the kill
add("tick", crash + 1.6, 1); add("tick", crash + 3.1, 1);
add("chime", crash + 3.3, 0.9);
add("impact_big", crash + 3.3, 0.7);
// montage: a glitch on every inverted frame
for (let k = 1; k < 8; k += 2) add("glitch", montage + k * beat, 0.45);
// finale: lines settle, the install command ticks, chime on the URL
add("impact_hit", finale + 0.7, 0.7); add("tick", finale + 1.7, 1); add("chime", finale + 2.2, 0.7);

const used = [...new Set(cues.map((c) => c[0]))];
const inputs = [`${dir}music.wav`, ...used.map((n) => `${dir}sfx/${n}.wav`)];
const idx = Object.fromEntries(used.map((n, i) => [n, i + 1]));
const chains = cues.map(([f, t, g, ss], i) => `[${idx[f]}:a]${ss ? `atrim=start=${ss},asetpts=PTS-STARTPTS,` : ""}aformat=sample_rates=44100:channel_layouts=stereo,volume=${g},adelay=${Math.round(t * 1000)}|${Math.round(t * 1000)}[c${i}]`);
// each cue needs its own copy of the input stream
const split = used.map((n) => { const k = cues.filter((c) => c[0] === n).length; return `[${idx[n]}:a]asplit=${k}${Array.from({ length: k }, (_, j) => `[${n}_${j}]`).join("")}`; });
const seen = {};
const chains2 = cues.map(([f, t, g], i) => { const j = (seen[f] = (seen[f] ?? -1) + 1); return `[${f}_${j}]aformat=sample_rates=44100:channel_layouts=stereo,volume=${g},adelay=${Math.round(t * 1000)}|${Math.round(t * 1000)}[c${i}]`; });
const n = cues.length;
const graph = [...split, ...chains2, `[0:a]aformat=sample_rates=44100:channel_layouts=stereo,volume=0.8[m]`,
  `[m]${cues.map((_, i) => `[c${i}]`).join("")}amix=inputs=${n + 1}:normalize=0:duration=first,alimiter=limit=0.89:level=false,afade=t=out:st=${TL.total - 1.2}:d=1.2[out]`].join(";");
void chains;
const r = spawnSync("ffmpeg", ["-y", "-v", "error", ...inputs.flatMap((f) => ["-i", f]), "-filter_complex", graph, "-map", "[out]", "-t", String(TL.total), "-ar", "44100", `${dir}mix.wav`], { stdio: "inherit" });
if (r.status !== 0) process.exit(1);
const v = spawnSync("ffmpeg", ["-v", "info", "-i", `${dir}mix.wav`, "-af", "volumedetect", "-f", "null", "-"], { encoding: "utf8" }).stderr;
console.log(v.split("\n").filter((l) => /mean_volume|max_volume/.test(l)).join("\n"));
console.log(`${cues.length} sfx cues from ${used.length} earshot sounds`);
