# fe70

A volunteer search for a rectangle tiled by the gun polyomino B(1.2^3.1^3), live at https://fe70.org. A
small server (meant for a Raspberry Pi behind a Cloudflare Tunnel) hands out work; a desktop app runs it
(enter a name, press Start) and reports back. The work is rectangle sizes (CP-SAT border and full
searches), half-strip widths (a depth that cannot be filled rules out every rectangle with that side),
fill-forever checks, and exact width decisions (`native/exact_width.cpp`: follows every filling of a
width's half-strip row by row as one automaton until it dies, tiles a rectangle or repeats). Tilings
reported as possible are verified by the server.

## Setup

```sh
uv sync --extra client --extra server
```

Create `.env` (git-ignored) with `TILINGVOL_SUBMIT_KEY=<64 hex digits>` and
`TILINGVOL_SERVER_URL=<server address>`.

## Usage

- Server (locally): `uv run uvicorn --factory tilingvol.server.app:create_app --host 127.0.0.1 --port 8000`
- App from source: `uv run python -m tilingvol.client`
- Build the app for this OS: `uv run python scripts/build_client.py` (output in `dist/`; needs a C++20
  compiler for the exact width program in `native/`: the Xcode command line tools on macOS, MinGW-w64 on
  Windows, `g++` elsewhere)
- Publish a signed release (self-update): `uv run python scripts/release.py`, see `deploy/PI_SETUP.md` step 7
- Tests: `uv run pytest`
- Raspberry Pi deployment and hardening: `deploy/PI_SETUP.md`

### macOS

The build produces `dist/fe70.app` (a normal app bundle, ad-hoc signed). Run it with `open dist/fe70.app`
or copy it to `/Applications`. Settings, logs, pictures and exact checkpoints live in `~/.fe70`.

- Install the command line tools once: `xcode-select --install`. The build uses Apple clang (the system
  `g++` is a link to it); Homebrew GCC is not needed and is avoided because it would link a libstdc++ that
  other Macs do not have.
- The build uses PyInstaller's onedir mode for the bundle (it deprecates onefile `.app`s). The native
  exact-width program is inside `Contents/Frameworks/exact_width` and targets macOS 11.0, like the app.
- The prebuilt app is Apple Silicon (arm64). PyInstaller cannot cross-compile: build on an Intel Mac for an
  Intel build.
- The app is not notarized. If macOS blocks it after a download, use System Settings → Privacy & Security
  → Open Anyway, or clear the quarantine flag:
  `xattr -dr com.apple.quarantine /Applications/fe70.app`.
- macOS updates are manual: the app shows the download link when a new version is available. Download the
  `fe70-<version>-macos.zip`, unzip it and replace the old `fe70.app`. (An `.app` bundle cannot swap itself
  while it is running, so the Windows/Linux self-replace path is not used.)

## License

MIT, see `LICENSE`.
