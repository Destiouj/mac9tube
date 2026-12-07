# Mac9Tube

Standalone YouTube **M4A audio** and **H.264 MP4 + AAC video** streamer for PowerPC **Mac OS 9.1–9.2.2**.

No proxy, no companion server, and no external root-cert sidecar file required — everything runs natively on Classic Mac OS 9:

- **Native TLS 1.3 + Open Transport** (`mbedTLS` + embedded Mozilla root CA store)
- **Native YouTube Search & Innertube Extractor** (direct `itag 140`/`139` M4A audio and `itag 133`/`134`/`160`/`18` H.264 MP4)
- **DASH-to-QuickTime 6 Rewriter** (`mp4ref.c`): converts YouTube `ftypdash` fragments on the fly into self-contained QuickTime 6 `.mov` files (single-track M4A audio or synchronized 2-track H.264 + AAC video)
- **Offline Save (`Cmd+S`)**: saves the buffered QuickTime 6 `.mov` straight to disk

## Requirements on Mac OS 9
- PowerPC Macintosh running Mac OS 9.1–9.2.2 with Open Transport TCP/IP
- **QuickTime 6.0.3** (plays M4A AAC audio out of the box)
- Optional: **H.264 Classic 1.1** QuickTime component for Video (MP4 + Audio) mode

## Building
- Host parser & MP4 rewriter tests: `./build.sh host`
- Mac OS 9 PowerPC application (requires Retro68): `./build.sh ppc`
