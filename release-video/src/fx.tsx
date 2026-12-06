// Cinematic building blocks: space, light, camera, impact. Everything is frame-driven and deterministic.
import React from "react";
import { AbsoluteFill, interpolate, random, spring, useCurrentFrame, useVideoConfig } from "remotion";
import { theme } from "./theme";
import tl from "./timeline.json";

export const clamp = { extrapolateLeft: "clamp", extrapolateRight: "clamp" } as const;
export const ICE = "#7ac8ff";
export const BLUE = "#2a6cff";
export const EMBER = "#ff9a5a";

/** Seconds-based clock, local to the surrounding Sequence. */
export const useT = () => {
  const f = useCurrentFrame();
  const { fps } = useVideoConfig();
  return f / fps;
};
export const ramp = (t: number, a: number, b: number, from = 0, to = 1, easing = theme.ease.out) =>
  interpolate(t, [a, b], [from, to], { ...clamp, easing });
export const useSpring = (at: number, cfg: keyof typeof theme.spring = "smooth") => {
  const f = useCurrentFrame();
  const { fps } = useVideoConfig();
  return spring({ frame: f - at * fps, fps, config: theme.spring[cfg] });
};

/** Starfield flying toward the lens; speed spikes on every cut. */
export const Space: React.FC = () => {
  const t = useT();
  let travel = t * 0.05;
  for (const s of tl.starts.slice(1)) travel += ramp(t, s - 0.35, s + 0.7, 0, 0.16, theme.ease.inOut);
  const warp = Math.max(0, ...tl.starts.slice(1).map((s) => 1 - Math.abs(t - s) / 0.4));
  const hue = interpolate(t, [0, tl.drop, tl.montage, tl.finale, tl.total], [215, 250, 205, 28, 28], clamp);
  return (
    <AbsoluteFill style={{ background: "#010103" }}>
      <AbsoluteFill style={{ background: `radial-gradient(ellipse 70% 55% at ${50 + Math.sin(t * 0.21) * 22}% ${42 + Math.cos(t * 0.17) * 14}%, hsla(${hue},90%,52%,0.20), transparent 70%)` }} />
      <AbsoluteFill style={{ background: `radial-gradient(ellipse 50% 40% at ${28 - Math.sin(t * 0.13) * 18}% 88%, hsla(${hue + 45},85%,50%,0.13), transparent 70%)` }} />
      <svg width="1920" height="1080">
        {Array.from({ length: 260 }, (_, i) => {
          const z = 1 - ((random(`z${i}`) + travel) % 1);
          const x = (random(`x${i}`) - 0.5) * 620, y = (random(`y${i}`) - 0.5) * 380;
          const k = 1 / (z + 0.08);
          const px = 960 + x * k, py = 540 + y * k;
          if (px < -50 || px > 1970 || py < -50 || py > 1130) return null;
          const tail = 1 + warp * 0.024 * k;
          const o = Math.min(1, (1 - z) * 1.4) * (0.25 + random(`o${i}`) * 0.6);
          return <line key={i} x1={px} y1={py} x2={960 + x * k * tail + 0.01} y2={540 + y * k * tail} stroke="#cfe6ff" strokeOpacity={o} strokeWidth={Math.min(4, 0.5 + k * 0.28)} strokeLinecap="round" />;
        })}
      </svg>
    </AbsoluteFill>
  );
};

/** Neon perspective floor. */
export const Floor: React.FC<{ y?: number; opacity?: number; color?: string }> = ({ y = 760, opacity = 0.5, color = BLUE }) => {
  const t = useT();
  const mask = "linear-gradient(180deg, transparent, #000 45%)";
  return (
    <div style={{ position: "absolute", left: -960, width: 3840, top: y, height: 1140 - y, perspective: 500, perspectiveOrigin: "50% 0%", opacity, overflow: "hidden", maskImage: mask, WebkitMaskImage: mask }}>
      <div style={{ position: "absolute", left: 0, right: 0, top: 0, height: 1500, transformOrigin: "50% 0%", transform: "rotateX(74deg)", backgroundImage: `linear-gradient(${color} 2px, transparent 2px), linear-gradient(90deg, ${color} 2px, transparent 2px)`, backgroundSize: "110px 110px", backgroundPosition: `0 ${(t * 150) % 110}px` }} />
    </div>
  );
};

