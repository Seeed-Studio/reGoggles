# LAN peer simulator (bench tool)

Lets the owner see **multiple simulated reGoggles devices** in the console
peers card without extra hardware. Runs on the **jump host** (Linux, sudo,
iproute2, python3) — never on the board. Authoring-only artifact: the script
is not executed by any build or deploy step.

## Files

| File | What it is |
| --- | --- |
| `mdns-sim-responder.py` | Verbatim recovery of the legacy python mDNS responder (`git show 3a1983be^:packages/regoggles-mdns/files/usr/bin/regoggles-mdns`). Do not edit — it is kept byte-identical to the legacy device responder. |
| `sim-peers.sh` | Jump-host launcher: IP aliases + two detached responders, start/stop/status. |

## What it fakes

`sim-peers.sh start [IFACE] [BASE_IP]` (defaults `eth0 192.168.9.201`):

1. `sudo ip addr add BASE_IP/24` and `BASE_IP+1/24` on IFACE (EEXIST tolerated).
2. Two responders, one per alias, SIGHUP-safe detached:

   | Instance (DNS-SD) | Host (A) | SRV port |
   | --- | --- | --- |
   | `reGoggles-sim-a._regoggles._tcp.local` | `sim-a.local` → BASE_IP | 8080 |
   | `reGoggles-sim-b._regoggles._tcp.local` | `sim-b.local` → BASE_IP+1 | 8080 |

Each responder speaks RFC 6762/6763 mDNS + DNS-SD for `_regoggles._tcp.local`:
gratuitous announcements at t=0/1/2 s, PTR/SRV/TXT/A answers to queries,
legacy-unicast support (TTL cap 8 s), goodbye (TTL 0) on SIGTERM. Both bind
UDP 5353 with `SO_REUSEADDR`/`SO_REUSEPORT` — the responder's built-in
coexistence support — and join 224.0.0.251 on their alias IP.

