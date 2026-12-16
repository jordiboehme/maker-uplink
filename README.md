<p align="center"><img src="web/assets/img/mark.svg" width="96" alt=""></p>
<h1 align="center">Maker Uplink</h1>
<p align="center">Every machine has its home. It doesn't have to be next to your computer.</p>
<p align="center">
  <a href="https://uplink.flatcraft.diy">Install</a> ·
  <a href="#parts-list">Parts list</a> ·
  <a href="https://flatcraft.diy">FlatCraft</a> ·
  <a href="https://github.com/jordiboehme/maker-uplink/releases">Releases</a>
</p>
<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/licence-GPL--3.0-blue" alt="Licence: GPL-3.0"></a>
  <img src="https://img.shields.io/badge/status-early-orange" alt="Status: early">
  <a href="https://ko-fi.com/V7V31T6CL9"><img src="https://img.shields.io/badge/Ko--fi-support-FF5E5B" alt="Support on Ko-fi"></a>
</p>

> "...the way I like to arrange my tools is what I call first-order retrievability, and I don't have to move anything out of the way to get to a mission-critical tool..."
>
> - [Adam Savage](https://thestrangeloop.com/transcript-savage.html)

First-order retrievability means: the tool you need is right there, nothing is in the way. A cutting plotter makes that hard. It works best near the mats, the vinyl and some free space, but the USB cable wants it next to the computer.

Maker Uplink is first-order retrievability over Wi-Fi. It's a small ESP32 board that plugs into your cutting plotter and will let [FlatCraft](https://flatcraft.diy) cut from any room. The machine stays, the job travels.

> **It can't cut yet.** The firmware does Wi-Fi setup, Home Assistant and updates today. The connection to the plotter comes next. The first machine will be the Silhouette Cameo 2.

## What's in the firmware today

This is fresh: it builds, but it hasn't run on a real board yet.

- **Install from the browser:** open [uplink.flatcraft.diy](https://uplink.flatcraft.diy), plug in the board and click install. No tools needed.
- **Wi-Fi setup:** right after the install in the browser, or later with your phone on the box's own Wi-Fi "Maker Uplink Setup".
- **Home Assistant:** the box shows up on its own (it's built on [ESPHome](https://esphome.io)).
- **Updates:** the box looks for a new version and you decide when to install it.

## What's planned

- Send jobs from FlatCraft to the plotter over Wi-Fi.
- Keep the running step in the box, so closing the laptop doesn't ruin a cut.
- Start, pause and stop with real buttons.
- Record what another program sends to a machine. That helps to support more machines.
- An enclosure to print yourself.

## Parts list

Please wait with ordering if you only want to cut: the box can't do that yet. The parts below are the plan. We haven't tested this exact cable and board with a plotter.

| Part | What to look for | Where |
|---|---|---|
| Main board | ESP32-S3-N16R8 with **two** USB-C ports, 16 MB flash and 8 MB PSRAM | [Amazon.de, pack of 2](https://www.amazon.de/dp/B0D1CBV999?tag=liinpi-21) (ad) |
| Cable to the plotter | USB-C to USB-B, USB 2.0, short (0.5 m is plenty) | [Amazon.de, 0.5 m](https://www.amazon.de/dp/B09YHGRHD7?tag=liinpi-21) (ad) |
| Power | Any good USB charger with 5 V and at least 1 A, plus a USB-C **data** cable (you need the data lines for the install) | You probably have one |
| Recorder board (optional, later) | Seeed Studio XIAO ESP32-S3, the version without camera is enough | [The Pi Hut](https://thepihut.com/products/seeed-studio-xiao-esp32s3) |
| Enclosure | STL files for 3D printing are planned | Not there yet |

Links marked with (ad) are affiliate links: if you buy through them I earn a bit, which supports the project. It's not more expensive for you. As an Amazon Associate I earn from qualifying purchases.

## Install

1. Plug the board into your computer. It has two ports: use the one marked COM or UART.
2. Open [uplink.flatcraft.diy](https://uplink.flatcraft.diy) in Chrome, Edge or Firefox.
3. Pick your board, click install and enter your Wi-Fi.

The light breathes white while the box has no Wi-Fi. It turns green for a moment when it's connected.

Your Wi-Fi details stay on the box. They are never part of the firmware you download here.

## Good to know

- While the box has no Wi-Fi, its setup Wi-Fi is open. Anybody close to it could connect the box to another network. They can't upload firmware there: the box refuses that.
- The connection to Home Assistant has no encryption until Home Assistant or you set a key on the box. Keep the box in a network you trust.

## Build it yourself

You need Python 3.12 or newer.

```sh
pip install -r requirements.txt
scripts/build.sh esp32-s3-n16r8 0.0.0-dev build
```

You find two files in `build/`: `factory` for a new board and `ota` for an update.

| Folder | What's inside |
|---|---|
| `boards/` | One file per board |
| `firmware/` | What all boards have in common |
| `components/maker_uplink/` | The ESPHome component |
| `web/` | The installer page |
| `core/` | The box's protocol core. It builds and runs on a computer, and CI tests the Rust client against it. |

Do you want to support another board? Add a file in `boards/` and an entry in `boards/boards.json`. Every change gets a test build for all boards.

## Licence

The firmware is [GPL-3.0](LICENSE), because it's built on ESPHome. The protocol ([`docs/protocol.md`](docs/protocol.md) and its test vectors) and the client crate ([`client/`](client/)) are MIT OR Apache-2.0. The installer page ships [ESP Web Tools](https://github.com/esphome/esp-web-tools) (Apache-2.0), [IBM Plex](web/assets/fonts/OFL.txt) (OFL-1.1) and [Lucide](web/assets/icons/LICENSE) icons (ISC).

Maker Uplink is not connected to Silhouette America. Silhouette and Cameo are their trademarks.
