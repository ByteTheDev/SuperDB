// SuperDB 2.2 release trailer. Every number on screen comes from a real run (see README "What's new in 2.2").
import React from "react";
import { AbsoluteFill, Audio, Sequence, staticFile, useVideoConfig } from "remotion";
import tl from "./timeline.json";
import { At, BLUE, Cam, EMBER, Floor, Ghost, Glint, glass, ICE, Impacts, Kicker, Lens, ramp, Slam, Space, Sub, useSpring, useT } from "./fx";
import { theme } from "./theme";

const center: React.CSSProperties = { position: "absolute", left: 0, right: 0, display: "flex", flexDirection: "column", alignItems: "center" };
const left: React.CSSProperties = { justifyContent: "flex-start" };
const mono = theme.fonts.mono;

const ColdOpen: React.FC = () => {
  const t = useT();
  const lines: [string, number, number][] = [["ONE FSYNC PER WRITE.", 0.5, 1.9], ["5,000 WRITES A SECOND.", 2, 3.4], ["NOT ANYMORE.", 3.5, 5]];
  return (
    <AbsoluteFill>
      {lines.map(([s, a, b]) => t >= a - 0.05 && t < b && (
        <div key={s} style={{ ...center, top: 460, transform: `scale(${1 + (t - a) * 0.09})`, opacity: ramp(t, b - 0.12, b, 1, 0) }}><Slam text={s} at={a} size={112} italic /></div>
      ))}
    </AbsoluteFill>
  );
};

const Title: React.FC<{ dur: number }> = ({ dur }) => (
  <Cam dur={dur} yaw={[-12, 9]} pitch={[5, -2]} push={[-80, 90]}>
    <Floor y={700} />
    <div style={{ ...center, top: 340, gap: 30 }}>
      <Slam text="SUPERDB" at={0.15} size={230} italic />
      <Slam text="2.2" at={1} size={120} color={ICE} />
      <Sub text="group commit · 42 new commands" at={1.9} style={{ fontFamily: mono, fontSize: 30 }} />
    </div>
  </Cam>
);

const Bar: React.FC<{ label: string; value: string; pct: number; at: number; color: string }> = ({ label, value, pct, at, color }) => {
  const t = useT();
  const w = ramp(t, at, at + 1.3) * pct;
  return (
    <div style={{ marginBottom: 26 }}>
      <div style={{ display: "flex", justifyContent: "space-between", fontFamily: mono, fontSize: 24, color: theme.colors.soft, marginBottom: 10 }}><span>{label}</span><span style={{ color, fontWeight: 700 }}>{value}</span></div>
      <div style={{ height: 34, borderRadius: 8, background: "rgba(255,255,255,0.07)" }}><div style={{ width: `${w}%`, height: "100%", borderRadius: 8, background: color, boxShadow: `0 0 30px ${color}` }} /></div>
    </div>
  );
};

const Speed: React.FC<{ dur: number }> = ({ dur }) => (
  <Cam dur={dur} yaw={[9, -8]}>
    <Ghost text="GROUP COMMIT · GROUP COMMIT" y={150} />
    <Floor y={800} color={BLUE} />
    <div style={{ position: "absolute", left: 120, top: 300, width: 760 }}>
      <Kicker text="Speed" at={0.2} />
      <Slam text="20x" at={0.35} size={200} italic style={{ ...left, marginTop: 20 }} />
      <Slam text="FASTER." at={0.6} size={150} italic style={left} color={ICE} />
      <Sub text="Same guarantee: fsync before the reply. Writes now share one." at={1.3} style={{ marginTop: 28, width: 700 }} />
    </div>
    <At x={930} y={200} ry={-15} at={0.3} from={[700, 400, -800]}>
      <div style={{ ...glass, width: 860, height: 660, borderRadius: 22, position: "relative", padding: 44, boxSizing: "border-box" }}>
        <div style={{ fontFamily: mono, fontSize: 22, color: theme.colors.dim, marginBottom: 30 }}>durable SET · 4 clients · pipeline 100</div>
        <Bar label="2.1" value="~5k ops/s" pct={5} at={1.0} color="#8a93a6" />
        <Bar label="2.2" value="~105k ops/s" pct={100} at={1.4} color={ICE} />
        <div style={{ fontFamily: mono, fontSize: 22, color: theme.colors.dim, margin: "26px 0 22px" }}>32 clients, one SET at a time</div>
        <Bar label="2.1" value="~5.7k" pct={20} at={2.6} color="#8a93a6" />
        <Bar label="2.2" value="~28k" pct={100} at={3.0} color={ICE} />
        <Glint at={1.6} />
      </div>
    </At>
  </Cam>
);

const names = ["GETRANGE", "INCRBYFLOAT", "LMOVE", "ZUNIONSTORE", "SPOP", "COPY", "BITCOUNT", "LTRIM", "SSCAN", "HINCRBYFLOAT", "GETEX", "SMOVE"];
const Chip: React.FC<{ s: string; at: number }> = ({ s, at }) => {
  const p = useSpring(at, "snappy");
  return <div style={{ ...glass, borderRadius: 14, padding: "18px 28px", fontFamily: mono, fontWeight: 700, fontSize: 34, color: "#fff", opacity: Math.min(1, p * 2), transform: `scale(${0.6 + p * 0.4}) translateY(${(1 - p) * 40}px)` }}>{s}</div>;
};

