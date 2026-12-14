# Voice Stack 5.0

**Voice Stack is a native push-to-talk voice input method for Linux desktops.** It captures audio through PipeWire, streams it to a cloud ASR session, and delivers recognized text into any Fcitx 5 text field as preedit and commit events.

[中文说明](README.zh-CN.md)

## Why Voice Stack

- **Native input-method integration.** The Fcitx 5 addon owns the hotkey, target-window validation, preedit and commit path, so text lands in the focused field instead of going through clipboard paste by default.
- **Built for repeated push-to-talk.** Three ASR handles are kept warm in a slot pool. Releasing and pressing the key again quickly can start the next utterance on a different slot while the previous tail is still finishing; ordered delivery prevents older results from overtaking newer ones.
- **Streaming by design.** Partial snapshots update the preedit while the user speaks, and the final transcript is committed once the session tail closes.
- **Local audio path, cloud recognition.** PipeWire capture, resampling, pre-roll and VAD gating run locally. The recognition model is fixed to `Qwen-Audio-3.1-ASR-Flash-Message` over DashScope WebSocket.
- **Desktop-native packaging.** Qt Quick capsule UI, a graphical settings app, systemd user service, autostart/watchdog support, keyring-backed API key storage and a Debian package.

## Current status

Alpha release (`alpha13`). The main target is Deepin 25 / DDE on X11, where the full Fcitx 5 end-to-end path has been exercised on real hardware. Wayland support depends on compositor capabilities and falls back to clipboard delivery when direct injection is unavailable. Treat this as an engineering preview, not a production IME yet.

## Screenshots

| Voice input | Voice service |
| --- | --- |
| ![Voice input settings](docs/screenshots/settings-voice-input.png) | ![Voice service settings](docs/screenshots/settings-voice-service.png) |
| **System** | **About** |
| ![System settings](docs/screenshots/settings-system.png) | ![About settings](docs/screenshots/settings-about.png) |

The settings app uses a four-page sidebar, row-based forms, inline hotkey and
API key editing, and a fixed save bar. The screenshots were last refreshed from
`5.0.0-alpha13-7` at 840×720 on 2026-12-12; alpha13-8 through alpha13-10 focused
on session ownership, delivery ordering, diagnostics and packaging, so these
settings layouts remain visually unchanged.

## Architecture

```text
Fcitx 5 addon
  │  hotkey, target window, preedit / commit
  ▼
voice-ui (Qt)
  ├─ SessionCore / control thread
  ├─ PipeWire capture ──► 16 kHz mono ring ──► pre-roll + VAD
  ├─ ASR slot pool (3 handles) ──► DashScope WebSocket
  └─ Qt Quick capsule + Settings
```

Audio capture, the ASR session pool, and text delivery are separated so that a slow recognition result cannot block the UI and a new utterance does not reuse a session that is still draining. See `docs/design/` for the rapid re-press and slot-pool design notes.

## Build from source

Tested on Deepin 25 with Qt 6.8, Fcitx 5, PipeWire, and Rust 1.90.

```bash
export PATH=$HOME/.cargo/bin:$PATH
export RUSTUP_HOME=$HOME/.rustup
export CARGO_HOME=$HOME/.cargo
export RUSTUP_TOOLCHAIN=1.90-x86_64-unknown-linux-gnu

cd src/asr
CARGO_TARGET_DIR=target/abi4 cargo build --release --features abi-v4

cd ../capture
cargo build --release
ln -sf libqwen_capture.so target/release/libqwen_capture.so.4

cd ../..
./debian/build.sh
dpkg-buildpackage -b -us -uc
```

The resulting package is written to the parent directory of the repository. Install it with:

```bash
sudo dpkg -i ../voice-stack_*.deb
```

Runtime dependencies include Fcitx 5, PipeWire, Qt 6, and `libsecret` for keyring storage. The package carries its own ONNX Runtime build for VAD.

## First run

1. Open **Voice Stack Settings** from the application menu, or run `voice-stack-settings`.
2. Enter a DashScope API key. It is stored in the system keyring when available, otherwise in a `0600` local file.
3. Set the recording hotkey (default `F8`) and the settings hotkey (default `Ctrl+Alt+V`).
4. Start or restart the user service:

```bash
systemctl --user restart voice-stack-ui.service
```

5. Focus a text field that uses Fcitx 5, hold the recording hotkey, speak, and release.

The settings page also shows the installed package version and links to this repository.

## Recognition model

The product uses one fixed model, `Qwen-Audio-3.1-ASR-Flash-Message`, through the DashScope WebSocket endpoint. There is no endpoint or model switcher in the UI. An API key is required; it is never bundled into the package or committed to the repository.

## Repository layout

```text
src/asr/        cloud ASR session core (C ABI + Rust)
src/capture/    PipeWire capture, resampling, ring buffer, VAD feed
src/ui/         Fcitx 5 addon, capsule UI, settings, tray
debian/         Debian packaging
docs/           architecture, contracts, product notes and reports
tools/          probes, simulation matrix, benchmarks
tests/data/     fixed audio corpus
licenses/       third-party notices
```

## Documentation

Most design documents are currently written in Chinese:

- Product overview: `docs/product/voice-stack-5.0.md`
- ASR module: `docs/modules/asr.md`
- UI module: `docs/modules/ui.md`
- Capture contract: `docs/contracts/capture.md`
- Packaging: `docs/reference/deb-packaging.md`
- Architecture decisions: `docs/adr/`

## License

See `licenses/NOTICE` for the component-level license index. Third-party components, including Silero VAD weights, libfvad, soxr and ONNX Runtime, retain their original licenses and notices.
