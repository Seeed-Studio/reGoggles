"""System report: every version on the device in one place — what a user
sends with a problem.

`versions()` is sys.versions (sysd): the image build, every regoggles
package as opkg knows it, what each service says is running, and the
kernel modules, with one `consistent` verdict. `text()` lays that out with
the device state. The support bundle ships both (system-info.txt,
versions.json); GET /v1/system/report downloads the text alone.
"""
from __future__ import annotations

import time


def versions(gateway) -> dict:
    try:
        return gateway.call("regoggles.system", "sys.versions", {}) or {}
    except Exception as e:          # a wedged sysd must not sink the report
        return {"error": str(e)[:120]}


def _state(gateway) -> dict:
    def call(obj, method, args=None):
        try:
            return gateway.call(obj, method, args or {})
        except Exception as e:
            return {"error": str(e)[:120]}
    return {"sys.info": call("regoggles.system", "sys.info"),
            "wifi.status": call("regoggles.network.wifi", "wifi.status"),
            "bt.status": call("regoggles.bt", "bt.status"),
            "ota.status": call("regoggles.ota", "ota.status"),
            "camera.status": call("regoggles.camera", "camera.status"),
            "sys.modules": call("regoggles.system", "sys.modules"),
            "sys.temp": call("regoggles.system", "sys.temp"),
            "sys.thermal": call("regoggles.system", "sys.thermal")}


