#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = ["mcp>=2,<3", "pydantic>=2"]
# ///
"""reGoggles MCP server: the glasses' HTTP API as MCP tools over stdio (see README.md)."""
from __future__ import annotations

import argparse
import base64
import inspect
import json
import keyword
import os
import sys
import tempfile
import threading
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Annotated, Any, Optional

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "packages" / "regoggles" / "src"))

from mcp.server.mcpserver import MCPServer  # noqa: E402
from mcp.server.mcpserver.exceptions import ToolError  # noqa: E402
from mcp.types import ImageContent, TextContent, ToolAnnotations  # noqa: E402
from pydantic import Field  # noqa: E402

from regoggles.client import Client  # noqa: E402
from regoggles.ubus_wire import UbusError  # noqa: E402

READ, WRITE, DESTRUCTIVE = "read", "write", "destructive"

# method: (kind, description, {argument: description}); the argument types come
# from the device's api.manifest, a method missing here is still exposed (write,
# generic text)
METHODS: dict[str, tuple[str, str, dict[str, str]]] = {
    "audio.status": (READ, "Audio engine: mode, the running recording or playback, the microphones, the volume.", {}),
    "audio.record.start": (WRITE, "Record the microphones to audio.wav in an existing session directory (the audio-track primitive; capture_start is the usual way to record).",
        {"dir": "An existing session directory on the glasses", "enc": "true: one noise-reduced channel from the companion; false (default): the raw microphones",
         "mics": "Microphone ids to record: 0 left, 1 right, 2 middle; default all three", "gain_db": "Recording gain in dB, -30..30, default 0"}),
    "audio.record.stop": (WRITE, "Stop the running microphone recording.", {}),
    "audio.play": (WRITE, "Play a WAV through the speakers: a music-library file by name, or a session's audio.wav by session id.",
        {"name": "File name in the music library", "id": "Session id whose audio.wav is played"}),
    "audio.play.stop": (WRITE, "Stop playback.", {}),
    "audio.play.pause": (WRITE, "Pause playback.", {}),
    "audio.play.resume": (WRITE, "Resume a paused playback.", {}),
    "audio.list": (READ, "The music library: WAV files the glasses can play.", {}),
    "audio.delete": (DESTRUCTIVE, "Delete a file from the music library.", {"name": "File name", "id": "Session id, for a session's audio.wav"}),
    "audio.enc.get": (READ, "The companion's noise-reduction (ENC) preset and module switches.", {}),
    "audio.enc.set": (WRITE, "Set the noise-reduction preset or single module switches.",
        {"preset": "off, vendor, balanced, custom or factory_reset", "modules": "Switches to change, e.g. {\"agc\": true}: dmnr, agc, aec, rnn, anr, mcra",
         "save": "true to keep it across reboots (default: memory only)"}),
    "audio.tone": (WRITE, "Play or stop one of the built-in notification tones.", {"action": "play or stop", "id": "Tone id 0-11, default 0"}),
    "audio.volume.get": (READ, "Playback volumes (music, voice, tone) in dB.", {}),
    "audio.volume.set": (WRITE, "Set playback volumes in dB (-96..-12); give at least one.",
        {"music_db": "Music volume", "voice_db": "Call volume", "tone_db": "Tone volume"}),

    "bt.status": (READ, "Bluetooth: pairing window, link state, peer, battery level, address.", {}),
    "bt.pairing.open": (WRITE, "Open the pairing window for new devices.", {"window_s": "Seconds, 1-255 (default 120); 0 closes it"}),
    "bt.devices.forget": (DESTRUCTIVE, "Forget every paired device and revoke their tokens.", {"confirm": "true to run it; without it the device only returns the plan"}),
    "bt.adv": (WRITE, "Switch Bluetooth advertising on or off (user intent: the companion will not raise it again by itself).", {"on": "true or false"}),
    "bt.classic_visibility": (WRITE, "Classic Bluetooth (the phone-as-headset link) visibility.", {"mode": "off, connectable (reconnect only) or discoverable"}),
    "bt.name.set": (WRITE, "Set the Bluetooth name (1-20 printable ASCII characters, kept across reboots).", {"name": "New name"}),
    "bt.name.reset": (WRITE, "Restore the factory Bluetooth name.", {}),
    "bt.battery.set": (WRITE, "Set the battery level phones see over BLE (the glasses have no battery; default 0).", {"level": "0-100"}),
    "bt.battery.get": (READ, "The battery level phones see over BLE.", {}),

    "camera.list": (READ, "The cameras: id, present, streaming, flip, and the modes each supports.", {}),
    "camera.status": (READ, "Live view and recording state: sessions, per-camera stream parameters, RTSP/WebRTC URLs.", {}),
    "camera.flip.set": (WRITE, "Mirror or flip a camera's image (takes effect at the next stream start, kept across reboots).",
        {"cam": "0 or 1", "hflip": "Mirror left-right", "vflip": "Flip upside-down"}),
    "camera.stream.start": (WRITE, "Start a live video stream (RTSP, plus WebRTC when requested).",
        {"cam": "One camera: 0 or 1", "cams": "Both cameras: [0, 1]", "name": "RTSP path name of the stream",
         "main": "Stream parameters {w, h, fps, bitrate}; default the camera's first mode at 4 Mbps",
         "sinks": "[\"rtsp\"] (default) or [\"rtsp\", \"webrtc\"]", "pass": "RTSP digest password for the stream", "sub": "A second, smaller stream; not supported yet (501)"}),
    "camera.stream.stop": (WRITE, "Stop one camera's stream, or every stream when cam is not given.", {"cam": "0 or 1"}),
    "camera.record.start": (WRITE, "Record video to MP4 files in an existing session directory (the video-track primitive; capture_start is the usual way to record).",
        {"cam": "One camera: 0 or 1", "cams": "Both cameras: [0, 1]", "dir": "An existing session directory on the glasses",
         "segment_s": "Seconds per file", "audio": "\"mp4\": the two side microphones into every MP4; \"wav\": four raw channels as a separate file",
         "mics": "Microphone ids: 0 left, 1 right, 2 middle", "gain_db": "Recording gain in dB, -30..30", "main": "Stream parameters {w, h, fps, bitrate}"}),
    "camera.record.stop": (WRITE, "End the recording; a stream taken before it resumes.", {}),
    "camera.photo.capture": (WRITE, "Take one full-resolution JPEG photo and return it as an image (works during a live view or a recording without interrupting them).",
        {"cam": "0 (built-in, default) or 1 (external module)", "quality": "10-99, default 85", "dir": "Session directory to store it in; default a new session"}),
    "camera.led": (WRITE, "Query or set whether using the camera drives the white indicator LED.",
        {"auto": "true or false; omit to query"}),

    "capture.start": (WRITE, "Start a capture session (the usual way to record): video, audio, IMU and ToF tracks into one session directory. Returns at once with the session id; poll capture_status until state is closed.",
        {"types": "Non-empty list: \"video0\" (built-in camera), \"video1\" (external module), \"audio\", \"imu0\", \"imu1\", \"tof\" (video1 and tof cannot share a session)",
         "segment_s": "Seconds per video file; 0 = one file. Default 60", "duration_s": "Seconds to record, then stop by itself; 0 = until capture_stop. Default 0",
         "imu_odr": "IMU sample rate in Hz, 1-960. Default 120",
         "audio_mode": "\"mp4\": the two side microphones into every MP4; \"wav\": four raw channels as a separate file",
         "enc": "Audio-only session: true = one noise-reduced channel, false = the three raw microphones",
         "audio_mics": "Microphone ids: 0 left, 1 right, 2 middle. Default all three", "audio_gain_db": "Recording gain in dB, -30..30",
         "video": "Video parameters {w, h, fps, bitrate}", "tof_hz": "ToF frame rate 1-60. Default 30",
         "tof_arrays": "\"depth\", \"depth+amp\" (default) or \"all\"", "auto_resume": "true: continue as a new session once the thermal policy released the device"}),
    "capture.stop": (WRITE, "Stop the running capture session.", {}),
    "capture.status": (READ, "The capture session: state (starting, recording, closed, interrupted), files written so far, errors.", {}),

    "discovery.list": (READ, "reGoggles devices seen on the network right now (takes about 3 seconds).", {}),
    "discovery.known": (READ, "reGoggles devices seen since boot.", {}),
    "discovery.forget": (WRITE, "Forget one device from the list of known devices.", {"instance": "Instance name as listed"}),

    "input.acquire.focus": (WRITE, "Put a client on top of the key focus stack, so the glasses' keys go to it.", {"id": "Client id", "key_mask": "Bitmask of the key ids to take"}),
    "input.release.focus": (WRITE, "Remove a client from the key focus stack.", {"id": "Client id"}),
    "input.get.focus": (READ, "Who holds the key focus now.", {}),
    "input.inject": (WRITE, "Inject one key event, dispatched like a real key press.", {"type": "\"key\"", "id": "Key code", "action": "press, release or tap"}),
    "input.keymap.get": (READ, "The key table: key code to action.", {}),
    "input.keymap.set": (WRITE, "Replace the key table.", {"keymap": "{key code: action}"}),
    "input.stats": (READ, "Key event and wake-up counters.", {}),

    "io.status": (READ, "The IO extension module (SAMD21): present, firmware, GPIO, PWM, the downstream I2C bus.", {}),
    "io.selfcheck": (READ, "Protocol-level self check of the IO module (reads its registers directly, not through the driver).", {}),
    "io.gpio.get": (READ, "The module's 8 GPIO lines: direction mask and live levels.", {}),
    "io.gpio.set": (WRITE, "Drive the module's GPIO lines: one line, a mask, or all eight.",
        {"line": "Line number 0-7", "value": "Output level for that line: 0 or 1", "dir": "8-bit direction mask (1 = output), all lines", "out": "8-bit output mask, all lines"}),
    "io.pwm.get": (READ, "The module's 4 PWM outputs.", {}),
    "io.pwm.set": (WRITE, "Set a PWM duty cycle.", {"idx": "Output 0-3; omit for all four", "duty": "0-255"}),
    "io.adc.read": (READ, "The module's 4 ADC inputs (raw and millivolts).", {}),
    "io.i2c.scan": (WRITE, "Scan the module's downstream I2C bus (about 2 seconds, async).", {}),
    "io.i2c.scan.results": (READ, "The addresses found by the last downstream I2C scan.", {}),
    "io.bmp280.read": (READ, "Read a BMP280/BME280 sensor on the module (address 0x77).", {}),
    "io.irq.get": (READ, "The module's interrupt aggregation: edge masks, pending sources, counters.", {}),
    "io.irq.set": (WRITE, "Configure the interrupt aggregation.",
        {"enabled": "1 to enable, 0 to disable", "rise": "8-bit mask of lines interrupting on a rising edge", "fall": "8-bit mask of lines interrupting on a falling edge"}),
    "io.irq.clear": (WRITE, "Clear pending interrupt sources.", {"mask": "8-bit mask; default all"}),
    "io.irq.fire": (WRITE, "Raise interrupt sources by hand (tests the forwarding chain without a signal).", {"mask": "8-bit mask"}),
    "io.irq.reset": (WRITE, "Clear every pending source and counter of the interrupt aggregation.", {}),

    "wifi.status": (READ, "Wi-Fi: mode (sta, ap, none), ssid, ip, rssi, whether the radio is on.", {}),
    "wifi.scan": (READ, "Start a Wi-Fi scan (5-15 seconds, async); read wifi_scan_results afterwards.", {}),
    "wifi.scan.results": (READ, "The networks found by the last Wi-Fi scan.", {}),
    "wifi.sta.connect": (WRITE, "Join a network (closes the hotspot first if it is running). The caller's own link may change.",
        {"ssid": "Network name", "psk": "Passphrase", "band": "Band", "secure": "Security type"}),
    "wifi.sta.disconnect": (WRITE, "Disconnect from the network.", {}),
    "wifi.radio": (DESTRUCTIVE, "Switch the Wi-Fi radio; off drops every Wi-Fi link until it is back.",
        {"on": "true or false; omit to query", "restore_s": "Seconds until the radio comes back by itself, 5-3600"}),
    "wifi.sta.list": (READ, "The saved networks.", {}),
    "wifi.sta.save": (WRITE, "Save a network.", {"ssid": "Network name", "psk": "Passphrase", "band": "Band", "secure": "Security type"}),
    "wifi.sta.forget": (DESTRUCTIVE, "Forget a saved network.", {"ssid": "Network name"}),
    "wifi.sta.restore": (WRITE, "Connect to the saved networks (closes the hotspot first if it is running).", {}),
    "wifi.ap.start": (WRITE, "Start the hotspot (the glasses switch to it even while joined to a router).",
        {"ssid": "Hotspot name; omitted values reuse the stored ones", "psk": "Passphrase", "band": "Band"}),
    "wifi.ap.stop": (WRITE, "Stop the hotspot.", {}),

    "ota.status": (READ, "The board's A/B update state: slot, boot count, whether this boot was confirmed.", {}),
    "ota.list.local": (READ, "Update packages uploaded to the glasses and ready to install.", {}),
    "ota.install.local": (DESTRUCTIVE, "Install an uploaded board update package; a reboot switches to it.",
        {"path": "Package path on the glasses", "force": "true to install the same build again", "target": "Install target"}),
    "ota.cancel": (WRITE, "Cancel a running install.", {"install_id": "The install id from ota_status"}),
    "ota.rollback": (DESTRUCTIVE, "Boot the other slot from now on.", {}),
    "ota.py32.status": (READ, "The camera-module bridge (PY32): versions, slots, whether the bundled firmware differs.", {}),
    "ota.py32.install": (DESTRUCTIVE, "Install a camera-module bridge firmware.", {"path": "Firmware path on the glasses, or the bundled one"}),
    "ota.py32.rollback": (DESTRUCTIVE, "Make the camera-module bridge boot its other slot.", {}),
    "ota.wq.status": (READ, "The companion (WQ7036): firmware, link, install state.", {}),
    "ota.wq.install": (DESTRUCTIVE, "Install a companion firmware; the glasses power-cycle about a minute later.",
        {"path": "Firmware path on the glasses, or the bundled one"}),
    "ota.samd21.status": (READ, "The IO extension module (SAMD21): firmware, slots, whether the bundled firmware differs.", {}),
    "ota.samd21.install": (DESTRUCTIVE, "Install an IO-module firmware package.", {"path": "Package path on the glasses, or the bundled one"}),

    "sensor.list": (READ, "The IMUs: id, type, maximum rate.", {}),
    "sensor.imu.read": (READ, "Read one IMU sample: acceleration in g, rotation in degrees per second.",
        {"id": "0 (body) or 1 (camera module)", "axes": "Axes to include"}),
    "sensor.stream.start": (WRITE, "A high-rate IMU stream on a local socket, for programs running on the glasses.",
        {"id": "IMU id", "odr_hz": "Sample rate in Hz", "duration": "Seconds"}),
    "sensor.stream.stop": (WRITE, "Stop a high-rate IMU stream.", {"session_id": "Session id"}),
    "sensor.record.start": (WRITE, "Record one IMU to an .rgimu file (the IMU-track primitive).",
        {"id": "IMU id", "odr_hz": "Sample rate in Hz", "dir": "An existing session directory"}),
    "sensor.record.stop": (WRITE, "Stop an IMU recording.", {"id": "IMU id"}),
    "sensor.record.status": (READ, "The running IMU recordings.", {}),
    "sensor.calib.status": (READ, "An IMU's calibration state.", {"id": "IMU id"}),
    "sensor.calib.apply": (DESTRUCTIVE, "Apply calibration parameters to an IMU.", {"id": "IMU id", "params": "Calibration parameters"}),
    "sensor.sync.status": (READ, "Per IMU: present, timestamps locked to the boot clock, camera-frame sync switches.", {}),
    "sensor.sync.config": (WRITE, "Switch an IMU's camera-frame sync.", {"id": "IMU id", "den": "Data-enable switch", "int_en": "Interrupt switch"}),
    "sensor.live.start": (WRITE, "Send an IMU's live samples as events (about every 100 ms).", {"id": "IMU id, default 0", "odr": "Rate, default 240"}),
    "sensor.live.stop": (WRITE, "Stop the live IMU samples.", {"id": "IMU id; omit for all"}),

    "sys.info": (READ, "The device: model, serial, firmware version and build, slot, uptime, clock state.", {}),
    "sys.versions": (READ, "Image, kernel and every service's version, and whether the running ones match the image.", {}),
    "sys.versions.repair": (DESTRUCTIVE, "Replace the services judged inconsistent with the image's own files, then reboot.",
        {"names": "Only these items", "confirm": "true to run it; without it only the plan is returned"}),
    "sys.name": (READ, "The device name (the mDNS instance name and the hostname follow it).", {}),
    "sys.name.set": (WRITE, "Set the device name; the mDNS instance name and the hostname change with it.",
        {"name": "1-63 characters: letters, digits, hyphens (not leading or trailing); empty string = back to the default"}),
    "sys.stream": (READ, "The stream height caps for clients not on the USB cable: dual_max_h (both cameras streaming, default 720) and single_max_h (one camera, default 0 = no cap).", {}),
    "sys.stream.set": (WRITE, "Set the stream height caps for Wi-Fi/Bluetooth clients (a stream start is still answered, the stream comes up under the cap).",
        {"dual_max_h": "0 (no cap) or 240-2160", "single_max_h": "0 (no cap) or 240-2160"}),
    "sys.peripherals": (READ, "Every peripheral and module: present or not.", {}),
    "sys.temp": (READ, "Temperatures (cpu, camera, companion) and the thermal thresholds.", {}),
    "sys.config": (DESTRUCTIVE, "Write one runtime configuration entry (kept until reboot).", {"key": "Entry name", "val": "Value"}),
    "sys.time.set": (WRITE, "Set the clock.", {"epoch_ms": "Milliseconds since 1970; omit to use the network time"}),
    "sys.reboot": (DESTRUCTIVE, "Reboot the glasses.", {"mode": "normal (default) or efex (USB flashing mode)"}),
    "sys.ssh": (DESTRUCTIVE, "Query, enable or disable SSH.", {"enabled": "true or false; omit to query"}),
    "sys.led.set": (WRITE, "Set an indicator LED.",
        {"state": "on, off, blink, heartbeat or auto (the system's own pattern)", "name": "regoggles:green (default) or wq:white", "brightness": "0-255"}),
    "sys.led.list": (READ, "The indicator LEDs: state, mode, brightness.", {}),
    "sys.led.config": (WRITE, "Query or set the LEDs' default brightness.", {"green": "0-255", "white": "0-255"}),
    "sys.health": (READ, "Health level and its items: cpu temperature, cpu load, memory.", {}),
    "sys.thermal": (READ, "The thermal policy: level 0-3, zone temperatures, thresholds, the limits in force.", {}),
    "sys.thermal.set": (DESTRUCTIVE, "Change the thermal policy: thresholds, entry and exit times, the limits, or switch it off.",
        {"enabled": "false switches the policy off", "t1": "Level 1 threshold in degrees C", "t2": "Level 2 threshold", "t3": "Level 3 threshold",
         "hysteresis": "Degrees", "enter_s": "Seconds above a threshold before entering the level", "exit_s": "Seconds below before leaving it",
         "avg_s": "Seconds of readings averaged for levels 1-3 (default 30)",
         "bitrate": "Bitrate cap in Mbps", "txpower_dbm": "Wi-Fi transmit power cap", "down_bytes_per_s": "Download rate cap"}),
    "sys.poweroff": (DESTRUCTIVE, "Shut the glasses down.", {}),
    "sys.factory.reset": (DESTRUCTIVE, "Erase the user data and settings and restore the factory state, then reboot.",
        {"confirm": "true to run it; without it only the plan is returned", "keep_wifi": "true to keep the saved Wi-Fi networks", "reboot": "false to leave the reboot to the caller"}),
    "sys.modules": (READ, "The two extension slots: whether a module is seated and powered.", {}),
    "sys.module.power": (WRITE, "Control one extension slot's power.",
        {"slot": "1 or 2", "action": "off, on or auto (back to the companion's judgement)"}),
    "sys.usb.mode": (DESTRUCTIVE, "Query the USB port (an NCM network with adb next to it) or switch adb on or off; switching drops a link that runs over it.",
        {"adb": "true or false: adb next to the network (on by default)", "ip": "The glasses' USB network address", "host_ip": "The computer's USB network address"}),
    "sys.stats": (READ, "One snapshot: cpu, temperature, load, memory, storage, network, uptime.", {}),

    "tof.status": (READ, "The ToF depth sensor: present, streaming, frame rate, the nearest zone seen.", {}),
    "tof.start": (WRITE, "Start the ToF depth stream (the external camera cannot stream at the same time).",
        {"hz": "Frame rate 1-60, default 30", "sample_hz": "Rate of the tof sample events, default 5"}),
    "tof.stop": (WRITE, "Stop the ToF depth stream.", {}),
    "tof.flip.set": (WRITE, "Mirror or flip the depth zones (for a mounted upside-down module).", {"hflip": "Mirror", "vflip": "Flip"}),
    "tof.record.start": (WRITE, "Record ToF depth frames to tof.rgtof in an existing session directory (starts the stream if needed).",
        {"dir": "An existing session directory", "arrays": "depth, depth+amp (default) or all", "hz": "Frame rate 1-60"}),
    "tof.record.stop": (WRITE, "Stop the ToF recording.", {}),
    "tof.record.status": (READ, "The running ToF recording.", {}),

    "files.list": (READ, "The sessions on the glasses (newest first) with their files; limit and offset page through them.",
        {"limit": "Entries per page", "offset": "Entries to skip"}),
    "files.storage": (READ, "Storage: total, free, the reserve below which capture_start refuses.", {}),
    "files.delete": (DESTRUCTIVE, "Delete one session with all its files.", {"id": "Session id"}),
    "files.purge": (DESTRUCTIVE, "Delete finished sessions, oldest first; give at least one condition.",
        {"older_than_s": "Only sessions older than this", "keep_free_mb": "Free at least this much", "all": "Delete every finished session"}),

    "log.list": (READ, "The log files on the glasses.", {}),
    "log.tail": (READ, "The last lines of a log.", {"name": "Log name as listed by log_list", "lines": "Number of lines, default 100, at most 1000"}),

    "api.manifest": (READ, "The device's whole API: every object, method and argument type.", {}),
}

