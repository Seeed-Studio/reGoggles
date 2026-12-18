# FAQ

### Tina SDK

The Tina V861 SDK is an external dependency and is not included in this
repository. The required release, manifest commit, and vendor patches are
recorded in `sdk-version.txt`. The setup steps are in
[Build](/start/build-from-source).

### Build output

The image is:

```text
build/tina-v861/out/v861/regoggles/openwrt/v881m3-wb2_linux_regoggles_uart0.img
```

The image targets rv64. Verify the kernel and busybox with `readelf` as
described in
[Build](/start/build-from-source#verify-the-artifact).

### Plaintext HTTP

The current firmware is intended for a trusted local network; see
[Security](/project/security). BLE control traffic is protected by the
paired Bluetooth link.

### 5 GHz Wi-Fi

No. The Wi-Fi radio is 2.4 GHz only. The device cannot join a 5 GHz network or
run a 5 GHz hotspot; connect the device and the client to the same 2.4 GHz
network, or use the USB NCM network.

### Bluetooth transfer

No. The BLE pipe carries control calls and events, but not file transfer or
firmware upload. Use Wi-Fi or USB for those operations.

### Streaming vs capture

Streaming sends camera frames to RTSP or WebRTC viewers without writing them
to storage. Capture records selected tracks into a session directory. See
[Capture](/start/capture-sessions) and [Camera](/guides/camera).

### Offline use

The device API, capture, playback, and local-network workflows do not require
a cloud service. A host application decides when and where to upload or
process recordings.

### Bluetooth limits

Bluetooth carries control calls and state events. `imu.samples` is excluded,
and file transfer or firmware upload must use Wi-Fi or USB.

### Recovery

Use `ota.rollback` to return to the previous main-board slot,
`sys.factory.reset` for a factory reset (inspect the plan first), or
`sys.reboot` with `mode: "efex"` to enter USB flashing mode. The complete
workflow is in [Updates](/guides/ota-and-recovery).

### Docs

The site uses VitePress. Run `npm install` and `npm run build` in `docs/`.
The displayed version comes from `REGOOGLES_VERSION`, and the version list is
in `docs/versions.json`. Release rules are in
[Docs versions](/development/documentation-versioning).

### License

The project is licensed under the Apache License, Version 2.0
(`Apache-2.0`); the full text is in the root `LICENSE` file. Third-party
components and bundled vendor firmware retain their own licenses; see
[License](/project/license) and [Notices](/reference/third-party-notices).
