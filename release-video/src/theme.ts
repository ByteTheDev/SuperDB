// Single source of truth: colors, easing, springs, fonts, timing.
import { Easing } from "remotion";
import { staticFile } from "remotion";

// Fonts are served from public/fonts (Archivo, JetBrains Mono: SIL OFL) so renders need no network.
const face = (family: string, file: string, weight: number, style = "normal") => {
  const f = new FontFace(family, `url(${staticFile(`fonts/${file}`)}) format("woff2")`, { weight: String(weight), style });
  f.load().then((l) => document.fonts.add(l)).catch(() => {});
};
face("Archivo", "arch900.woff2", 900); face("Archivo", "arch900i.woff2", 900, "italic");
face("Archivo", "arch400.woff2", 400); face("Archivo", "arch700.woff2", 700);
face("JetBrains Mono", "jb400.woff2", 400); face("JetBrains Mono", "jb700.woff2", 700);
const archivo = { fontFamily: "Archivo" }, mono = { fontFamily: "JetBrains Mono" };

export const theme = {
  colors: {
    bg: "#000000",
    s1: "#09090b",
    s2: "#111114",
    s3: "#18181c",
    line: "#222227",
    line2: "#34343b",
    text: "#ffffff",
    soft: "#d4d4d8",
    dim: "#a1a1aa",
    faint: "#71717a",
    ghost: "#3f3f46",
  },
  fonts: {
    display: `${archivo.fontFamily}, "Segoe UI", sans-serif`,
    mono: `${mono.fontFamily}, ui-monospace, Consolas, monospace`,
  },
  ease: {
    out: Easing.bezier(0.16, 1, 0.3, 1),
    inOut: Easing.bezier(0.83, 0, 0.17, 1),
    soft: Easing.bezier(0.45, 0, 0.15, 1),
    in: Easing.bezier(0.7, 0, 0.84, 0),
  },
  spring: {
    snappy: { damping: 16, stiffness: 150, mass: 0.7 },
    smooth: { damping: 24, stiffness: 80, mass: 1 },
    heavy: { damping: 20, stiffness: 120, mass: 1.4 },
  },
  glass: {
    fill: "linear-gradient(180deg, rgba(255,255,255,0.075), rgba(255,255,255,0.02))",
    border: "1px solid rgba(255,255,255,0.14)",
    shadow: "0 40px 90px -30px rgba(0,0,0,0.9), inset 0 1px 0 rgba(255,255,255,0.12)",
  },
} as const;