const Commands: React.FC<{ dur: number }> = ({ dur }) => (
  <Cam dur={dur} yaw={[-9, 8]}>
    <Ghost text="42 NEW · 42 NEW · 42 NEW" y={120} dir={-1} />
    <Floor y={800} color={BLUE} />
    <div style={{ position: "absolute", left: 120, top: 330, width: 760 }}>
      <Kicker text="Commands" at={0.2} />
      <Slam text="42 NEW" at={0.35} size={170} italic style={{ ...left, marginTop: 24 }} />
      <Slam text="COMMANDS." at={0.6} size={118} italic style={left} color={ICE} />
      <Sub text="Lists, hashes, sets, sorted sets, bits. Atomic on disk." at={1.3} style={{ marginTop: 28, width: 700 }} />
    </div>
    <At x={1010} y={290} ry={-14} at={0.3} from={[700, 300, -800]}>
      <div style={{ display: "flex", flexWrap: "wrap", gap: 20, width: 820 }}>
        {names.map((n, i) => <Chip key={n} s={n} at={0.9 + i * 0.22} />)}
      </div>
    </At>
  </Cam>
);

const lines: [string, number, string?][] = [
  ["$ bench_net --clients 4 --pipeline 50 --op set", 0.5],
  ["80000 ops · 245,353 ops/sec", 1.6, ICE],
  ["$ kill -9 superdb-server", 2.1],
  ["$ superdb-cli DBSIZE", 2.7],
  ["80000", 3.1, ICE],
];

const Crash: React.FC<{ dur: number }> = ({ dur }) => {
  const t = useT();
  return (
    <Cam dur={dur} yaw={[7, -6]}>
      <Floor y={820} color={EMBER} />
      <div style={{ position: "absolute", left: 130, top: 240, width: 1000 }}>
        <Kicker text="Durability" at={0.2} color={EMBER} />
        <Slam text="KILL -9." at={0.3} size={170} italic style={{ ...left, marginTop: 20 }} />
      </div>
      <At x={110} y={520} ry={6} at={0.4} from={[-600, 200, -700]}>
        <div style={{ ...glass, width: 1100, borderRadius: 18, padding: "32px 40px", boxSizing: "border-box", fontFamily: mono, fontSize: 34, lineHeight: 1.7, minHeight: 320 }}>
          {lines.map(([s, a, c]) => {
            const n = Math.max(0, Math.floor((t - a) * (c ? 90 : 38)));
            return n > 0 ? <div key={s} style={{ color: c ?? "#fff", fontWeight: c ? 700 : 400 }}>{s.slice(0, n)}</div> : null;
          })}
        </div>
      </At>
      <div style={{ position: "absolute", right: 190, top: 270, opacity: ramp(t, 3.3, 3.7), transform: `scale(${0.8 + ramp(t, 3.3, 3.8) * 0.2})` }}>
        <div style={{ fontFamily: theme.fonts.display, fontWeight: 900, fontStyle: "italic", fontSize: 150, color: "#ffc299", textShadow: "0 0 60px rgba(255,154,90,0.6)", textAlign: "right" }}>80,000</div>
        <div style={{ fontFamily: theme.fonts.display, fontWeight: 900, fontStyle: "italic", fontSize: 70, color: "#fff", textAlign: "right" }}>of 80,000 back.</div>
      </div>
    </Cam>
  );
};

const Montage: React.FC = () => {
  const t = useT();
  const words = ["GROUP COMMIT", "SLICE-BY-8", "42 NEW", "ATOMIC", "ASAN CLEAN", "TSAN CLEAN", "C99", "ZERO DEPS"];
  const i = Math.max(0, Math.min(7, Math.floor(t / 0.5)));
  const d = t - i * 0.5;
  return (
    <AbsoluteFill style={{ background: i % 2 ? "#eaf5ff" : "transparent", alignItems: "center", justifyContent: "center" }}>
      <div style={{ fontFamily: theme.fonts.display, fontWeight: 900, fontStyle: "italic", fontSize: 200, whiteSpace: "nowrap", color: i % 2 ? "#02040a" : "#fff", transform: `scale(${1 + Math.exp(-d * 18) * 0.5 + d * 0.14})` }}>{words[i]}</div>
    </AbsoluteFill>
  );
};

const Finale: React.FC<{ dur: number }> = ({ dur }) => (
  <Cam dur={dur + 1} yaw={[-6, 6]}>
    <Floor y={760} color={EMBER} />
    <div style={{ ...center, top: 270 }}>
      <Slam text="SUPERDB 2.2" at={0.2} size={190} italic color="#ffc299" />
      <Slam text="OUT NOW." at={0.7} size={150} italic color="#fff" />
      <Sub text="make && make test" at={1.7} style={{ marginTop: 44, fontFamily: mono, fontSize: 38, color: ICE }} />
      <Sub text="github.com/ByteTheDev/SuperDB" at={2.2} style={{ marginTop: 14, fontFamily: mono, fontSize: 34 }} />
    </div>
  </Cam>
);

const scenes: React.FC<{ dur: number }>[] = [ColdOpen, Title, Speed, Commands, Crash, Montage, Finale];

export const Release: React.FC = () => {
  const { fps } = useVideoConfig();
  return (
    <AbsoluteFill style={{ background: "#000" }}>
      <Space />
      {scenes.map((S, i) => {
        const start = tl.starts[i]!;
        const end = tl.starts[i + 1] ?? tl.total;
        const from = Math.round(start * fps);
        return <Sequence key={i} from={from} durationInFrames={Math.round(end * fps) - from}><S dur={end - start} /></Sequence>;
      })}
      <Impacts />
      <Lens />
      <Audio src={staticFile("audio/mix.wav")} />
    </AbsoluteFill>
  );
};