# account and key management stay with the person at the keyboard; bt.events
# only works on the Bluetooth pipe
HIDDEN = ("auth.", "bt.events")

PY_TYPES = {"string": str, "bool": bool, "int": int, "array": list, "object": dict}

INSTRUCTIONS = """These tools call one reGoggles device (smart glasses with two cameras, microphones, IMUs, an optional ToF and IO module). Every result is the device's own JSON reply.

Recording: capture_start returns at once (accepted) with the session id; poll capture_status until state is "closed"; files_list shows the sessions and their files; files_download saves a file to this computer. Photos: camera_photo_capture returns the JPEG as an image.

Typical refusals: 404 = the module is absent, 409 = busy (already recording, thermal level 3), 501 = not supported on this unit. sys_thermal and sys_temp tell whether the device is hot.

Tools that reboot, erase, install firmware or switch a link off only describe what they would do, unless the server was started with --allow-destructive."""


def env_secret() -> Optional[str]:
    pw = os.environ.get("REGOGGLES_PW")
    if pw:
        return pw
    for path in (os.environ.get("REGOGGLES_PW_FILE"), os.path.expanduser("~/.regoggles_pw")):
        if not path:
            continue
        try:
            with open(path, encoding="utf-8") as f:
                line = f.readline().strip()
            if line:
                return line
        except OSError:
            continue
    return None