/** One scene under a moving virtual camera: punches in from depth, drifts, then flies through the lens. */
export const Cam: React.FC<{ dur: number; children: React.ReactNode; yaw?: [number, number]; pitch?: [number, number]; push?: [number, number] }> = ({ dur, children, yaw = [-5, 4], pitch = [2, -1], push = [0, 90] }) => {
  const t = useT();
  const inP = ramp(t, 0, 0.75);
  const outP = ramp(t, dur - 0.3, dur, 0, 1, theme.ease.in);
  const drift = interpolate(t, [0, dur], [0, 1], { ...clamp, easing: theme.ease.soft });
  const shake = Math.exp(-t * 7) * 14;
  return (
    <AbsoluteFill style={{ perspective: 1700, opacity: Math.min(1, inP * 2) * (1 - outP), filter: inP < 0.98 || outP > 0.02 ? `blur(${(1 - inP) * 14 + outP * 18}px)` : undefined }}>
      <AbsoluteFill style={{ transformStyle: "preserve-3d", transform: `translate(${Math.sin(t * 71) * shake}px, ${Math.cos(t * 59) * shake}px) translateZ(${-(1 - inP) * 700 + interpolate(drift, [0, 1], push) + outP * 750}px) rotateY(${interpolate(drift, [0, 1], yaw) + (1 - inP) * -14}deg) rotateX(${interpolate(drift, [0, 1], pitch)}deg)` }}>
        {children}
      </AbsoluteFill>
    </AbsoluteFill>
  );
};

/** Absolute placement at a depth, with idle float. */
export const At: React.FC<{ x: number; y: number; z?: number; ry?: number; rx?: number; at?: number; from?: [number, number, number]; children: React.ReactNode; seed?: number }> = ({ x, y, z = 0, ry = 0, rx = 0, at = 0, from = [0, 220, -500], children, seed = 0 }) => {
  const t = useT();
  const p = useSpring(at, "heavy");
  const q = 1 - p;
  return (
    <div style={{ position: "absolute", left: x, top: y, transformStyle: "preserve-3d", opacity: Math.min(1, Math.max(0, p * 2.2)), transform: `translate3d(${q * from[0]}px, ${q * from[1] + Math.sin(t * 1.3 + seed) * 9}px, ${z + q * from[2]}px) rotateY(${ry + q * ry * 1.8 + Math.sin(t * 0.8 + seed) * 1.5}deg) rotateX(${rx + q * 18}deg)` }}>
      {children}
    </div>
  );
};

/** Letters slam in one by one, with a chromatic split that settles and a light sweep. */
export const Slam: React.FC<{ text: string; at?: number; size: number; italic?: boolean; stagger?: number; style?: React.CSSProperties; color?: string }> = ({ text, at = 0, size, italic, stagger = 0.028, style, color = "#fff" }) => {
  const t = useT();
  const { fps } = useVideoConfig();
  const f = useCurrentFrame();
  let n = 0;
  return (
    <div style={{ display: "flex", justifyContent: "center", columnGap: size * 0.24, whiteSpace: "nowrap", fontFamily: theme.fonts.display, fontWeight: 900, fontStyle: italic ? "italic" : "normal", fontSize: size, lineHeight: 1.02, letterSpacing: "-0.02em", ...style }}>
      {text.split(" ").map((word, w) => (
        <span key={w} style={{ display: "inline-flex" }}>
          {word.split("").map((ch) => {
            const i = n++;
            const p = spring({ frame: f - (at + i * stagger) * fps, fps, config: { damping: 15, stiffness: 170, mass: 0.7 } });
            const split = Math.max(0, 1 - p) * 26 + Math.exp(-Math.max(0, t - at) * 5) * 5;
            const shine = Math.max(0, 1 - Math.abs((t - at - 0.55) * 22 - i) / 3);
            return (
              <span key={i} style={{ display: "inline-block", color, opacity: Math.min(1, Math.max(0, p * 2)), transform: `translateY(${(1 - p) * size * 0.55}px) scale(${1 + (1 - p) * 0.9})`, filter: p < 0.97 ? `blur(${Math.max(0, 1 - p) * 16}px)` : undefined, textShadow: `${split}px 0 rgba(255,60,110,0.55), ${-split}px 0 rgba(60,190,255,0.6), 0 0 ${24 + shine * 60}px rgba(122,200,255,${0.28 + shine * 0.7}), 0 18px 50px rgba(0,0,0,0.8)` }}>{ch}</span>
            );
          })}
        </span>
      ))}
    </div>
  );
};

export const Kicker: React.FC<{ text: string; at?: number; style?: React.CSSProperties; color?: string }> = ({ text, at = 0, style, color = ICE }) => {
  const t = useT();
  const p = ramp(t, at, at + 0.9);
  return (
    <div style={{ fontFamily: theme.fonts.mono, fontSize: 24, fontWeight: 700, textTransform: "uppercase", letterSpacing: `${0.7 - p * 0.42}em`, color, opacity: p, whiteSpace: "nowrap", textShadow: `0 0 18px ${color}`, ...style }}>{text}</div>
  );
};

export const Sub: React.FC<{ text: string; at: number; style?: React.CSSProperties }> = ({ text, at, style }) => {
  const p = useSpring(at);
  return <div style={{ fontFamily: theme.fonts.display, fontSize: 32, lineHeight: 1.4, color: theme.colors.soft, opacity: p, transform: `translateY(${(1 - p) * 30}px)`, textShadow: "0 4px 24px #000", ...style }}>{text}</div>;
};

