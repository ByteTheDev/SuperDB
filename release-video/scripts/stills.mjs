// Stills from one bundle. Usage: bun scripts/stills.mjs 1.5 7 ... (seconds)
import { bundle } from "@remotion/bundler";
import { renderStill, selectComposition } from "@remotion/renderer";
import fs from "node:fs";
fs.mkdirSync("out", { recursive: true });
const browserExecutable = process.env.BROWSER || undefined;
const serveUrl = await bundle({ entryPoint: "src/index.ts" });
const composition = await selectComposition({ serveUrl, id: "Release", browserExecutable });
for (const [i, s] of process.argv.slice(2).entries()) {
  await renderStill({ serveUrl, composition, frame: Math.round(+s * composition.fps), output: `out/s_${String(i).padStart(2, "0")}.png`, scale: 0.34, browserExecutable });
}
process.exit(0);
