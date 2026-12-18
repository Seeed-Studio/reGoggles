"""High-level system architecture for the public documentation."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        794,
        title="reGoggles system architecture",
        description=(
            "Clients reach the regogglesd control gateway over HTTP, WebSocket, or BLE. "
            "The gateway uses ubus to coordinate hardware services, while media-pipeline "
            "handles sensor and media data directly."
        ),
    )

    # Clients
    g.box(24, 20, 912, 78, fill=k.SLATE_SOFT, stroke=k.DIVIDER)
    g.section_label(40, 44, "Clients and integrations", color=k.MUTED)
    for x, label, fill in (
        (40, "Web console", k.WHITE),
        (164, "SDK & scripts", k.WHITE),
        (306, "ROS 2 bridge", k.WHITE),
        (766, "BLE host / phone", k.AMBER_SOFT),
    ):
        g.chip(x, 54, label, fill=fill, size=12.2, height=32)

    # Transport links
    g.arrow(250, 98, 250, 132, color=k.BLUE, sw=1.8)
    g.text(262, 120, "HTTP · WebSocket", size=12.5, fill=k.BLUE_DARK, weight=600)
    g.arrow(838, 98, 838, 132, color=k.AMBER, sw=1.8, dash="5 4")
    g.text(
        826,
        120,
        "BLE → companion chip → kernel driver",
        size=12,
        fill=k.AMBER_DARK,
        weight=600,
        anchor="end",
    )

    # Gateway
    g.box(120, 132, 720, 110, fill=k.BLUE_SOFT, stroke=k.BLUE, sw=1.6, shadow=True)
    g.section_label(140, 156, "Control gateway", color=k.BLUE_DARK)
    g.text(140, 183, "regogglesd", size=21, fill=k.BLUE_DARK, weight=700)
    g.pill(654, 148, "single network listener", fill=k.BLUE, size=11.2)
    x = 140
    for label in (
        "Auth · validation · routing",
        "Event broker",
        "Capture orchestration",
        "File library",
        "BLE bridge",
    ):
        x = g.chip(
            x,
            195,
            label,
            fill=k.WHITE,
            stroke="#BFDBFE",
            color=k.BLUE_DARK,
            size=11.7,
            height=32,
            pad=10,
        ) + 8

    # ubus
    g.arrow(480, 242, 480, 268, color=k.SLATE, sw=1.8)
    g.box(24, 270, 912, 34, fill=k.SLATE_DARK, stroke="none", rx=8)
    g.text(
        42,
        292,
        "ubus",
        size=14,
        fill=k.WHITE,
        weight=700,
        spacing=0.5,
    )
    g.text(
        96,
        292,
        "object calls  ·  broadcast events",
        size=12.2,
        fill="#CBD5E1",
    )
    g.text(
        918,
        292,
        "control bus only",
        size=11.5,
        fill="#CBD5E1",
        weight=600,
        anchor="end",
    )

    # Hardware and system services
    g.section_label(24, 330, "Hardware and system services", color=k.MUTED)
    services = [
        ("sysd", "system · Wi-Fi"),
        ("camerad", "camera control"),
        ("sensord", "IMU services"),
        ("audiod", "audio · playback"),
        ("tofd", "ToF depth"),
        ("otad", "firmware OTA"),
        ("inputd", "input focus"),
        ("iod", "expansion I/O"),
    ]
    for index, (name, role) in enumerate(services):
        x = 24 + index * 115
        g.node(
            x,
            342,
            107,
            72,
            name,
            role,
            fill=k.WHITE,
            stroke=k.BORDER,
            title_size=13.4,
            body_size=10.5,
            accent=k.GREEN,
        )

    # camerad -> media-pipeline process relationship
    g.arrow(192.5, 414, 192.5, 442, color=k.VIOLET, sw=1.7, dash="5 4")
    g.text(
        204,
        434,
        "spawns and supervises",
        size=11.2,
        fill=k.VIOLET_DARK,
        weight=600,
    )

    # Media process
    g.box(
        24,
        444,
        912,
        94,
        fill=k.VIOLET_SOFT,
        stroke="#C4B5FD",
        sw=1.4,
        dash="8 6",
    )
    g.section_label(40, 468, "Media data plane", color=k.VIOLET_DARK)
    g.text(40, 495, "media-pipeline", size=18, fill=k.VIOLET_DARK, weight=700)
    g.text(40, 517, "native child process", size=11.5, fill=k.VIOLET_DARK)

    media_chips = (
        "VI → ISP → VENC",
        "ALSA 4-slot capture",
        "MP4 · WAV · timing · JPEG",
        "RTSP · WebRTC (libpeer)",
    )
    x = 194
    for label in media_chips:
        x = g.chip(
            x,
            479,
            label,
            fill=k.WHITE,
            stroke="#DDD6FE",
            color=k.VIOLET_DARK,
            size=11.7,
            height=32,
            pad=10,
        ) + 8

    # Hardware
    g.box(24, 562, 912, 122, fill=k.PANEL, stroke=k.DIVIDER)
    g.section_label(40, 586, "Hardware and storage", color=k.MUTED)
    x = 40
    for label in (
        "Camera 0 · built-in",
        "Camera 1 · expansion",
        "IMU 0 · built-in",
        "IMU 1 · expansion",
    ):
        x = g.chip(x, 598, label, size=11.6, height=30, pad=10) + 8
    x = 40
    for label in (
        "Microphones ×3 · 2 speakers",
        "ToF module · expansion",
        "Wi-Fi · USB",
        "eMMC · UDISK",
    ):
        x = g.chip(x, 636, label, size=11.6, height=30, pad=10) + 8

    # Companion chip
    g.box(
        24,
        708,
        912,
        68,
        fill=k.AMBER_SOFT,
        stroke="#FED7AA",
        sw=1.4,
    )
    g.arrow(
        888,
        684,
        888,
        708,
        color=k.AMBER,
        sw=1.5,
        dash="4 4",
        both=True,
    )
    g.section_label(40, 731, "Companion chip · WQ7036AX", color=k.AMBER_DARK)
    g.text(
        40,
        758,
        "Bluetooth  ·  buttons  ·  audio codec  ·  power management",
        size=12.7,
        fill=k.AMBER_DARK,
        weight=500,
    )
    g.text(
        918,
        758,
        "UART / kernel drivers",
        size=11.5,
        fill=k.AMBER_DARK,
        weight=600,
        anchor="end",
    )
    return g


draw().save("system-architecture")
