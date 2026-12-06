# SuperDB 2.2 release trailer

Remotion project (from the cinematic-release-video template). Numbers on screen come from the
benchmark and `kill -9` runs in the 2.2.0 release notes.

```
bun install
bun run audio      # music bed (scripts/score.mjs) + earshot SFX mixed on the timeline (scripts/sfx.mjs)
bun run render     # out/release.mp4, 1920x1080 @ 60fps, 35 s
```

- SFX in `public/audio/sfx/` were generated with [earshot](https://github.com/Leonxlnx/earshot)
  (`earshot make "<description>" -o file.wav`); cue times are in `scripts/sfx.mjs`, scene times in `src/timeline.json`.
- Fonts (Archivo, JetBrains Mono; SIL OFL) are bundled in `public/fonts`, so rendering needs no network.
- If the renderer cannot download a browser, pass `--browser-executable=<chrome-headless-shell>`.
