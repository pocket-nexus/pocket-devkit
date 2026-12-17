---
name: pocket-devkit
description: Operate Pocket Devkit (pocket-nexus/pocket-devkit, title P25BFE5E2) for wired PS Vita development over pocket-usb (054c:0f01) — start the libusb-1.0 host daemon, inspect device status and battery/memory telemetry, push JS/PAK bundles, hot-swap native SELF builds into A/B slots, capture 960x544 GXM framebuffers, recover wedged processes with kernel kill/reset, and exchange host-share files through PocketVitaUsbForUser syscalls.
---

# Pocket Devkit (PS Vita)

## Overview

**Pocket Devkit (`dev.pocket-nexus.devkit`, title `P25BFE5E2`) is the wired development container for PocketJS and native GXM programs on physical PlayStation Vita hardware.** Every VPK embeds `pocket-usb.skprx`; application startup loads the module through `taiLoadStartKernelModuleForUser` (HENkaku unsafe homebrew) without modifying `tai/config.txt`.

**The transport uses zero VFS hooks.** One kernel thread (`PocketUsbThread`) owns Bulk IN (`0x81`) and Bulk OUT (`0x02`) under USB ID **`054c:0f01`** with bounded microsecond timeouts, short-packet `PKU1` DMA framing (`<= 16 KiB`), and `ksceUdcdReqCancelAll` endpoint recovery. User processes talk to the driver through `PocketVitaUsbForUser` weak syscalls; the computer runs `pocket-vita-usbd` over `libusb-1.0`.

## Standard workflow

Run commands from the `pocket-devkit` repository root:

```sh
# Terminal 1: keep the USB transport daemon running (detached across agent turns)
bun run vita serve

# Terminal 2: inspect, push, replace, or capture
bun run vita status
bun run vita push                                        # compile and hot-swap JS/PAK guest
bun run vita watch                                       # rebuild and push on source edits
bun run vita capture --out .pocket-build/validation/vita-usb/run/frame.png
```

- **`serve` holds the `vita:usb:transport` device lease**; other CLI commands acquire `vita:usb` (`vendor/pocketjs/tools/device-lease.ts`). Run `serve` as a long-lived background daemon rather than restarting it per command.
- **`pocket-vita-usbd` polls the Bulk endpoints without an attach-only handshake** and releases the interface without calling `libusb_reset_device`. Unplugging/replugging the USB cable, waking the Vita, or restarting `serve` reconnects without reopening the bubble.
- **Keep per-run captures, logs, and JSON receipts in `.pocket-build/validation/vita-usb/<run>/`**, outside tracked files.

## Native SELF hot-swap (`P25BFE5E2`)

Build external or custom Rust/`sceGxm` programs against the installed container's title (`P25BFE5E2`) and link `libPocketVitaUsb_stub_weak.a` from `prepareVitaUsb()`:

```sh
bun run vita build --config ../my-app/pocket.host.config.ts --title P25BFE5E2
bun run vita native --runtime dist/vita/my-app-main.runtime.json --title P25BFE5E2
```

- **`native` stages the candidate into the inactive `pocket-dev-a.self` or `pocket-dev-b.self` slot** under `ux0:/app/P25BFE5E2/`, verifies its read-back checksum, releases the `app0:` mount, and launches the slot via `sceAppMgrLoadExec`. The installed `eboot.bin` remains untouched as the recovery build when reopening the LiveArea bubble.
- **`native` rejects a build whose `nativeBuild` identity matches the running process.** Mint a new `nativeBuild` ID when rebuilding so `status.json` distinguishes the replacement process.
- **`native` reports success after a live status receipt names the new `nativeBuild`, shows completed frames (`frame > 0`), and carries an empty `error` field.**

## Recovery and process control

| Command | Mechanism |
| --- | --- |
| `bun run vita reload` | Recreates the active QuickJS realm, core, and GPU resources on the render thread |
| `bun run vita reset` | Calls `sceAppMgrLoadExec("app0:/eboot.bin")` (falls back to the USB worker thread after 1.5 s if the render thread is blocked) |
| `bun run vita kill` | Sends `PUSB_OP_APP_CTRL` to `pocket-usb.skprx`, which terminates the user process via `ksceAppMgrKillProcess` even when all user threads are deadlocked |
| `L + R + SELECT` | Opens the on-device developer menu (`Cross` reload, `Square` capture, `Triangle` embedded guest, `Circle` close) |

## Host-share file proxy (`CHAN_PROXY`)

Custom native guests running inside `P25BFE5E2` can stream assets or read host control files from `.pocket-build/vita-usb/share/` via `pocketUsbProxyExchange(op, relPath, offset, maxLen, ...)` without mounting `host0:`:

- **`PUSB_PROXY_STAT` (`0`) / `PUSB_PROXY_READ` (`1`)**: stream cooked assets from `<share>/` to `ux0:/data/` in `14 KiB` chunks for local caching.
- **`PUSB_PROXY_WRITE` (`2`) / `PUSB_PROXY_REMOVE` (`4`)**: write small receipts or retire host files within `<share>/` (`..` path traversal is rejected by `pocket-vita-usbd`).

## Hardware and VitaShell coexistence

- **Stop `bun run vita serve` before entering VitaShell USB mass-storage mode**; `054c:0f01` owns `SceUdcd` while `pocket-usb.skprx` is active, whereas VitaShell FTP (`ftp://<vita-ip>:1337`) works over Wi-Fi at any time without disturbing USB.
- **First-time VPK installation**: copy `dist/vita/devkit-main.vpk` via `bun run vita install --mount /Volumes/PSV` (VitaShell USB mode) or `curl -T dist/vita/devkit-main.vpk ftp://<vita-ip>:1337/ux0:/data/pocketjs-dev/devkit-main.vpk`, install the VPK in VitaShell, and launch **Pocket Devkit** from LiveArea.
- **Framebuffer alpha**: `sceGxm` render targets can leave alpha bytes at `0`; `capture` forces alpha to `255` when encoding PNGs.
- **Telemetry**: `status.json` includes 1 Hz `telemetry` (`batteryPercent`, `charging`, `batteryTempCentiC`, `freeMemoryBytes.{user,cdram,phycont}`) and 120-frame `frameTiming` (`advance`, `gpuWait`, `render`, `frame` in microseconds), plus `ux0:/data/pocketjs-dev/P25BFE5E2/health.json` every 5 seconds.
