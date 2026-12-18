"""Files inside one capture session and the services that produce them."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        590,
        title="Capture session directory layout",
        description=(
            "Each capture session is one directory. Native writers create their own files, "
            "regogglesd owns the manifest and file library, and clients read sessions "
            "through files.list, download, export, or host-side tools."
        ),
    )

    # Header
    g.box(24, 16, 912, 64, fill=k.SLATE_SOFT, stroke=k.DIVIDER)
    g.text(
        42,
        47,
        "One capture session = one directory",
        size=20,
        fill=k.INK,
        weight=700,
    )
    g.text(
        42,
        67,
        "Each process writes its own files; the file API discovers and delivers the result.",
        size=12.2,
        fill=k.MUTED,
    )

    # Writers
    g.section_label(24, 102, "Writers", color=k.MUTED)
    writers = [
        (112, "regogglesd", "capture composer", k.BLUE),
        (184, "media-pipeline", "video + in-video audio", k.VIOLET),
        (256, "audiod", "audio-only sessions", k.AMBER),
        (328, "sensord", "IMU tracks", k.GREEN),
        (400, "tofd", "ToF tracks", k.TEAL),
    ]
    for y, title, role, color in writers:
        g.node(
            24,
            y,
            218,
            60,
            title,
            role,
            fill=k.WHITE,
            stroke=k.BORDER,
            title_size=14,
            body_size=11.5,
            align="left",
            accent=color,
        )
        g.arrow(242, y + 30, 286, y + 30, color=color, sw=1.5)

    # Folder
    g.box(286, 94, 410, 404, fill=k.WHITE, stroke="#94A3B8", shadow=True)
    g.box(287, 95, 408, 62, fill=k.SLATE_DARK, stroke="none", rx=11)
    g.text(
        306,
        123,
        "recordings/<session-id>/",
        size=15.2,
        fill=k.WHITE,
        weight=700,
    )
    g.text(
        306,
        145,
        "Files remain .part until they are finalized.",
        size=11.3,
        fill="#CBD5E1",
    )

    rows = [
        ([k.BLUE], "session.json", "manifest"),
        ([k.VIOLET], "cam0-<epoch>-000.mp4", "video"),
        ([k.VIOLET], "cam0-<epoch>-000.jpg", "thumbnail"),
        ([k.VIOLET], "cam0-<epoch>.timing", "frame timing"),
        ([k.VIOLET, k.AMBER], "audio.wav · audio.timing", "optional"),
        ([k.GREEN], "imu0.rgimu · imu1.rgimu", "IMU blocks"),
        ([k.TEAL], "tof.rgtof", "depth frames"),
    ]
    for index, (tags, filename, detail) in enumerate(rows):
        y = 174 + index * 41
        g.box(300, y, 382, 36, fill=k.WHITE if index % 2 == 0 else k.PANEL, stroke=k.DIVIDER, rx=7, sw=1)
        for tag_index, color in enumerate(tags):
            g.box(310 + tag_index * 9, y + 11, 4, 14, fill=color, stroke="none", rx=2)
        name_x = 320 + len(tags) * 9
        g.text(
            name_x,
            y + 23,
            filename,
            size=12.3,
            fill=k.INK,
            weight=600,
        )
        g.text(
            670,
            y + 23,
            detail,
            size=11.1,
            fill=k.MUTED,
            anchor="end",
        )

    # Readers
    g.section_label(736, 102, "Readers", color=k.MUTED)
    readers = [
        (132, "files.list", "browse sessions and storage", k.BLUE_SOFT, k.BLUE),
        (244, "REST /v1/files", "download · resume · export", k.GREEN_SOFT, k.GREEN),
        (356, "SDK & analysis", "decode · inspect · process", k.SLATE_SOFT, k.BORDER),
    ]
    for y, title, role, fill, stroke in readers:
        g.node(
            738,
            y,
            198,
            60,
            title,
            role,
            fill=fill,
            stroke=stroke,
            title_color=k.BLUE_DARK if title == "files.list" else k.INK,
            title_size=14,
            body_size=11.3,
        )

    # Folder -> readers branch
    g.path([(696, 286), (716, 286)], color=k.MUTED, sw=1.5, end_arrow=False)
    for center, color in ((162, k.BLUE), (274, k.GREEN), (386, k.SLATE)):
        g.line(716, 286, 716, center, color=color, sw=1.5)
        g.arrow(716, center, 738, center, color=color, sw=1.5)
    g.text(706, 268, "read", size=11, fill=k.MUTED, anchor="end", weight=600)

    # Clock contract
    g.box(24, 514, 912, 52, fill=k.GREEN_SOFT, stroke="#BBF7D0")
    g.centered_text(
        480,
        537,
        "All tracks use the same monotonic clock.",
        size=12.7,
        fill=k.GREEN_DARK,
        weight=700,
    )
    g.centered_text(
        480,
        555,
        "session.json anchors that clock to wall time and lists every finalized file.",
        size=11.8,
        fill=k.GREEN_DARK,
    )
    return g


draw().save("session-files")
