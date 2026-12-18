"""Ways to connect to a reGoggles device."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        470,
        title="Connection paths to reGoggles",
        description=(
            "A client reaches the device over USB NCM with adb, Wi-Fi hotspot or "
            "client mode, or the BLE pipe. Control uses HTTP and WebSocket on the "
            "device network; preview uses RTSP or WebRTC."
        ),
    )
    g.text(42, 44, "Connecting to the device", size=20, fill=k.INK, weight=700)
    g.text(
        42,
        66,
        "USB, Wi-Fi, and Bluetooth all reach the same API; streaming takes a separate media path.",
        size=12,
        fill=k.MUTED,
    )

    # Left: host links
    links = [
        (
            "USB Type-C",
            ["CDC NCM  Ａ  192.168.9.1 / .2", "adb debugging (default on)", "same port, no switch"],
            k.BLUE_SOFT,
            k.BLUE_DARK,
            k.BLUE,
        ),
        (
            "Wi-Fi",
            ["Hotspot or client mode", "mDNS _regoggles._tcp.local", "same address as the hotspot"],
            k.GREEN_SOFT,
            k.GREEN_DARK,
            k.GREEN,
        ),
        (
            "Bluetooth LE",
            ["Paired link, no IP needed", "same /v1/call envelope", "events over bt.events"],
            k.AMBER_SOFT,
            k.AMBER_DARK,
            k.AMBER,
        ),
    ]
    for i, (title, lines, soft, dark, accent) in enumerate(links):
        y = 96 + i * 112
        g.node(
            24,
            y,
            300,
            94,
            title,
            lines,
            fill=soft,
            stroke="none",
            title_color=dark,
            body_color=dark,
            title_size=15.5,
            body_size=11.2,
            align="left",
            accent=accent,
        )
        g.arrow(324, y + 47, 400, y + 47, color=accent, sw=1.8)

    # Center: device
    g.box(400, 96, 256, 318, fill=k.WHITE, stroke=k.BORDER, shadow=True)
    g.section_label(418, 122, "Device", color=k.MUTED)
    g.text(418, 154, "reGoggles", size=22, fill=k.INK, weight=700)
    g.text(418, 176, "regogglesd :80", size=12.5, fill=k.BLUE_DARK, weight=600)
    for j, label in enumerate(
        [
            "HTTP /v1/call",
            "WebSocket /v1/events",
            "REST /v1/files · /v1/ota",
            "WEBRTC · RTSP",
            "BLE pipe (same API)",
        ]
    ):
        g.chip(
            418,
            192 + j * 42,
            label,
            fill=k.PANEL,
            size=11.5,
            height=30,
            pad=10,
        )

    # Right: outcomes
    g.arrow(656, 180, 716, 180, color=k.BLUE, sw=1.7)
    g.arrow(656, 300, 716, 300, color=k.VIOLET, sw=1.7)

    g.node(
        716,
        132,
        220,
        96,
        "Control",
        ["calls, events, files, OTA", "console and SDK use this path"],
        fill=k.BLUE_SOFT,
        stroke="none",
        title_color=k.BLUE_DARK,
        body_color=k.BLUE_DARK,
        title_size=14.5,
        body_size=11.2,
        accent=k.BLUE,
    )
    g.node(
        716,
        252,
        220,
        96,
        "Media",
        ["camera preview, audio, IMU", "separate from the gateway"],
        fill=k.VIOLET_SOFT,
        stroke="none",
        title_color=k.VIOLET_DARK,
        body_color=k.VIOLET_DARK,
        title_size=14.5,
        body_size=11.2,
        accent=k.VIOLET,
    )
    g.text(
        42,
        448,
        "The device has no RTC: clients set the clock with sys.time.set, and capture sessions store their anchor.",
        size=11,
        fill=k.FAINT,
    )
    return g


if __name__ == "__main__":
    print(draw().save("connection-paths"))
