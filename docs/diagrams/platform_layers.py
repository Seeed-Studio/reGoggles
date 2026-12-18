"""Layered view of the reGoggles platform."""

import diagramkit as k


def chips(g: k.SVG, x: float, y: float, labels: list[str], **kw) -> None:
    for label in labels:
        x = g.chip(x, y, label, **kw) + 8


def draw() -> k.SVG:
    g = k.SVG(
        560,
        title="reGoggles platform layers",
        description=(
            "Five layers: clients, interfaces, device services, Linux kernel and "
            "drivers, and the two-chip hardware with sensors and expansion ports."
        ),
    )
    g.text(42, 44, "Platform layers", size=20, fill=k.INK, weight=700)
    g.text(
        42,
        66,
        "Clients reach one device API; device services own the hardware and keep data off the control path.",
        size=12,
        fill=k.MUTED,
    )

    # Layer 1: clients
    g.box(24, 92, 912, 66, fill=k.SLATE_SOFT, stroke=k.DIVIDER)
    g.section_label(40, 116, "Clients", color=k.MUTED)
    chips(
        g,
        40,
        124,
        ["Web console", "Python SDK", "BLE client", "ROS 2 (preview)", "MCP (preview)"],
        size=11.8,
        height=30,
        pad=10,
    )
    g.arrow(480, 158, 480, 174, color=k.BLUE, sw=1.6)

    # Layer 2: interfaces
    g.box(24, 174, 912, 66, fill=k.BLUE_SOFT, stroke="#BFDBFE")
    g.section_label(40, 198, "Interfaces", color=k.BLUE_DARK)
    chips(
        g,
        40,
        206,
        ["HTTP /v1/call", "WebSocket /v1/events", "BLE pipe", "RTSP · WebRTC", "mDNS discovery"],
        fill=k.WHITE,
        stroke="#BFDBFE",
        color=k.BLUE_DARK,
        size=11.8,
        height=30,
        pad=10,
    )
    g.arrow(480, 240, 480, 256, color=k.BLUE, sw=1.6)

    # Layer 3: device services
    g.box(24, 256, 912, 92, fill=k.BLUE_SOFT, stroke=k.BLUE, sw=1.6, shadow=True)
    g.section_label(40, 280, "Device services (ubus)", color=k.BLUE_DARK)
    g.text(40, 309, "regogglesd", size=17, fill=k.BLUE_DARK, weight=700)
    g.text(140, 309, "gateway · auth · events · capture · files", size=11.2, fill=k.BLUE_DARK)
    chips(
        g,
        40,
        320,
        ["sysd", "camerad", "sensord", "audiod", "tofd", "otad", "inputd", "iod", "media-pipeline"],
        fill=k.WHITE,
        stroke="#BFDBFE",
        color=k.BLUE_DARK,
        size=11.2,
        height=26,
        pad=9,
    )
    g.arrow(480, 348, 480, 364, color=k.SLATE, sw=1.6)

    # Layer 4: kernel
    g.box(24, 364, 912, 62, fill=k.PANEL, stroke=k.DIVIDER)
    g.section_label(40, 388, "Linux 6.6 · drivers", color=k.MUTED)
    chips(
        g,
        40,
        396,
        ["VIN · ISP · VENC", "IIO / IMU", "ALSA / WQ7036AX", "USB gadget", "Wi-Fi · BLE", "eMMC · thermal"],
        size=11.4,
        height=28,
        pad=9,
    )
    g.arrow(480, 426, 480, 442, color=k.AMBER, sw=1.6)

    # Layer 5: hardware
    g.box(24, 442, 912, 96, fill=k.AMBER_SOFT, stroke="#FED7AA")
    g.section_label(40, 466, "Hardware", color=k.AMBER_DARK)
    g.node(
        40,
        474,
        380,
        52,
        "Allwinner V881M3-WB2",
        "rv64 · Linux 6.6 · 1 TOPS NPU · 128 MB DDR3",
        fill=k.WHITE,
        stroke="#FED7AA",
        title_color=k.AMBER_DARK,
        body_color=k.AMBER_DARK,
        title_size=13.2,
        body_size=10.8,
        accent=k.AMBER,
    )
    g.node(
        432,
        474,
        240,
        52,
        "Wuqi WQ7036AX",
        "audio codec · BLE · power",
        fill=k.WHITE,
        stroke="#FED7AA",
        title_color=k.AMBER_DARK,
        body_color=k.AMBER_DARK,
        title_size=13.2,
        body_size=10.8,
        accent=k.AMBER,
    )
    g.node(
        684,
        474,
        236,
        52,
        "Sensors and ports",
        "cameras · IMUs · mics · ToF",
        fill=k.WHITE,
        stroke="#FED7AA",
        title_color=k.AMBER_DARK,
        body_color=k.AMBER_DARK,
        title_size=13.2,
        body_size=10.8,
        accent=k.AMBER,
    )
    return g


if __name__ == "__main__":
    print(draw().save("platform-layers"))
