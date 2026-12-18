"""Expansion ports and the modules that fit them."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        470,
        title="Expansion ports",
        description=(
            "The vision expansion port takes a second camera and IMU; the general "
            "expansion port takes a ToF module, the SAMD21 I/O module, an SD card, "
            "or a custom module. Camera 1 and ToF share a MIPI path."
        ),
    )
    g.text(42, 44, "Expansion ports", size=20, fill=k.INK, weight=700)
    g.text(
        42,
        66,
        "Two ports expose the main unit interfaces to official and custom modules.",
        size=12,
        fill=k.MUTED,
    )

    # Main unit
    g.box(24, 110, 260, 250, fill=k.SLATE_SOFT, stroke=k.DIVIDER)
    g.section_label(44, 138, "Main unit", color=k.MUTED)
    g.node(
        44,
        152,
        220,
        92,
        "V881M3-WB2",
        ["cameras · audio · IMU", "Wi-Fi · USB"],
        fill=k.WHITE,
        stroke=k.BORDER,
        title_color=k.INK,
        body_color=k.MUTED,
        title_size=14,
        body_size=10.6,
        accent=k.SLATE,
    )
    g.node(
        44,
        256,
        220,
        84,
        "WQ7036AX",
        ["BLE · audio codec · power", "expansion-slot power"],
        fill=k.AMBER_SOFT,
        stroke="none",
        title_color=k.AMBER_DARK,
        body_color=k.AMBER_DARK,
        title_size=13.5,
        body_size=10.4,
        accent=k.AMBER,
    )

    # Ports
    g.arrow(284, 200, 330, 200, color=k.BLUE, sw=1.8)
    g.arrow(284, 300, 330, 300, color=k.TEAL, sw=1.8)
    g.text(307, 190, "Vision port", size=10.8, fill=k.BLUE_DARK, weight=700, anchor="middle")
    g.text(307, 290, "General port", size=10.8, fill=k.TEAL_DARK, weight=700, anchor="middle")

    # Vision branch
    g.box(330, 110, 606, 110, fill=k.BLUE_SOFT, stroke="#BFDBFE")
    g.node(
        348,
        124,
        180,
        82,
        "Vision Module",
        ["second camera + IMU", "stereo · depth-ready"],
        fill=k.WHITE,
        stroke="#BFDBFE",
        title_color=k.BLUE_DARK,
        body_color=k.BLUE_DARK,
        title_size=13,
        body_size=10.4,
        accent=k.BLUE,
    )
    g.chip(548, 134, "Camera 1", fill=k.WHITE, stroke="#BFDBFE", color=k.BLUE_DARK, size=11.2, height=28, pad=10)
    g.chip(548, 172, "IMU 1", fill=k.WHITE, stroke="#BFDBFE", color=k.BLUE_DARK, size=11.2, height=28, pad=10)
    g.text(700, 150, "MIPI CSI B", size=11, fill=k.BLUE_DARK, weight=600)
    g.text(700, 172, "hot-pluggable", size=11, fill=k.BLUE_DARK)

    # General branch
    g.box(330, 240, 606, 120, fill=k.TEAL_SOFT, stroke="#99F6E4")
    g.node(
        348,
        254,
        180,
        92,
        "General Module",
        ["SAMD21 · 8 GPIO", "4 ADC · 4 PWM · I2C"],
        fill=k.WHITE,
        stroke="#99F6E4",
        title_color=k.TEAL_DARK,
        body_color=k.TEAL_DARK,
        title_size=13,
        body_size=10.4,
        accent=k.TEAL,
    )
    g.node(
        540,
        254,
        180,
        92,
        "ToF module",
        ["VL53L9 · 54×42", "depth + ranging"],
        fill=k.WHITE,
        stroke="#99F6E4",
        title_color=k.TEAL_DARK,
        body_color=k.TEAL_DARK,
        title_size=13,
        body_size=10.4,
        accent=k.TEAL,
    )
    g.node(
        732,
        254,
        186,
        92,
        "SD / custom",
        ["MIPI CSI B · I2C", "SPI · GPIO"],
        fill=k.WHITE,
        stroke="#99F6E4",
        title_color=k.TEAL_DARK,
        body_color=k.TEAL_DARK,
        title_size=13,
        body_size=10.4,
        accent=k.TEAL,
    )

    g.text(
        42,
        400,
        "Camera 1 and the ToF module share a MIPI path: they cannot stream at the same time.",
        size=11.2,
        fill=k.MUTED,
    )
    g.text(
        42,
        422,
        "Every official module is full-stack open: hardware under CERN-OHL-W-2.0, software under Apache-2.0.",
        size=11.2,
        fill=k.MUTED,
    )
    return g


if __name__ == "__main__":
    print(draw().save("expansion-ports"))
