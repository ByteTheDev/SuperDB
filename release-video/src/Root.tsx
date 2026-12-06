import React from "react";
import { Composition } from "remotion";
import { Release } from "./Release";
import tl from "./timeline.json";

export const RemotionRoot: React.FC = () => (
  <Composition id="Release" component={Release} durationInFrames={Math.round(tl.total * tl.fps)} fps={tl.fps} width={1920} height={1080} />
);
