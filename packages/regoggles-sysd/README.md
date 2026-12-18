# regoggles-sysd — system service

Single-threaded uloop daemon owning five ubus objects:

- `regoggles.system` (sysd.c, versions.c): sys.info / versions / temp / health / peripherals / leds / led /
  config / time.set / ssh / reboot / poweroff, factory.reset (plan unless
  {confirm:true}; erases user data and, at the next boot, the rootfs
  overlay — self-installed ipks and replaced files go back to the image's;
  the root password returns to the factory value; firmware, calibration
  and the hotspot config stay; admin-only), sys.versions (image build vs
  opkg packages vs running daemons vs kernel modules → `consistent`).
  No RTC on the board: the
  clock anchor on UDISK (`epoch_ms/uptime_ms/boot_seq`) restores the clock
  at boot within one save interval (10 min); a daemon restart adopts the
  running clock.
- `regoggles.network.wifi` (wifi.c): status / radio / scan / sta.* / ap.*.
  Direct process management (no netifd): `iw`, wpa_supplicant + udhcpc for
  STA, hostapd via ap-boot.sh for AP, saved networks in
  /mnt/UDISK/regoggles-wifi.conf (the store survives a reflash).
- `regoggles.auth` (auth.c): shadow-backed login/logout/check,
  password.set {user, old, new} (the old password is the authority), SSH
  key management. Roles: admin (root) > operator (any other account) >
  viewer (tokens file); viewer is allowlisted to exact read methods,
  keys and factory reset are admin-only. At start it tightens
  /etc/shadow to 0600 and the tokens dir to 0700 (the rootfs ships 0664).
- `regoggles.bt` (bt.c): bt.status / bt.pairing.open {window_s?} (0 closes) /
  bt.devices.forget {confirm} (admin-only) — the pairing window on the WQ7036
  companion, through the wq7036 driver's sysfs `bt_pair_window`
  (`/sys/bus/serial/drivers/wq7036/*/`): open = accepting new pairings,
  auto = open because nothing is paired yet. A request is one UART round
  trip in the driver (ms; 0.8 s timeout → 502 when the WQ is silent).
- `regoggles.discovery` (mdns.c): mDNS browse / known / forget; the
  browse runs in a forked child (3 s), the reply is deferred until it exits.
- `regoggles.network.wifi` scan model (wifi.c): wifi.scan answers
  {accepted} and forks `iw scan`; wifi.scan.results answers the cached list
  at once (age_s / scanning); wifi.scan.done carries the fresh list.
- health.c: the ok/warn/crit machine for cpu_temp, cpu and mem (polled every
  3 s; a level is entered two polls past its threshold and left three polls
  back inside threshold minus hysteresis; `sys.health` event on change only;
  thresholds from /etc/regoggles/health.conf while that file exists).

Nothing in the event loop sleeps. Every `/v1/call` needs `auth.check` from
this loop, so a blocking method here freezes the whole API. The Wi-Fi
launch is therefore a timer state machine (`link_work` in wifi.c):
AP-down → interface settle → supplicant spawn (detached) → association →
lease. Methods answer `{accepted:true}` within ~30 ms; the outcome is an
event — `wifi.connected {ssid,ip,bssid,rssi}` or
`wifi.connect_failed {ssid,error}` (then it falls back to the saved
networks). One retry with a radio reset covers the AIC8800's wedged scan
engine. An explicit join stores its profile only once it associates.

Legacy deltas: -lcrypt on the link line (glibc rootfs; the legacy tree
was musl where crypt lives in libc), +uboot-envtools dependency for
active-slot reporting.