class Device:
    def __init__(self, host: str, port: int, user: str, secret: Optional[str], token: Optional[str]) -> None:
        self.user = user
        self.secret = secret
        self.owns_session = False
        self.token = token or ""
        self.client = Client(host=host, port=port, token=token, timeout=60)
        self.lock = threading.Lock()

    def connect(self) -> dict:
        if self.secret:
            return self.login()
        who = self.client.call("regoggles.auth", "auth.check", {})
        self.user = who.get("user", self.user)
        return who

    def login(self) -> dict:
        session = self.client.login(self.user, self.secret)
        self.token = session.get("token", "")
        self.owns_session = True
        return session

    def call(self, obj: str, method: str, args: Optional[dict] = None) -> dict:
        used = self.token
        try:
            return self.client.call(obj, method, args)
        except UbusError as e:
            if getattr(e, "http", 0) != 401 or not self.secret:
                raise
            with self.lock:
                if self.token == used:
                    self.login()
            return self.client.call(obj, method, args)

    def logout(self) -> None:
        if self.owns_session and self.token:
            try:
                self.client.call("regoggles.auth", "auth.logout", {"token": self.token})
            except Exception:
                pass


class Server:
    def __init__(self, device: Device, manifest: dict, objects: set[str], allow_destructive: bool, dry_run: bool,
                 images: bool, max_result_kb: int) -> None:
        self.device = device
        self.manifest = manifest
        self.objects = objects
        self.allow_destructive = allow_destructive
        self.dry_run = dry_run
        self.images = images
        self.max_result = max_result_kb * 1024
        self.mcp = MCPServer(name="regoggles", version="1.0", instructions=INSTRUCTIONS)

    def exposed(self, manifest: dict) -> list[tuple[str, str]]:
        """(object, method) pairs the account may call, in manifest order."""
        api = manifest.get("api", {}).get("objects", {})
        cand = [(obj, m) for obj, methods in api.items() for m in methods
                if m.split(".")[0] in self.objects and not m.startswith(HIDDEN)]
        with ThreadPoolExecutor(6) as pool:
            allowed = list(pool.map(lambda om: self.allowed(*om), cand))
        return [om for om, ok in zip(cand, allowed) if ok]

    def allowed(self, obj: str, method: str) -> bool:
        try:
            # with the token in the arguments the device answers the per-method
            # verdict (without one the gateway only says who the caller is)
            reply = self.device.call("regoggles.auth", "auth.check",
                                     {"token": self.device.token, "method": f"{obj}.{method}"})
            return reply.get("allowed") is True
        except UbusError:
            return False

    def build(self, methods: list[tuple[str, str]]) -> None:
        names: set[str] = set()
        for obj, method in methods:
            name = method.replace(".", "_")
            if name in names:
                name = obj.split(".", 1)[1].replace(".", "_")
            names.add(name)
            self.add_tool(obj, method, name)

    def add_tool(self, obj: str, method: str, name: str) -> None:
        kind, desc, arg_docs = METHODS.get(method, (WRITE, f"regoggles.{obj} method {method}.", {}))
        args = self.manifest["api"]["objects"][obj][method]
        params = []
        back = {}  # tool argument name -> the device's, for names Python cannot take (pass)
        for arg, typ in args.items():
            pname = arg if arg.isidentifier() and not keyword.iskeyword(arg) else arg + "_"
            back[pname] = arg
            doc = arg_docs.get(arg)
            ann = Annotated[PY_TYPES.get(typ, Any), Field(description=doc)] if doc else PY_TYPES.get(typ, Any)
            params.append(inspect.Parameter(pname, inspect.Parameter.KEYWORD_ONLY, default=None, annotation=ann))

        def run(**kwargs: Any):
            return self.run_tool(obj, method, kind, {back.get(k, k): v for k, v in kwargs.items()})

        run.__signature__ = inspect.Signature(params)
        run.__name__ = name
        doc = desc + f" [{method}]"
        if kind == DESTRUCTIVE and not self.allow_destructive:
            doc += " Gated: only describes the call unless the server runs with --allow-destructive."
        self.mcp.add_tool(
            run, name=name, title=method, description=doc,
            annotations=ToolAnnotations(read_only_hint=kind == READ, destructive_hint=kind == DESTRUCTIVE,
                                        idempotent_hint=kind == READ))

    def run_tool(self, obj: str, method: str, kind: str, kwargs: dict) -> Any:
        args = {k: v for k, v in kwargs.items() if v is not None}
        if self.dry_run:
            return f"[dry-run] would call {obj} {method} with {json.dumps(args, ensure_ascii=False)}"
        if kind == DESTRUCTIVE and not self.allow_destructive:
            return (f"[gated] {method} would run with {json.dumps(args, ensure_ascii=False)}; nothing was sent. "
                    "The server must run with --allow-destructive for methods that reboot, erase, install firmware "
                    "or switch a link off.")
        try:
            result = self.device.call(obj, method, args)
            if method == "camera.photo.capture" and self.images and result.get("id") and result.get("file"):
                return self.photo(result)
        except UbusError as e:
            raise ToolError(f"{method}: {e.msg or e} (HTTP {getattr(e, 'http', '-')})") from None
        return self.text(result)

    def text(self, result: Any) -> str:
        out = json.dumps(result, ensure_ascii=False)
        if len(out) > self.max_result:
            out = out[:self.max_result] + f" ... [truncated, {len(out)} characters in all]"
        return out

    def photo(self, result: dict) -> list:
        text = self.text(result)
        try:
            with tempfile.NamedTemporaryFile(suffix=".jpg") as tmp:
                self.device.client.download_file(result["id"], result["file"], tmp.name)
                data = base64.b64encode(Path(tmp.name).read_bytes()).decode("ascii")
        except (OSError, UbusError, IOError, NotImplementedError) as e:
            return f"{text}\n[the image could not be fetched: {e}]"
        return [TextContent(type="text", text=text), ImageContent(type="image", data=data, mime_type="image/jpeg")]

    def add_download_tool(self) -> None:
        @self.mcp.tool(title="files.download", name="files_download",
                       description="Save one file of a session (MP4, WAV, rgimu, a photo) to this computer and return its path. [HTTP /v1/files/download]",
                       annotations=ToolAnnotations(read_only_hint=False, destructive_hint=False, idempotent_hint=True))
        def files_download(
            id: Annotated[str, Field(description="Session id, as in files_list")],
            name: Annotated[str, Field(description="File name, as in the session's files[]")],
            dest_dir: Annotated[str, Field(description="Directory on this computer; default the server's working directory")] = ".",
        ) -> str:
            if self.dry_run:
                return f"[dry-run] would download {name} of session {id} into {dest_dir}"
            path = os.path.join(dest_dir, f"{os.path.basename(id)}-{os.path.basename(name)}")
            try:
                n = self.device.client.download_file(id, name, path)
            except (UbusError, OSError, IOError, NotImplementedError) as e:
                raise ToolError(f"files.download: {getattr(e, 'msg', str(e))} (HTTP {getattr(e, 'http', '-')})") from None
            return f"saved {n} bytes to {os.path.abspath(path)}"


