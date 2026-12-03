# moss-orb-badge Web Frontend

Self-contained mobile-first web pages embedded (gzipped) into `firmware/components/orb_web/`:

- `index.html` — Electronic Frame media uploader & client-side ORBM encoder (supports HEIC/JPEG/PNG/GIF/MP4/MOV, optional circular framing/pan/zoom, 5 decorative borders, saturation tuning, Adaptive vs Highest quality modes, FX metadata, and progress/token-authenticated upload).
- `notes.html` — Meeting notes mobile Markdown reader & `.md` downloader (`/notes/<id>` and `/notes/<id>.md`).

## Third-Party / Open-Source Licenses

- `OrbGifDecoder` (inlined in `web/index.html`): **MIT License** (Copyright (c) 2026 moss-orb-badge contributors).
- Zero external CDN dependencies; works offline on the device's local Wi-Fi / hotspot AP.

## Local Development

```sh
python3 tools/web-dev/server.py --port 8787 --token orb-dev-2026
```

Uploaded ORBM files are validated (header + frame index + IEEE CRC32) and written atomically to `sim/data/media/current.orbm`.