def text(gateway, v=None) -> str:
    """The report; pass `v` (an already fetched versions()) to avoid a second
    sys.versions round trip (the bundle ships both)."""
    if v is None:
        v = versions(gateway)
    st = _state(gateway)
    info = st["sys.info"] if isinstance(st["sys.info"], dict) else {}
    wifi = st["wifi.status"] if isinstance(st["wifi.status"], dict) else {}
    bt = st["bt.status"] if isinstance(st["bt.status"], dict) else {}
    ota = st["ota.status"] if isinstance(st["ota.status"], dict) else {}
    cam = st["camera.status"] if isinstance(st["camera.status"], dict) else {}
    mods = st["sys.modules"] if isinstance(st["sys.modules"], dict) else {}
    temp = st["sys.temp"] if isinstance(st["sys.temp"], dict) else {}
    thermal = st["sys.thermal"] if isinstance(st["sys.thermal"], dict) else {}

    out = []
    img = v.get("image", {}) if isinstance(v, dict) else {}
    ok = v.get("consistent") if isinstance(v, dict) else None
    out.append("reGoggles system report / 系统信息")
    out.append("generated: %s   uptime: %s s   slot: %s   kernel: %s" % (
        time.strftime("%Y-%m-%d %H:%M:%S"), info.get("uptime_s", "?"),
        info.get("slot", v.get("slot", "?")), v.get("kernel", "?")))
    out.append("serial: %s   model: %s   cpu: %s" % (
        info.get("serial", "?"), info.get("model", "?"), temp.get("cpu", temp.get("soc", "?"))))
    out.append("")
    out.append("image: version %s   build %s   commit %s%s   branch %s" % (
        img.get("version", "?"), img.get("build", "?"), img.get("commit", "?"),
        " (dirty)" if img.get("dirty") else "", img.get("branch", "?")))
    comp = v.get("companion") if isinstance(v, dict) else None
    if comp:
        out.append("companion (WQ): fw %s   proto %s%s" % (
            comp.get("fw"), comp.get("proto"),
            "   image ships %s — update available (ota.wq.install with the bundled image)"
            % comp.get("bundled_fw") if comp.get("update_available") else ""))
    p3 = v.get("py32") if isinstance(v, dict) else None
    if p3:
        out.append("camera-2 bridge (PY32): fw %s   build %s%s%s" % (
            p3.get("fw"), p3.get("build"), "   on trial" if p3.get("trial") else "",
            "   image ships %s — update available (ota.py32.install with the bundled image)"
            % p3.get("bundled_fw") if p3.get("update_available") else ""))
    out.append("consistent: %s" % ("yes" if ok else "NO — see problems") if ok is not None
               else "consistent: unknown (sys.versions unavailable: %s)" % v.get("error"))
    if isinstance(v, dict) and v.get("problems"):
        for p in v["problems"]:
            out.append("  PROBLEM: %s" % p)
    out.append("")
    out.append("services (package version | running version/build | match):")
    for s in (v.get("services", []) if isinstance(v, dict) else []):
        running = ("%s / %s" % (s.get("running_version"), s.get("running_build"))) if s.get("running") else "-"
        out.append("  %-22s %-14s | %-34s | %s" % (
            s.get("name"), s.get("package_version", "not installed"), running,
            "ok" if s.get("match") else "MISMATCH"))
    out.append("")
    out.append("kernel modules (loaded | file | image | match):")
    for m in (v.get("modules", []) if isinstance(v, dict) else []):
        out.append("  %-22s %-26s %-26s %-26s %s" % (
            m.get("name"), m.get("loaded") or "-", m.get("file") or "-", m.get("image") or "?",
            "ok" if m.get("match") else "MISMATCH"))
    out.append("")
    out.append("installed packages (opkg):")
    pk = (v.get("packages", []) if isinstance(v, dict) else [])
    out.append("  " + ", ".join("%s %s" % (p.get("name"), p.get("version")) for p in pk)
               if pk else "  (no opkg database on this image)")
    out.append("")
    out.append("wifi: mode %s   ssid %s   ip %s   rssi %s" % (
        wifi.get("mode", "?"), wifi.get("ssid") or "-", wifi.get("ip") or "-", wifi.get("rssi", "?")))
    out.append("bluetooth: name %s   mac %s   paired %s   adv %s   conn %s" % (
        bt.get("name", "?"), bt.get("mac", "?"), bt.get("paired", "?"),
        bt.get("adv", "?"), bt.get("conn_state", "?")))
    out.append("ota: state %s   slot %s   bootcount %s   confirmed %s" % (
        ota.get("state", "?"), ota.get("slot", "?"), ota.get("bootcount", "?"),
        "yes" if ota.get("boot_confirmed") else "no"))
    cams = cam.get("cams") if isinstance(cam.get("cams"), list) else []
    def cam_line(i, c):
        if not c.get("active"):
            return "cam%d stopped" % c.get("id", i)
        return "cam%d streaming%s" % (c.get("id", i), ", frames %s" % c["frames"] if "frames" in c else "")
    out.append("camera: " + ("; ".join(cam_line(i, c) for i, c in enumerate(cams)) if cams else "-"))
    slots = mods.get("slots") if isinstance(mods.get("slots"), list) else []
    out.append("extension slots: " + "; ".join(
        "slot%d %s power %s" % (s.get("id", i), s.get("status", "?"), "on" if s.get("power") else "off")
        for i, s in enumerate(slots)) if slots else "extension slots: -")
    temp_lines = ", ".join("%s %.1f" % (k, val) for k, val in temp.items()
                          if isinstance(val, (int, float)) and k != "epoch_ms")
    if temp_lines:
        out.append("temperature: %s" % temp_lines)
    if thermal.get("level") is not None:
        th = thermal.get("thresholds") or {}
        lim = thermal.get("limits") or {}
        kern = thermal.get("kernel") or {}
        out.append("thermal: level %s (%s) since %s s, cpu %s C   thresholds %s/%s/%s   "
                   "limits bitrate %s, txpower_dbm %s, down_bytes_per_s %s   "
                   "kernel wall: throttle %s, poweroff %s%s" % (
                       thermal.get("level"), thermal.get("name"), thermal.get("since_s"),
                       thermal.get("temp_c"), th.get("t1"), th.get("t2"), th.get("t3"),
                       lim.get("bitrate") or "-", lim.get("txpower_dbm") or "-",
                       lim.get("down_bytes_per_s") or "-", kern.get("throttle_c"),
                       kern.get("critical_c"), "" if kern.get("synced") else " (NOT applied)"))
    return "\n".join(out) + "\n"
