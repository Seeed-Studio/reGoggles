"""Control/data split and the internal media pipeline."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        640,
        title="Media pipeline and control-data split",
        description=(
            "regogglesd orchestrates capture sessions through camerad. camerad spawns and "
            "supervises media-pipeline, which reads cameras and audio directly and writes "
            "session files or serves RTSP and WebRTC streams without routing media through ubus."
        ),
    )

    # Control path
    g.box(24, 18, 912, 88, fill=k.PANEL, stroke=k.DIVIDER)
    g.section_label(40, 42, "Control plane", color=k.MUTED)
    g.node(
        40,
        50,
        170,
        46,
        "Client",
        "call · events",
        fill=k.SLATE_SOFT,
        title_size=13.5,
        body_size=10.8,
    )
    g.node(
        260,
        50,
        196,
        46,
        "regogglesd",
        "session orchestration",
        fill=k.BLUE_SOFT,
        stroke=k.BLUE,
        title_color=k.BLUE_DARK,
        title_size=13.5,
        body_size=10.8,
    )
    g.node(
        514,
        50,
        180,
        46,
        "camerad",
        "stream + record control",
        fill=k.GREEN_SOFT,
        stroke=k.GREEN,
        title_color=k.GREEN_DARK,
        title_size=13.5,
        body_size=10.8,
    )
    g.arrow(210, 73, 260, 73, color=k.BLUE, sw=1.6)
    g.text(235, 67, "/v1/call", size=10.5, fill=k.BLUE_DARK, anchor="middle", weight=600)
    g.arrow(456, 73, 514, 73, color=k.GREEN, sw=1.6)
    g.text(485, 67, "invoke", size=10.5, fill=k.GREEN_DARK, anchor="middle", weight=600)
    g.text(
        918,
        82,
        "regogglesd never relays frames or samples",
        size=12,
        fill=k.BLUE_DARK,
        weight=600,
        anchor="end",
    )

    # camerad -> media-pipeline
    g.arrow(
        604,
        96,
        604,
        160,
        color=k.VIOLET,
        sw=1.75,
        dash="5 4",
        both=True,
    )
    g.text(
        618,
        125,
        "spawn · restart · frame counts",
        size=11.2,
        fill=k.VIOLET_DARK,
        weight=600,
    )
    g.text(
        618,
        143,
        "runtime commands via /tmp files",
        size=11.2,
        fill=k.VIOLET_DARK,
    )

    # Inputs
    g.section_label(24, 226, "Data inputs", color=k.MUTED)
    g.node(
        24,
        242,
        204,
        62,
        "Cameras 0 / 1",
        "CSI → VI",
        fill=k.WHITE,
        stroke=k.BORDER,
        title_size=14.2,
        body_size=11.7,
        accent=k.VIOLET,
    )
    g.node(
        24,
        320,
        204,
        62,
        "Audio device",
        "ALSA hw:0,0",
        fill=k.WHITE,
        stroke=k.BORDER,
        title_size=14.2,
        body_size=11.7,
        accent=k.AMBER,
    )
    g.arrow(228, 273, 292, 273, color=k.VIOLET, sw=1.7)
    g.arrow(228, 351, 292, 351, color=k.AMBER, sw=1.7)

    # Media process
    g.box(
        292,
        160,
        382,
        362,
        fill=k.VIOLET_SOFT,
        stroke="#C4B5FD",
        sw=1.5,
        shadow=True,
    )
    g.box(293, 161, 380, 62, fill=k.VIOLET_DARK, stroke="none", rx=11)
    g.text(312, 189, "media-pipeline", size=19, fill=k.WHITE, weight=700)
    g.text(
        312,
        209,
        "native process · no public ubus object",
        size=11.5,
        fill="#DDD6FE",
    )

    internal = [
        (240, 56, "Video pipeline", "VI → ISP → VENC (H.264)", k.VIOLET),
        (304, 56, "Audio pipeline", "TDM → AAC (MP4) or PCM (WAV)", k.AMBER),
        (368, 48, "Capture loop", "owns frame handoff and file writes", k.BLUE),
        (426, 62, "Sinks", "MP4 · WAV · timing · thumbnails · RTSP · WebRTC", k.GREEN),
    ]
    for y, height, title, detail, accent in internal:
        g.box(310, y, 346, height, fill=k.WHITE, stroke="#DDD6FE", rx=9)
        g.box(310, y, 4, height, fill=accent, stroke="none", rx=2)
        g.text(326, y + 21, title, size=13, fill=k.INK, weight=700)
        g.text(326, y + 41, detail, size=11.2, fill=k.BODY)

    # Outputs
    g.section_label(700, 206, "Data outputs", color=k.MUTED)
    outputs = [
        (220, "Session files", "MP4 · JPG · timing · WAV", k.VIOLET),
        (290, "Live preview", "RTSP · WebRTC", k.BLUE),
        (360, "Still photo", "JPEG via secondary VIPP", k.AMBER),
        (430, "Clock metadata", "shared monotonic clock", k.GREEN),
    ]
    for y, title, detail, color in outputs:
        g.node(
            700,
            y,
            236,
            56,
            title,
            detail,
            fill=k.WHITE,
            stroke=k.BORDER,
            title_size=13.4,
            body_size=11.2,
            accent=color,
        )
        g.arrow(674, y + 28, 700, y + 28, color=color, sw=1.5)

    # Footnote
    g.box(24, 548, 912, 72, fill=k.GREEN_SOFT, stroke="#BBF7D0")
    g.text(
        42,
        573,
        "The control/data split is deliberate",
        size=13.5,
        fill=k.GREEN_DARK,
        weight=700,
    )
    g.text(
        42,
        594,
        "Media stays in the native process so a blocked encoder can be recovered without restarting the control gateway.",
        size=11.8,
        fill=k.GREEN_DARK,
    )
    g.text(
        42,
        612,
        "The WebRTC sink uses libpeer from the webrtcd package and runs inside media-pipeline.",
        size=11.8,
        fill=k.GREEN_DARK,
    )
    return g


draw().save("media-pipeline")
