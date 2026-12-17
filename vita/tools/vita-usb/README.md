# Pocket Vita USB Transport

`bun vita/tools/vita-usb.ts` builds `pocket-usb.skprx`, its weak user syscall stub archive (`libPocketVitaUsb_stub_weak.a`), and the computer daemon (`pocket-vita-usbd`) from the C sources in this directory.

## Mechanism

- **Zero VFS hooks.** The kernel driver links public driver stubs (`SceUdcdForDriver`, `SceThreadmgrForDriver`, `SceIofilemgrForDriver`, `SceSysmemForDriver`, `SceCpuForDriver`, `SceSysclibForDriver`, `SceAppMgrForDriver`). It installs no `taiHEN` hooks on `SceIofilemgr` and imports no firmware-specific `SceSysmemForKernel` NIDs. The build checks the linked ELF sections to enforce this boundary.
- **Single-owner Bulk endpoints with bounded waits.** One kernel thread (`PocketUsbThread`) owns Bulk IN (`0x81`) and Bulk OUT (`0x02`) under USB ID `054c:0f01`. Every `ksceKernelWaitEventFlag` and `ksceKernelWaitSema` call passes a microsecond timeout; expired endpoint transfers execute `ksceUdcdReqCancelAll` and drain completion before buffer reuse.
- **Short-packet DMA framing.** Wire packets carry a 24-byte `PocketUsbHdr` (`magic = "PKU1"`) and up to `15 KiB` of payload inside a `16 KiB` DMA buffer (within `SceUdcd`'s `32 KiB` per-request DMA limit). `pocket_usb_wire_size()` pads any 64-byte-multiple frame by 4 bytes so every USB Full-Speed (64B) and Hi-Speed (512B) Bulk transfer ends on a short packet without Zero-Length Packet stalls.
- **Stateless host-driven polling (`libusb-1.0`).** `pocket-vita-usbd` initiates every request/response exchange over `libusb-1.0` and calls `libusb_release_interface` + `libusb_close` on teardown without issuing `libusb_reset_device`. Reconnection across Vita sleep/wake, cable replug, or host daemon restart requires no one-shot attach handshake.
- **Kernel-resident process health and termination.** `PocketUsbThread` tracks user-process heartbeats (`appAlive`, `appPid`) across process exits and serves `PUSB_OP_APP_CTRL` (`kill`) through `ksceAppMgrKillProcess`.
- **Weak user syscalls (`PocketVitaUsbForUser`).** The VPK packages `pocket-usb.skprx`; application startup loads it through `taiLoadStartKernelModuleForUser` without editing `tai/config.txt`. User threads publish status, poll commands, stream payloads from `ux0:/data/pocketjs-dev/usb-payload.bin`, return GXM framebuffer captures, and exchange host-share files through `pocketUsbProxyExchange`.