def main() -> int:
    ap = argparse.ArgumentParser(description="reGoggles MCP server")
    ap.add_argument("--host", default=os.environ.get("REGOGGLES_HOST"), help="the glasses' address (REGOGGLES_HOST)")
    ap.add_argument("--port", type=int, default=int(os.environ.get("REGOGGLES_PORT", "80")))
    ap.add_argument("--user", default=os.environ.get("REGOGGLES_USER", "root"))
    ap.add_argument("--objects", default="", help="comma separated method prefixes to expose (camera, sys, sensor, ...); default all")
    ap.add_argument("--allow-destructive", action="store_true", help="run the gated methods instead of describing them")
    ap.add_argument("--dry-run", action="store_true", help="describe every call, send nothing")
    ap.add_argument("--no-images", action="store_true", help="return a photo's description only, not the image")
    ap.add_argument("--max-result-kb", type=int, default=int(os.environ.get("REGOGGLES_MCP_MAX_RESULT_KB", "256")))
    a = ap.parse_args()
    if not a.host:
        print("regoggles-mcp: REGOGGLES_HOST is not set", file=sys.stderr)
        return 2
    secret, token = env_secret(), os.environ.get("REGOGGLES_TOKEN")
    if not secret and not token:
        print("regoggles-mcp: no credential: set REGOGGLES_PW, REGOGGLES_PW_FILE or REGOGGLES_TOKEN", file=sys.stderr)
        return 2
    try:
        device = Device(a.host, a.port, a.user, secret, token)
        who = device.connect()
    except (UbusError, OSError) as e:
        print(f"regoggles-mcp: cannot reach the glasses at {a.host}:{a.port}: {getattr(e, 'msg', e)}", file=sys.stderr)
        return 1

    try:
        manifest = device.client.discover()
        api = manifest["api"]["objects"]
    except (UbusError, OSError, KeyError) as e:
        print(f"regoggles-mcp: api.manifest failed: {getattr(e, 'msg', e)}", file=sys.stderr)
        return 1
    known = {m.split(".")[0] for methods in api.values() for m in methods}
    objects = {o.strip() for o in a.objects.split(",") if o.strip()} or known
    if objects - known:
        print(f"regoggles-mcp: unknown --objects {sorted(objects - known)}; this device has {sorted(known)}", file=sys.stderr)
        return 2
    server = Server(device, manifest, objects, a.allow_destructive, a.dry_run, not a.no_images, a.max_result_kb)
    methods = server.exposed(manifest)
    server.build(methods)
    server.add_download_tool()
    info = server.manifest.get("device", {})
    print(f"regoggles-mcp: {info.get('model', 'reGoggles')} serial {info.get('serial', '?')} fw {info.get('fw_version', '?')}, "
          f"logged in as {who.get('user', '?')} ({who.get('role', '?')}): {len(methods)} methods as tools", file=sys.stderr)
    try:
        server.mcp.run("stdio")
    finally:
        device.logout()
    return 0


if __name__ == "__main__":
    sys.exit(main())
