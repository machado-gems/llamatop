<h1 align="center">🦙 llamatop</h1>

<p align="center">
  <b>A btop-style live monitor for <a href="https://ollama.com">Ollama</a>.</b><br>
  One tiny C file. Zero dependencies. See what's loaded, where it's running, and what's installed, at a glance.
</p>

<p align="center">
  <img alt="License: MIT" src="https://img.shields.io/badge/license-MIT-blue.svg">
  <img alt="Language: C" src="https://img.shields.io/badge/language-C-555555.svg?logo=c&logoColor=white">
  <img alt="Platforms: macOS | Linux" src="https://img.shields.io/badge/platform-macOS%20%7C%20Linux-lightgrey.svg">
  <img alt="Dependencies: none" src="https://img.shields.io/badge/dependencies-none-brightgreen.svg">
</p>

<p align="center">
  <img src="docs/screenshot.png" alt="llamatop running in a terminal: system gauges, latency graph, running models and installed models" width="900">
</p>

---

## Why llamatop?

`ollama ps` and `ollama list` are great, but you have to keep re-running them. **llamatop** puts both on one live screen, like `top` does for processes:

- 🟢 **What's loaded right now**, how much memory it uses, whether it's on the **GPU or spilling onto the CPU**, and how long until it unloads.
- 📦 **Everything you have installed**, with size bars, parameters, quantization and age. Loaded models light up green.
- 📈 **Live API latency graph** so you can tell at a glance if your server is healthy.
- ⚡ **Instant to start, light to run.** It's a single C file that talks to Ollama's HTTP API directly. No `ollama` binary, no `curl`, no Python, no runtime.

## Features

| | |
|---|---|
| **Running models** (`ollama ps`) | size, VRAM, GPU/CPU split bar, context length, parameters, quantization, unload countdown |
| **Installed models** (`ollama list`) | size bars, parameters, quantization, family, modified time, `● loaded` marker, scrollbar |
| **System gauges** | loaded memory vs. your RAM, GPU offload %, total disk used by models |
| **Latency graph** | rolling history of API response time with now / avg / max |
| **btop-style UI** | rounded boxes, truecolor gradients, flicker-free diff rendering, 256-colour fallback |
| **Responsive** | adapts to your terminal size and drops columns gracefully on narrow windows |
| **Remote-friendly** | point it at any Ollama host with `--host` or `$OLLAMA_HOST` |
| **Offline-aware** | shows a clear OFFLINE banner and reconnects automatically when Ollama comes back |

## Install

You need a C compiler (`cc`, `gcc` or `clang`) and `make`. Both are preinstalled on most Linux distros, and macOS gets them with `xcode-select --install`.

```bash
git clone https://github.com/machado-gems/llamatop.git
cd llamatop
make
./llamatop
```

To install it system-wide so you can just type `llamatop` anywhere:

```bash
sudo make install          # installs to /usr/local/bin
# sudo make uninstall      # to remove it again
```

Prefer a different location? `make install PREFIX=$HOME/.local`

## Usage

```bash
llamatop                                 # monitor Ollama on 127.0.0.1:11434
llamatop --host 192.168.1.50:11434       # monitor another machine
llamatop --interval 500                  # refresh every 500 ms
OLLAMA_HOST=gpu-box:11434 llamatop       # same thing via the environment
```

| Option | Description |
|---|---|
| `--host HOST[:PORT]` | Ollama address. Defaults to `$OLLAMA_HOST`, then `127.0.0.1:11434` |
| `--interval MS` | Refresh interval. Snaps to 250, 500, 1000, 2000 or 5000 ms (default 1000) |
| `-h`, `--help` | Show help |

### Keys

| Key | Action |
|---|---|
| `q` | **Quit** |
| `r` | Refresh now |
| `↑` `↓` / `j` `k` | Scroll the installed models list |
| `PgUp` `PgDn` | Scroll 10 at a time |
| `g` / `G` | Jump to top / bottom |
| `+` / `-` | Refresh faster / slower |

## Reading the screen

| Panel | What it tells you |
|---|---|
| **header** | Online/offline status, server address, Ollama version, ping, clock |
| **system** | `memory` is loaded model size vs. system RAM. `gpu` is the share of loaded models held in VRAM. `disk` is total size of installed models |
| **latency** | Response time of `GET /api/ps` over time. Spikes usually mean the server is busy loading or generating |
| **running** | Models in memory right now. The **PROCESSOR** bar shows the split: green is GPU, orange is CPU. A model that doesn't fully fit in VRAM shows a partial bar, which is the first sign of slowdowns |
| **installed** | Everything on disk. Loaded models are highlighted green with a `● loaded` tag |

> **Tip:** on Apple Silicon the GPU shares unified memory with the CPU, so loaded models normally show `100% GPU`.

## How it works

llamatop opens a plain TCP connection to Ollama and polls three endpoints:

| Endpoint | Used for |
|---|---|
| `GET /api/ps` | running models (and the latency graph) |
| `GET /api/tags` | installed models |
| `GET /api/version` | version in the header |

The responses are parsed with a small built-in JSON scanner, drawn into an off-screen cell buffer, and only the changed rows are written to the terminal. That's why it's smooth and light on CPU. The whole program is a single file of about 900 lines, so it's easy to read and hack on.

## Troubleshooting

**The screen says OFFLINE.** Ollama isn't reachable at that address. Start it with `ollama serve`, or pass the right address with `--host`. llamatop keeps retrying and recovers on its own.

**Colours look wrong or washed out.** Your terminal may not support 24-bit colour (macOS Terminal.app, for example). Run `LLAMATOP_256=1 llamatop` to use the 256-colour palette.

**"terminal too small".** llamatop needs at least 60×16. The system and latency panels appear when the terminal is 30 rows or taller.

**Windows.** llamatop uses POSIX terminal APIs, so run it inside WSL.

**Remote Ollama over HTTPS.** Only plain `http://` is supported. Point llamatop at a port reachable over HTTP, or use an SSH tunnel: `ssh -L 11434:127.0.0.1:11434 user@host`.

## Contributing

Issues and pull requests are welcome. Ideas that would make good first contributions:

- [ ] Per-model GPU and CPU process stats
- [ ] A `--once` mode that prints one snapshot for scripts
- [ ] Optional sort order for the installed list
- [ ] HTTPS and auth-header support for reverse-proxied servers

The code is a single file, `llamatop.c`. Build with warnings on (the default `make` already does) and keep it dependency-free.

## License

[MIT](LICENSE)
