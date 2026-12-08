# Mac9Tube

Standalone YouTube **M4A audio** and **H.264 MP4 + AAC video** streamer for PowerPC **Mac OS 9.1–9.2.2**.

No proxy, no companion server, no `127.0.0.1` loopback, and no external root-cert sidecar file required — everything runs natively on Classic Mac OS 9:

- **Native TLS 1.3 + Open Transport** (`mbedTLS` + embedded Mozilla root CA store)
- **Native YouTube Search, Playlists & Innertube Extractor** (direct `itag 140`/`139` M4A audio and `144p`–`720p` H.264 MP4, including progressive 360p `itag 18` and 2-track DASH)
- **Embedded Recordilla Media Engine** (`RecPlayer`): native MP4/DASH demuxer, sliding-window HTTP range streamer, `FAAD2` fixed-point AAC decoder, `h264bsd` + optional `AVCDecLib` (G4 AltiVec) H.264 decoder, and interrupt-driven Mac OS 9 Sound Manager PCM output — zero QuickTime 6 required
- **Interactive Embedded Player & Fullscreen**: scrub bar with instant keyframe/segment seeking, Play/Pause (`Space`), `Left`/`Right` 10s seek, volume controls, `Cmd+F`/`Esc` fullscreen, and `Auto-Next` playlist playback
- **Optional QuickTime 6 Fallback + Offline Save (`Cmd+S`)**: uncheck `Options > Use Recordilla Player` to use the legacy QuickTime 6 `.mov` rewriter (`mp4ref.c`) and save `.mov` files to disk

## Requirements on Mac OS 9
- PowerPC Macintosh running Mac OS 9.1–9.2.2 with Open Transport TCP/IP
- Optional: `AVCDecLib` in `System Folder:Extensions` for G4 AltiVec / Main & High profile H.264 acceleration (built-in `h264bsd` works out of the box with zero extensions)
- Optional: **QuickTime 6.0.3** (only needed if you disable `Use Recordilla Player`)

## Standalone Player
Looking for a standalone system player for local MP4/M4A files and URLs without YouTube UI? See **[Recordilla](https://github.com/Destiouj/recordilla)**.

## Building
- Host unit tests: `./build.sh host`
- Mac OS 9 PowerPC application (requires Retro68): `./build.sh ppc`
