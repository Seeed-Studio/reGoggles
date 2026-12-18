"""How the public overlay and external Tina SDK produce the firmware."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        584,
        title="Firmware overlay build model",
        description=(
            "The public reGoggles repository is applied to a clean pinned Tina SDK checkout. "
            "Vendor patches and repository overlay files produce the buildable rv64 firmware image."
        ),
    )

    g.box(24, 16, 912, 62, fill=k.SLATE_SOFT, stroke=k.DIVIDER)
    g.text(
        42,
        47,
        "Overlay repository + pinned Tina SDK = reproducible firmware",
        size=19,
        fill=k.INK,
        weight=700,
    )
    g.text(
        42,
        67,
        "The SDK is a clean external dependency; every product change lives in this repository as files or patches.",
        size=12,
        fill=k.MUTED,
    )

    # Inputs
    g.section_label(24, 105, "Inputs", color=k.MUTED)
    g.node(
        24,
        116,
        236,
        112,
        "External Tina SDK",
        [
            "pinned release",
            "clean vendor baseline",
            "vendor patch contract",
        ],
        fill=k.SLATE_SOFT,
        stroke=k.BORDER,
        title_size=15,
        body_size=11.6,
        align="left",
        accent=k.SLATE,
    )
    g.node(
        24,
        254,
        236,
        164,
        "reGoggles overlay",
        [
            "setup.sh + manifests",
            "device / target configuration",
            "packages + web console",
            "kernel / BSP / vendor patches",
            "SPL · RTOS · MCU · bundle data",
        ],
        fill=k.GREEN_SOFT,
        stroke="#BBF7D0",
        title_color=k.GREEN_DARK,
        body_color=k.GREEN_DARK,
        title_size=15,
        body_size=11.6,
        align="left",
        accent=k.GREEN,
    )
    g.text(
        24,
        441,
        "The SDK checkout is external and ignored by Git.",
        size=11.4,
        fill=k.MUTED,
    )

    # Pipeline
    g.section_label(326, 105, "Build pipeline", color=k.MUTED)
    steps = [
        (116, "1 · Reset SDK baseline", "restore clean vendor projects"),
        (188, "2 · Apply vendor patches", "recorded in sdk-version.txt"),
        (260, "3 · Sync overlay", "./setup.sh --sync"),
        (332, "4 · Build firmware", "./setup.sh build"),
    ]
    for index, (y, title, detail) in enumerate(steps):
        g.box(326, y, 278, 58, fill=k.WHITE, stroke=k.BORDER, rx=10)
        g.box(326, y, 5, 58, fill=k.BLUE if index < 3 else k.GREEN, stroke="none", rx=2.5)
        g.text(344, y + 23, title, size=13.2, fill=k.INK, weight=700)
        g.text(344, y + 43, detail, size=11.4, fill=k.BODY)
        if index < 3:
            g.arrow(465, y + 58, 465, y + 72, color=k.FAINT, sw=1.4)

    # Input connections to the pipeline
    g.path(
        [(260, 172), (292, 172), (292, 217), (326, 217)],
        color=k.SLATE,
        sw=1.6,
    )
    g.path(
        [(260, 334), (292, 334), (292, 289), (326, 289)],
        color=k.GREEN,
        sw=1.6,
    )
    g.text(278, 164, "reset", size=10.5, fill=k.MUTED, anchor="middle", weight=600)
    g.text(278, 326, "apply", size=10.5, fill=k.GREEN_DARK, anchor="middle", weight=600)

    # Output
    g.section_label(670, 105, "Firmware artifact", color=k.MUTED)
    g.box(
        670,
        116,
        266,
        274,
        fill=k.GREEN_SOFT,
        stroke="#BBF7D0",
        sw=1.4,
        shadow=True,
    )
    g.text(688, 146, "regoggles firmware image", size=15, fill=k.GREEN_DARK, weight=700)
    g.text(
        688,
        166,
        "w881m3-wb2_linux_regoggles_uart0.img",
        size=10.8,
        fill=k.GREEN_DARK,
    )
    entries = [
        "Linux 6.6 kernel",
        "BusyBox + product services",
        "media-pipeline + modules",
        "companion firmware bundle",
        "manifest and build metadata",
    ]
    for index, entry in enumerate(entries):
        y = 190 + index * 32
        g.box(688, y, 230, 25, fill=k.WHITE, stroke="#BBF7D0", rx=6)
        g.text(700, y + 17, entry, size=11.5, fill=k.INK, weight=500)
    g.box(688, 352, 230, 24, fill=k.GREEN, stroke="none", rx=6)
    g.centered_text(
        803,
        369,
        "ELF64 RISC-V · musl lp64d",
        size=11.4,
        fill=k.WHITE,
        weight=700,
    )
    g.arrow(604, 361, 670, 361, color=k.GREEN, sw=1.8)

    # Reproducibility note
    g.box(24, 462, 912, 100, fill=k.PANEL, stroke=k.DIVIDER)
    g.text(42, 488, "Why the overlay model matters", size=13.5, fill=k.INK, weight=700)
    g.text(
        42,
        511,
        "• The public repository contains everything needed to construct the complete firmware.",
        size=11.9,
        fill=k.BODY,
    )
    g.text(
        42,
        531,
        "• The pinned SDK is fetched separately and never committed.",
        size=11.9,
        fill=k.BODY,
    )
    g.text(
        42,
        551,
        "• SDK changes are reproducible only through setup.sh and tracked patches.",
        size=11.9,
        fill=k.BODY,
    )
    return g


draw().save("overlay-build")
