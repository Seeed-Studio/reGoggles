"""Camera pipeline: sensors to streams, photos, and capture sessions."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        470,
        title="Camera pipeline",
        description=(
            "Camera 0 and the external Camera 1 feed VIN, ISP, and VENC. "
            "Outputs are RTSP, WebRTC preview, photos, and capture-session MP4 files."
        ),
    )
    g.text(42, 44, "Camera pipeline", size=20, fill=k.INK, weight=700)
    g.text(
        42,
        66,
        "Two cameras share the VIN → ISP → VENC path; streaming, photos, and recording are separate outputs.",
        size=12,
        fill=k.MUTED,
    )

    # Inputs
    g.box(24, 96, 190, 214, fill=k.VIOLET_SOFT, stroke="#DDD6FE")
    g.section_label(40, 120, "Inputs", color=k.VIOLET_DARK)
    g.node(
        40,
        132,
        158,
        76,
        "Camera 0",
        ["built-in 12 MP", "right side"],
        fill=k.WHITE,
        stroke="#DDD6FE",
        title_color=k.VIOLET_DARK,
        body_color=k.VIOLET_DARK,
        title_size=13.5,
        body_size=10.8,
        accent=k.VIOLET,
    )
    g.node(
        40,
        216,
        158,
        76,
        "Camera 1",
        ["module · MIPI CSI", "hot-pluggable"],
        fill=k.WHITE,
        stroke="#DDD6FE",
        title_color=k.VIOLET_DARK,
        body_color=k.VIOLET_DARK,
        title_size=13.5,
        body_size=10.8,
        accent=k.VIOLET,
    )

    # Pipeline stages
    stages = [
        (236, "VIN", ["video input", "frame timestamps"]),
        (410, "ISP", ["AI-ISP", "exposure · color"]),
        (584, "VENC", ["H.264 / H.265", "MP4 timing"]),
    ]
    for x, name, lines in stages:
        g.node(
            x,
            136,
            152,
            134,
            name,
            lines,
            fill=k.WHITE,
            stroke=k.BORDER,
            title_color=k.INK,
            body_color=k.MUTED,
            title_size=15,
            body_size=10.6,
            accent=k.VIOLET,
            shadow=True,
        )
    g.arrow(214, 200, 236, 200, color=k.VIOLET, sw=1.8)
    g.arrow(388, 200, 410, 200, color=k.VIOLET, sw=1.8)
    g.arrow(562, 200, 584, 200, color=k.VIOLET, sw=1.8)

    # Outputs
    g.arrow(736, 200, 760, 200, color=k.VIOLET, sw=1.8)
    g.box(760, 96, 176, 214, fill=k.VIOLET_SOFT, stroke="#DDD6FE")
    g.section_label(776, 120, "Outputs", color=k.VIOLET_DARK)
    outputs = [
        "RTSP stream",
        "WebRTC preview",
        "Photo (JPEG)",
        "MP4 + .timing",
        "Thumbnails",
    ]
    for i, label in enumerate(outputs):
        g.chip(776, 132 + i * 34, label, fill=k.WHITE, stroke="#DDD6FE", color=k.VIOLET_DARK, size=11.4, height=28, pad=10)

    # Notes
    g.box(24, 330, 912, 98, fill=k.PANEL, stroke=k.DIVIDER)
    g.section_label(40, 354, "Constraints", color=k.MUTED)
    g.lines(
        40,
        380,
        [
            "Camera 1 and the ToF module share a MIPI path: the two are mutually exclusive.",
            "Photos use a separate single-buffer path so the main video stream keeps running.",
            "RTSP is UDP; WebRTC uses libpeer and accepts up to four viewers per stream.",
        ],
        size=11.5,
        fill=k.BODY,
        gap=1.5,
    )
    return g


if __name__ == "__main__":
    print(draw().save("camera-pipeline"))