The device side needs no changes: `regoggles-sysd`'s C `mdns_browse()` sends a
QU-bit PTR query (multicast + directed broadcast) and joins SRV target host
against A records, so both sim instances appear in `discovery.list` and the
console peers card after a refresh. Device and jump host must share the same
L2 segment (the aliases must be in the device LAN's /24).

## What it does NOT fake

- **No service behind port 8080.** Discovery only — selecting a sim peer and
  connecting (HTTP/ubus/WebSocket) will fail. There is no simulated regogglesd.
- **No real device identity.** TXT carries `model=reGoggles` and `path=/` only;
  `serial=`/`fw=`/`slot=` come from device files (`/proc/device-tree/serial-number`,
  `/etc/regoggles_version`, `fw_printenv`) that a jump host does not have.
- **No RFC 6762 probing/conflict arbitration** (deterministic names, same
  trade-off as the legacy device responder). Sim labels `sim-a`/`sim-b` cannot
  collide with real devices, whose labels derive from the board serial.

## Limits (read before trusting the peers card)

- **TXT lacks the `ip=` field.** The C sysd responder adds `ip=` to TXT as a
  fast path; this legacy python responder does not. The address is carried by
  the **A records** instead, and the sysd browser resolves it via the
  SRV-target → A join, so the IP column still populates. A TXT-only listener
  would not learn the address.
- **Instances are fixed `sim-a` / `sim-b`** (labels; instance names
  `reGoggles-sim-a` / `reGoggles-sim-b`). Two peers, no more.
- **Legacy IP-refresh behavior:** ~5 s after start, and every 15 s after, the
  responder re-enumerates *all* host IPv4 addresses (`ip -o -4 addr show`) and
  replaces the `--ips` set — verbatim legacy multi-link behavior, deliberately
  not patched. On a jump host both sims then advertise A records for every
  host IP (primary NIC address included), so the console may show the **same
  IP for both rows**. Instance names stay distinct; the IP column is
  informational only.
- If a responder dies right after start, check `/tmp/sim-a.log` /
  `/tmp/sim-b.log` — usual causes: UDP 5353 held by another daemon without
  `SO_REUSEPORT`, or the alias missing from the interface.

## Usage on the jump host

Deliver both files from the repo (placeholders — fill in; the target dir
already exists because the legacy responder lives there):

```sh
scp tools/bench/sim-peers.sh tools/bench/mdns-sim-responder.py \
    <jump-user>@<jump-host>:rg-bench/tools/
```

Then:

```sh
~/rg-bench/tools/sim-peers.sh start            # eth0 192.168.9.201
~/rg-bench/tools/sim-peers.sh start eth0 192.168.9.201
~/rg-bench/tools/sim-peers.sh status           # pids alive + aliases
~/rg-bench/tools/sim-peers.sh stop             # goodbye + remove aliases
```

- Responder selection: `$RESPONDER` env override, else
  `~/rg-bench/tools/regoggles-mdns` (the legacy copy already on the
  jump host), else `mdns-sim-responder.py` next to the script.
- State: `/tmp/sim-peers.pids` (iface/base metadata + one pid per line);
  `stop`/`status` read it, so their IFACE/BASE_IP args are optional.
- Logs: `/tmp/sim-a.log`, `/tmp/sim-b.log` (append; startup banner always,
  packet-level detail only if the responder is run with `-v` manually).
- `stop` sends SIGTERM → each responder emits an mDNS goodbye (TTL 0), so the
  peers age out of the device cache quickly, then deletes both IP aliases.

# Verification tools (bench, 2026-11-24)

| Tool | Runs on | What it proves | Gate |
| --- | --- | --- | --- |
| `tests/api_traverse.py` (repo root `tests/`) | **on the glasses** (`python3 api_traverse.py`) | every object's full method list exists (daemon objects + the gateway-owned ones), cross-checked against the surface the device itself publishes (`api.manifest`); behaviour of each (a Wi-Fi connect is accepted, then reported by event); the one control entry (public `auth.login`, who-am-I `auth.check`, logout, no session REST routes left); byte-stream REST routes; WS | after any daemon change |
| `tests/api_stress.py` (repo root `tests/`) | **on the glasses** (`python3 api_stress.py`) | concurrency (conflicting pairs race: exactly one wins; slow + fast mix; connection cap; event subscribers) and boundaries (paging edges, a wrong type for every declared argument, oversized / deeply nested / non-object bodies); every daemon keeps its pid | after any daemon or gateway change (114 checks) |
| `console-check.js` | workstation (`node`) | console script parses, template compiles with the vendored Vue, every `t('key')` in zh+en | before deploying the debug console (`packages/regoggles-console-debug/files/console.html`) |
| `capture-check.py` (repo root `tools/bench/`, 2026-11-26) | **on the glasses** (`RG_PW=… python3 /tmp/capture-check.py [--keep] [--quick]`) | capture sessions end to end through `/v1/call` + `/v1/events`: argument rejection, audio-only, IMU at the default rate over a live view, stop during bring-up, cold video pacing + audio, media-pipeline killed mid-session → interrupted, gateway restarted mid-session → swept, files (types/kinds/seconds, export of one and several sessions, delete refused), and **every track combination** (all subsets of video0/audio/imu0/imu1, both audio modes, the absent camera-2 track) | capture / track-daemon changes |
| `rgimu.py` (repo root `tools/`) | workstation | `.rgimu` v1 reader: `check` (CRC, seq, gaps, rate, mean accel/gyro) and `csv` (raw and scaled) for the IMU tracks of a pulled session | format changes; after any IMU capture run |
| `audio-check.py` | jump host (`RG_PW` set) | audio plane through `/v1/call`: primitive argument checks, an audio-only capture session (status while recording, double start 409, stop), session download (WAV header honest, mic slots carry signal), traversal rejected, export, play → 501, delete | audiod / capture changes |
| `wq-ota-check.py` | jump host | `ota.wq.status/install/cancel` — non-destructive by default (`--cancel-at`); `--commit` runs a real WQ upgrade through the glasses (the board power-cycles ~20 s after commit and the script waits for it; the running build is read with `rg_build` over the debug serial) | otad WQ changes |
| `cam-cycles.sh` | **on the glasses** (`sh /tmp/cam-cycles.sh [cam] [cycles] [stream\|record]`, default camera-2 / 16 / record) | the camera-recovery scene in plain sh: back-to-back stream or record starts on one camera, every cycle must deliver frames; prints the kernel's TWI timeout count and the bridge driver's error counters before/after, so a run can show zero bus errors | camera-2 start path, bridge firmware / driver, sysd slot code |
| `py32-ota.sh` | **on the glasses** (plain busybox sh, as root: `sh /tmp/py32-ota.sh <status>`, `install <img>`, `stay`, `abort`, `confirm`, `rollback`, `reset`) | the camera-module bridge (PY32) firmware through the kernel driver's sysfs alone — no otad, no Python | driver / firmware changes |
| `py32-ota-check.sh` | **on the glasses** (`sh /tmp/py32-ota-check.sh [rounds-erase] [rounds-activate] [rounds-trial]`, default 10/10/3; stage the test images from `make tests` in `/tmp/py32ota` and the bundled firmware first) | upgrade + failure injection: status, round trip, corrupt image, bundled one-click, cancel, dies-at-boot and dies-at-11 s images roll back, **power cuts inside the install at random moments** (slot-1 rail off/on through the companion), clean install afterwards, glasses reboot mid-install | PY32 firmware, driver, otad py32 changes |
| `samd21-ota-check.sh` | **on the glasses** (`sh /tmp/samd21-ota-check.sh [rounds]`, default 6, as root; uses the firmware package in `/usr/share/regoggles/firmware/samd21.bin`) | the IO-module (SAMD21) upgrade through otad: alternating installs (each takes the inactive slot's image from the package and flips), a package with the two slot images swapped, a bare slot image, a corrupt and a truncated package refused with the module untouched, a cancelled install recovered by the next one, both slots valid in the end; do not unplug the module while it runs | SAMD21 firmware, otad samd21 changes |
| `hotplug-check.py` | **on the glasses** (`python3 /tmp/hotplug-check.py [--cycles N]`, ubus as root) | extension-slot hot-plug without reboot, simulated by switching the slot rails (`sys.module.power off → auto`): slot 1 (camera-2 + the module IMU `imu-1`; the body IMU `imu-0` is on an always-on rail and must keep reading) idle / streaming / recording / live IMU stream, IMU identities by I2C address, slot 2 (ToF) stream + record across the cut (`.rgtof` stays valid), N quick cycles; with camera-1 absent (its cable) the camera-1 checks SKIP and the IMU ones still run | slot / hot-plug changes in sysd, camerad, sensord, tofd |
| `tof-check.py` | jump host (`RG_PW`) | ToF end to end over HTTP: status, streaming + fps, frame.bin, sample events, stop / restart, hz, the capture track (rgtof records), the MIPI seat conflict with camera-2, slot power cycle without reboot, presence agreeing between `tof.status` and `sys.peripherals` | after tofd, the ToF sensor driver or the late registration (patch 0031, sysd modules.c); the boot-without-ToF case is the manual procedure in the bench guide |
| `wifi-switch-check.py` | jump host (Python env, `RG_PW`), **over the USB cable** | the router link and the hotspot switch in one call, both ways: the API answers first then drops the other link (`wifi.disconnected`), and in a real Chromium the debug console's hotspot switch and join and the user console's hotspot button ask first (the prompt says the page drops) then switch; `--open-ssid` names an open network in range for a real router link, without it only an in-flight join is switched | after sysd's wifi.c or any console Wi-Fi change; leaves the unit as found and forgets the network it joined |
| `name-check.sh` | **on the glasses** (`sh /tmp/name-check.sh`, as root; the mDNS side is seen from a second machine with `mdns-check.py`) | the device name (`sys.name` / `sys.name.set`): the hostname follows it, the custom one persists in `/etc/regoggles/device.name`, `""` goes back to the default `reGoggles-<serial8>` without the file, seven invalid names are refused, setting the name in force reports `changed: false`, the original custom name is restored. 18 checks, a few seconds; leaves the name as it found it |
| `stream-cap-check.py` | **on the glasses** (`RG_PW=<root password> python3 /tmp/stream-cap-check.py`; the caller is then not the USB host) | the stream height caps for non-USB callers: one camera under single_max_h (default 0 = not capped), both cameras under dual_max_h (default 720), the second camera capping the first, a start answered 200 with the size in force, 0/0 = no cap, invalid values 400, an impossible cap refusing the start, the caps restored. 15 checks, about a minute; from the USB host (`--host`) the same starts come up uncapped |
| `mdns-check.py` | jump host or any machine that reaches the glasses (`RG_HOST=<board-ip> python3 /tmp/mdns-check.py [expected-name]`, python3 stdlib only) | the glasses' mDNS responder from outside: a legacy (unicast) query answered, PTR / SRV `<instance>.local` / TXT model+fw+ip / A records, the instance equals the expected name, a standard multicast query (port 5353, group joined) answered, the 15 s unsolicited announce carries the same instance, at most 4 datagrams in 17 s (no storm). 8 checks, about 20 s; with the name changed on the glasses first it proves the rename reached mDNS |
| `thermal-check.py` | **on the glasses** (`RG_PW=<root password> python3 /tmp/thermal-check.py`, as root) | the over-temperature policy with the cpu zone's `emul_temp` written by the script (cleared in every exit path; enter/exit and the averaging window shortened for the run, everything restored, no configuration file left behind): levels 1/2/3 with their events and log line, bitrate capped in place, downloads paced, sinks held and the record carrying on, the sinks back by themselves below level 2, the record stopped at level 3, the 409s with `reason: thermal`, capture `auto_resume` continuing and being cancelled, the kernel wall. Refuses to start when the unit is warmer than t1 − hysteresis or already limited | after thermal.c, camerad's thermal paths or the gateway's capture/thermal module; ~2 min, needs the real temperature below 60 °C |
| `record-soak.py` | jump host (`--adb` for the RSS/VENC counters and the manifest check; run it last, it heats the unit) | timed stop, segment cadence, frame timing (stts), RSS, streamed zip CRC, Range/206, the file list growing while the session records | recorder / files changes |
| `stall-check.py` | jump host (`RG_PW` set, `python3 /tmp/stall-check.py --host <board-ip> [--rounds 6]`, about 65 s per round) | back-to-back dual recordings with audio, each followed through the media-pipeline log: ends on time, both cameras deliver in the first 10 s window, every later 10 s window at least 95%, few frames lost at the writer queues, every thumbnail grab under the limit — the steady state must not degrade as the rounds pile up (sealed segments drop their page cache; the start latency and a slow grab at the first seal are the open remainder) | recorder / memory changes, before an image |
| `stall-probe.sh` | **on the glasses** (`sh /tmp/stall-probe.sh [seconds=12]`, as root over ubus) | how long the whole board stands still around a camera start: samples `/proc/uptime` about every 100 ms while nothing runs, during a dual stream start and during two cold dual recording starts; per phase the longest gap between two samples, the gaps over 200 ms and the lowest `MemAvailable` | start-path changes (driver, media-pipeline, memory layout); a regression shows as longer gaps in the `record 1 (fresh)` line |
| `alsa-timing` (built from `alsa-timing.c` with the cross toolchain, `-lasound`) | **on the glasses** (`/tmp/alsa-timing [seconds=20] [period=1024] [periods=8] [rows=40] [stall_at_s=-1] [lag_ms=0] [stall_ms=1500]`; only while nothing records — the capture device is exclusive) | how exact the microphone capture's wall-clock stamps are and how long the capture thread may be late: for every period the jump between media-pipeline's stamp (read time − delay) and a second estimate from the wake time, the spread, the audio clock's rate against `CLOCK_BOOTTIME`, the overruns; `stall_at_s` stops reading once for `stall_ms` (what a loaded system does to the ring), `lag_ms` delays every read (a loaded thread) | the audio capture path (`rec_audio.c`): a forced stall shorter than the buffer must leave one clean jump and no overrun (0.90 s at 16 periods), a longer one exactly one overrun |
| `ble-api.py` | jump host (Python env, BLE adapter, glasses bonded) | the API over the transparent pipe: every read method, paged lists, fragment reassembly, LED / saved-network / record control, the error envelope, garbage, soak, reconnect | BLE bridge or API changes |
| `ble-fulltest.py` | jump host (Python env) | the pipe's wire contract end to end (fragmentation, serial law, dirty drop, reconnect, soak) | BLE bridge changes |
| `ble-att.py` | jump host, **as root** | ATT-level pipe client that bypasses BlueZ (kernel LE link + L2CAP ATT cid 4): own GATT discovery, FF12 notify, FF13 write, fragment reassembly. WIP: ATT connect + MTU exchange work, LE link creation (`hcitool lecc`) is not stable yet | BLE pipe when BlueZ picks the BR/EDR leg |
| WQ-side tools (not in this repo) | workstation with the WQ debug serial (`/dev/ttyACM1`) or the WQ host | WQ repo `tools/rg_serial_bridge.py`: `capture` (decoded log), `cmd rg_build / rg_bt / rg_pair / rg_bttrace …`, `ota-session-v2 --file fota-inner.bin` (debug-serial OTA: 1.19 MB, 0 retries, 21 KiB/s). Source: the private WQ firmware repository | WQ firmware (relay FIFO fix + rg_bttrace live there) |
| `console-e2e.py` | jump host (Python env) | the debug console at `/debug`: real Chromium × real glasses: every control of all 8 tabs, offline recovery, real reboot; recorded known issues print as XFAIL, not failures | console changes; also the firmware-update bar (real negative case; the positive one is a routed `ota.py32.status` answer, no firmware touched) |
| `console-fwupload-check.py` | jump host (`RG_PW`; `python3 /tmp/console-fwupload-check.py /tmp/py32.bin`) | real Chromium × real glasses: the debug console's 「上传本地固件并升级」 on the camera-2 bridge card — pick button + disabled until a file is picked, confirmation names the file and the unused slot, cancel sends nothing, confirm → upload 202, install accepted, done, the unused slot is now active and confirmed, version unchanged, EN labels, zero page errors (writes the same firmware to the other slot) | debug console firmware cards, `/v1/ota/upload`, otad py32 |
| `console-fwbar-check.py` | workstation (python3 with Playwright + chromium) | the console's firmware-update bar offline: real Chromium, the debug console's console.html + vendored Vue, every `/v1/call` answered by the script — shown with name + both versions on every tab, one 升级 per firmware, confirmation first and a cancelled one sends nothing, 忽略 hides until the next login or another firmware comes up, gone when all matches, a module without a bootloader is not offered; 1280 and 390 px, visibility read with getComputedStyle | console.html changes to the bar or the firmware cards |
| `console-verfix-check.py` | jump host (Python env) | the debug console's version card "切回固件版本" (at `/debug`) on real glasses: the button only while `sys.versions` is inconsistent, exactly the inconsistent items listed and ticked, the confirm replaces them and the glasses restart, back online the list is consistent and the button is gone (9 checks; the board must be inconsistent first — a hot-deployed daemon is enough; `--no-reboot` stops before the confirm) | `sys.versions.repair` / console version card changes |
| `mp4-pair-check.py` | jump host (python3, `RG_PW`) | which microphones the MP4 stereo track carries, for seven selections (left = slot 0, right = 1, middle = 2: left + right when both are picked, else the lowest and the highest, one goes to both channels) — short video + audio sessions, the media process's own "L = slot, R = slot" line | media-pipeline mic routing changes |
| `bt-ft-check.sh` | **on the glasses** (`sh /tmp/bt-ft-check.sh [full]`, as root; companion fw 2026121101+) | the companion's Bluetooth factory-test commands through `/usr/sbin/wq_bt_test` (CTRL 0x46): default = read-only (capability bits, help, wake, cap get, ppm read, mac read, btmac read, refused commands; 14 checks); `full` adds the non-signalling BT/BLE transmit and receive sequence at the lowest power and the reboot that closes a factory session (30 checks; from `nonsig on` on the companion's application side stays in factory-test mode until it is restarted, and the glasses restart with it — run the default check again afterwards) | companion factory test, `wq_bt_test` |
| `usb-adb-check.sh` | **on the glasses**, detached (`(sh /tmp/usb-adb-check.sh > /tmp/usb-adb-check.log 2>&1 &)`, as root; about 1 min, re-enumerates USB twice) | the USB port = NCM network + adb (the default), adb switched off and on again: with adb on both functions are linked (ffs.adb and ncm.usb0), adbd runs, the composite identity and class codes are set, usb0 keeps its address, udhcpd runs, the USB host answers pings (its cdc_ncm bound the data interface next to adb); with adb off only NCM is linked, adbd is gone, identity 0525:a4a1, the host still answers; on again over the link that stayed up; no bind error in dmesg; each switch is back online within 30 s. The adb side itself (`adb devices`, `adb shell`, push) and the host's cdc_ncm binding are checked from the host | `usb-mode.sh`, `sys.usb.mode {adb}`, the UDC patches (`patches/bsp/0032` ep3 as interrupt, `0033` no STALL on SET_INTERFACE for interface 2) |
| `calib-check.sh` | **on the glasses**, over USB (`sh /tmp/calib-check.sh [keep]`, as root; about 5 min, the Wi-Fi driver reloads 7 times) | the calibration backup on the calib partition (`regoggles-calib`): a real mount, the boot scripts carry the block; `wifi set` keeps the other power-offset lines and refuses a bad MAC / unknown key / non-number / non-userconfig file; `wifi chip` reads efuse in test mode and leaves it; `wifi burn` stops without the confirmation and its plan lists the frequency calibration; `wifi apply` makes the driver's file the backup byte for byte, `wifi clear` the image default; `bt save` / `restore` / `set` round-trip through the companion; `regoggles-calib boot` leaves its line in dmesg. Restores the backup state from before the run (`keep`: leaves it for a reboot). **Nothing is written to efuse** | `regoggles-calib`, `rc.modules` / `S56calib`, the calib partition layout |
| `bt-check.py` | jump host (`python3 /tmp/bt-check.py [--addr MAC] [--cycles 5] [--soak 20]`, bonded over LE) | unified over-the-air BLE acceptance suite (31 checks): discovery + GATT 0xFF11/FF12/FF13, core reads + multi-KB fragmented replies (`sys.versions`), error envelopes + malformed JSON resilience, pairing window, IMU capture + 409 busy + delete, out-of-band Wi-Fi AP stop/start rescue, FF12 real-time events (`sys.stats` + `input.key.*`) + request/event interleaving, 5× reconnect + event re-subscribe, and 20-call latency soak | every release and any BLE / companion / btd change |

套件的先后：长录像（`record-soak.py`、多轮 `stall-check.py`）放在最后。台架这台连着录 10 分钟双路后温控到 2 级，新开预览流回 409（`reason: thermal`；录像本身继续、码率减半），紧接着跑 `hotplug-check.py` 的起流检查就会因此失败。中间等 `sys.thermal` 回到 level 0（约 50 °C，几分钟）再跑下一项。

Rules and the full route table: `docs/api/conventions.md`; known problems: the GitHub issue tracker;
console: `docs/guides/diagnostics.md`.
