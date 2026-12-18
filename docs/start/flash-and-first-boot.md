# Flash

## Image

Build or obtain the complete image before flashing:

```text
build/tina-v861/out/v861/regoggles/openwrt/v881m3-wb2_linux_regoggles_uart0.img
```

Verify that the image, kernel, and userspace use the `riscv64` and `ELF64` ABI
before flashing. See
[Build](/start/build-from-source#verify-the-artifact).

## Mode

From a booted device, reboot into USB flashing mode with:

```json
{
  "object": "regoggles.system",
  "method": "sys.reboot",
  "args": {"mode": "efex"}
}
```

If the device cannot boot, use the vendor's FEL/FES entry procedure for the
board. The exact recovery sequence is hardware-specific and should be kept in
the manufacturer's recovery documentation.

## Write

Use **OpenixCLI** (`openixcli`), a MIT-licensed CLI/TUI flashing tool for
Allwinner FEL and FES devices: <https://github.com/YuzukiTsuru/OpenixCLI>.
It scans for a device, writes the image partitions, verifies the write, and
can reboot or power off afterwards.

### Linux

Install the release package (`.deb`, `.rpm`, or the tarball) or build it with
Cargo; `libusb-1.0` is required. Then:

```bash
openixcli scan
openixcli flash <path/to/v881m3-wb2_linux_regoggles_uart0.img>
```

Useful options: `--mode full_erase|keep_data|partition`,
`--partitions boot,system`, `--verify true`, and
`--post-action reboot|poweroff`.

### Windows

The upstream release page provides `x86_64-pc-windows-msvc` artifacts — a
ZIP, an MSI installer, and an NSIS setup `.exe`. On Windows the tool uses the
WinUSB backend by default (`--backend winusb`); `--backend libusb` is also
available.

```powershell
openixcli scan
openixcli flash <path\to\v881m3-wb2_linux_regoggles_uart0.img>
```

Wait for the tool to report a successful partition write and boot verification
before disconnecting the device.

## Boot

1. Connect over USB NCM (`192.168.9.1` by default) or the device Wi-Fi.
2. Open the built-in console at `http://<device>/`.
3. Complete the first-run password change.
4. Confirm the device with `sys.info`; set the clock with `sys.time.set` or
   network time before recording if exact wall-clock timestamps are needed.
5. Check baseline health with `sys.health`, `sys.versions`, and
   `sys.peripherals`.

The device has no RTC. Each capture session stores an anchor that maps the
monotonic device clock to wall time.

## Recovery

- Use `ota.rollback` to return to the previous main-board slot when an update
  has not been confirmed.
- Use `sys.factory.reset` with `confirm: true` to erase user data and the
  overlay. Without `confirm`, it returns a plan of what would be erased.
- Use the USB flashing mode above when the device cannot boot normally.

The complete update and recovery workflow is documented under
[Updates](/guides/ota-and-recovery).
