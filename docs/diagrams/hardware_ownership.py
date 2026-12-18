"""Hardware-to-owner map for the V861 host and companion chip."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        594,
        title="Hardware boundaries and direct owners",
        description=(
            "Each V861 hardware block has one direct owner service. The companion chip "
            "is accessed through kernel drivers and supplies Bluetooth, buttons, audio "
            "codec, power control, and companion firmware functions."
        ),
    )

    g.box(24, 16, 912, 62, fill=k.SLATE_SOFT, stroke=k.DIVIDER)
    g.text(
        42,
        47,
        "Hardware boundaries and direct owners",
        size=19,
        fill=k.INK,
        weight=700,
    )
    g.text(
        42,
        67,
        "Each device has one direct owner. Companion-chip access stays inside kernel drivers.",
        size=12,
        fill=k.MUTED,
    )

    # V861 devices
    g.box(24, 96, 552, 366, fill=k.WHITE, stroke=k.BORDER, shadow=True)
    g.section_label(42, 122, "V861 Linux host", color=k.MUTED)

    rows = [
        (
            "Cameras: 0 built-in, 1 expansion",
            "camerad → media-pipeline",
            k.VIOLET_SOFT,
            k.VIOLET_DARK,
            k.VIOLET,
        ),
        ("IMU 0 built-in · 1 expansion", "sensord", k.GREEN_SOFT, k.GREEN_DARK, k.GREEN),
        (
            "Microphones / speaker · ALSA hw:0,0",
            "media-pipeline · audiod",
            k.AMBER_SOFT,
            k.AMBER_DARK,
            k.AMBER,
        ),
        ("ToF module · MIPI / I2C", "tofd", k.TEAL_SOFT, k.TEAL_DARK, k.TEAL),
        (
            "Expansion slots · power + I/O",
            "sysd power · data owners",
            k.AMBER_SOFT,
            k.AMBER_DARK,
            k.AMBER,
        ),
        ("Wi-Fi / USB", "sysd", k.BLUE_SOFT, k.BLUE_DARK, k.BLUE),
        (
            "eMMC / UDISK",
            "track writers · otad (A/B)",
            k.SLATE_SOFT,
            k.SLATE_DARK,
            k.SLATE,
        ),
        ("LED / clock / thermal", "sysd", k.BLUE_SOFT, k.BLUE_DARK, k.BLUE),
    ]

    for index, (device, owner, fill, color, accent) in enumerate(rows):
        y = 136 + index * 39
        g.box(40, y, 520, 36, fill=k.WHITE if index % 2 == 0 else k.PANEL, stroke=k.DIVIDER, rx=8)
        g.box(40, y, 4, 36, fill=accent, stroke="none", rx=2)
        g.text(54, y + 23, device, size=11.6, fill=k.INK, weight=600)
        g.box(326, y + 4, 224, 28, fill=fill, stroke="none", rx=7)
        g.text(338, y + 23, owner, size=11.1, fill=color, weight=600)

    # Companion chip
    g.box(596, 96, 340, 366, fill=k.AMBER_SOFT, stroke="#FED7AA")
    g.section_label(614, 122, "Companion chip", color=k.AMBER_DARK)
    g.node(
        614,
        138,
        304,
        86,
        "WQ7036AX",
        ["Bluetooth · buttons", "audio codec · power"],
        fill=k.WHITE,
        stroke="#FED7AA",
        title_color=k.AMBER_DARK,
        body_color=k.AMBER_DARK,
        title_size=17,
        body_size=11.8,
    )
    g.text(
        766,
        247,
        "kernel interface · UART · sysfs · /dev/wq_*",
        size=10.8,
        fill=k.AMBER_DARK,
        weight=600,
        anchor="middle",
    )

    owners = [
        ("regogglesd", "BLE calls + events"),
        ("inputd", "button events"),
        ("audiod / media-pipeline", "audio codec"),
        ("sysd / otad", "power + companion firmware"),
    ]
    for index, (service, detail) in enumerate(owners):
        y = 264 + index * 43
        g.box(614, y, 304, 36, fill=k.WHITE, stroke="#FDE4C3", rx=8)
        g.text(628, y + 23, service, size=11.7, fill=k.INK, weight=700)
        g.text(904, y + 23, detail, size=10.8, fill=k.AMBER_DARK, anchor="end")

    g.text(
        766,
        446,
        "Requests are serialized through the kernel interface.",
        size=10.8,
        fill=k.AMBER_DARK,
        anchor="middle",
    )

    # Ownership rule
    g.box(24, 486, 912, 82, fill=k.GREEN_SOFT, stroke="#BBF7D0")
    g.text(
        42,
        512,
        "Direct ownership keeps the data path simple",
        size=13.5,
        fill=k.GREEN_DARK,
        weight=700,
    )
    g.text(
        42,
        535,
        "Only the owning service opens a device. Every other service requests an operation through that owner.",
        size=11.8,
        fill=k.GREEN_DARK,
    )
    g.text(
        42,
        555,
        "Camera and audio samples remain in the data services and never traverse regogglesd.",
        size=11.8,
        fill=k.GREEN_DARK,
    )
    return g


draw().save("hardware-ownership")