/** Giant outlined word drifting behind a scene. */
export const Ghost: React.FC<{ text: string; y: number; size?: number; dir?: number }> = ({ text, y, size = 330, dir = 1 }) => {
  const t = useT();
  return <div style={{ position: "absolute", top: y, left: dir > 0 ? -140 - t * 55 : -700 + t * 55, whiteSpace: "nowrap", fontFamily: theme.fonts.display, fontWeight: 900, fontStyle: "italic", fontSize: size, color: "transparent", WebkitTextStroke: "2px rgba(160,205,255,0.13)", transform: "translateZ(-260px)" }}>{text}</div>;
};

export const glass: React.CSSProperties = {
  border: "1px solid rgba(170,210,255,0.28)",
  background: "linear-gradient(165deg, rgba(40,52,80,0.92), rgba(9,11,18,0.96) 55%)",
  boxShadow: "0 60px 120px -30px rgba(0,0,0,0.95), 0 0 70px -12px rgba(60,130,255,0.45), inset 0 1px 0 rgba(255,255,255,0.18)",
  overflow: "hidden",
};

/** A reflective glint that crosses a surface once. */
export const Glint: React.FC<{ at: number }> = ({ at }) => {
  const t = useT();
  return <div style={{ position: "absolute", top: "-30%", bottom: "-30%", width: "30%", left: `${ramp(t, at, at + 1.1, -50, 140, theme.ease.inOut)}%`, transform: "rotate(17deg)", background: "linear-gradient(90deg, transparent, rgba(190,225,255,0.20), transparent)", pointerEvents: "none" }} />;
};

/** Cut impacts: flash, anamorphic streak, shockwave ring. */
export const Impacts: React.FC = () => {
  const t = useT();
  return (
    <AbsoluteFill style={{ pointerEvents: "none", mixBlendMode: "screen" }}>
      {tl.starts.slice(1).map((s, i) => {
        const d = t - s;
        if (d < -0.12 || d > 0.9) return null;
        const a = d < 0 ? 1 + d / 0.12 : Math.exp(-d * 6.5);
        const r = Math.max(0, d) * 2100;
        return (
          <React.Fragment key={i}>
            <AbsoluteFill style={{ background: "#bfe0ff", opacity: a * a * 0.38 }} />
            <div style={{ position: "absolute", top: 537, left: -200, right: -200, height: 6, opacity: a, background: `linear-gradient(90deg, transparent, ${ICE} 30%, #fff 50%, ${ICE} 70%, transparent)`, boxShadow: "0 0 60px 18px rgba(80,160,255,0.65)" }} />
            {d >= 0 && <div style={{ position: "absolute", left: 960 - r, top: 540 - r, width: r * 2, height: r * 2, borderRadius: "50%", border: "3px solid rgba(160,215,255,0.9)", opacity: Math.max(0, 0.6 - d) }} />}
          </React.Fragment>
        );
      })}
    </AbsoluteFill>
  );
};

const NOISE = "url(\"data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='260' height='260'%3E%3Cfilter id='n'%3E%3CfeTurbulence type='fractalNoise' baseFrequency='0.85' numOctaves='2' stitchTiles='stitch'/%3E%3CfeColorMatrix type='saturate' values='0'/%3E%3C/filter%3E%3Crect width='260' height='260' filter='url(%23n)'/%3E%3C/svg%3E\")";

/** Final layers: dust motes, grain, vignette, letterbox, fades. */
export const Lens: React.FC = () => {
  const t = useT();
  const f = useCurrentFrame();
  return (
    <AbsoluteFill style={{ pointerEvents: "none" }}>
      {Array.from({ length: 16 }, (_, i) => {
        const s = 6 + random(`s${i}`) * 34;
        return <div key={i} style={{ position: "absolute", width: s, height: s, borderRadius: "50%", left: ((random(`bx${i}`) * 2100 + t * (14 + random(`v${i}`) * 40)) % 2100) - 90, top: random(`by${i}`) * 1080 + Math.sin(t + i) * 30, background: "radial-gradient(circle, rgba(170,215,255,0.5), transparent 70%)", opacity: 0.35 }} />;
      })}
      <AbsoluteFill style={{ backgroundImage: NOISE, backgroundPosition: `${(f * 53) % 260}px ${(f * 91) % 260}px`, opacity: 0.08, mixBlendMode: "overlay" }} />
      <AbsoluteFill style={{ background: "radial-gradient(ellipse at center, transparent 48%, rgba(0,0,0,0.72) 100%)" }} />
      <div style={{ position: "absolute", left: 0, right: 0, top: 0, height: 92, background: "#000" }} />
      <div style={{ position: "absolute", left: 0, right: 0, bottom: 0, height: 92, background: "#000" }} />
      <AbsoluteFill style={{ background: "#000", opacity: Math.max(1 - ramp(t, 0, 0.5), ramp(t, tl.total - 1, tl.total, 0, 1, theme.ease.soft)) }} />
    </AbsoluteFill>
  );
};
