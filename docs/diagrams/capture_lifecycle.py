"""Capture session lifecycle and failure branches."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        610,
        title="Capture session lifecycle",
        description=(
            "A capture session moves from starting to recording to closed. Video starts "
            "first, IMU follows after video is writing, tracks are monitored, and any "
            "track failure moves the session to interrupted."
        ),
    )

    # State rail
    g.box(24, 18, 912, 56, fill=k.PANEL, stroke=k.DIVIDER)
    g.section_label(40, 51, "State", color=k.MUTED)
    x = 108
    x = g.pill(x, 34, "starting", fill=k.BLUE, size=11.5) + 30
    g.arrow(x - 22, 46, x - 8, 46, color=k.FAINT, sw=1.5)
    x = g.pill(x, 34, "recording", fill=k.GREEN, size=11.5) + 30
    g.arrow(x - 22, 46, x - 8, 46, color=k.FAINT, sw=1.5)
    x = g.pill(x, 34, "closed", fill=k.SLATE, size=11.5) + 30
    g.text(
        666,
        50,
        "failure at any point",
        size=11.5,
        fill=k.RED_DARK,
        anchor="end",
    )
    g.arrow(676, 46, 704, 46, color=k.RED, sw=1.5)
    g.pill(712, 34, "interrupted", fill=k.RED, size=11.5)

    # Timeline
    cards = [
        (
            "1 · capture.start",
            "accepted in ~0.1–0.25 s",
            [
                "allocate session folder",
                "write starting manifest",
                "claim one session slot",
            ],
            k.BLUE,
        ),
        (
            "2 · Start video + audio",
            "video track first",
            [
                "start camera if idle",
                "attach AAC or WAV path",
                "cold start takes 2–4 s",
            ],
            k.BLUE,
        ),
        (
            "3 · First frames",
            "recording begins",
            [
                "MP4 + timing + thumbnail",
                "duration timer starts",
                "shared clock anchored",
            ],
            k.BLUE,
        ),
        (
            "4 · Attach IMU + ToF",
            "selected side tracks",
            [
                "IMU starts 1 s after video",
                "ToF joins when requested",
                "all tracks share boottime",
            ],
            k.BLUE,
        ),
        (
            "5 · Monitor + finish",
            "checks every 2 s",
            [
                "verify each track is alive",
                "stop or timer expires",
                "reverse stop, finalize manifest",
            ],
            k.GREEN,
        ),
    ]
    for index, (title, timing, lines, accent) in enumerate(cards):
        x = 24 + index * 180
        g.box(x, 98, 168, 132, fill=k.WHITE, stroke=k.BORDER, shadow=index == 0)
        g.box(x, 98, 168, 5, fill=accent, stroke="none", rx=2.5)
        g.text(x + 14, 128, title, size=13.5, fill=k.INK, weight=700)
        g.text(x + 14, 148, timing, size=11.2, fill=accent, weight=600)
        g.lines(x + 14, 174, lines, size=11.1, fill=k.BODY, gap=1.48)
        if index < 4:
            g.arrow(x + 170, 164, x + 180, 164, color=k.FAINT, sw=1.4)

    # Monitoring strip
    g.box(24, 250, 912, 40, fill=k.SLATE_SOFT, stroke=k.DIVIDER)
    g.centered_text(
        480,
        276,
        "While recording, the gateway verifies every requested track. A disappeared track ends the session.",
        size=12.5,
        fill=k.BODY,
        weight=500,
    )

    # Outcomes
    g.arrow(234, 290, 234, 314, color=k.GREEN, sw=1.7)
    g.node(
        24,
        314,
        442,
        144,
        "closed",
        [
            "capture.stop or duration_s reached",
            "stops IMU / ToF / audio / video in reverse order",
            "writes the final session.json",
            "emits capture.state with active:false and state:closed",
        ],
        fill=k.GREEN_SOFT,
        stroke="#BBF7D0",
        title_color=k.GREEN_DARK,
        body_color=k.GREEN_DARK,
        title_size=16,
        body_size=12,
        align="left",
        accent=k.GREEN,
    )

    g.arrow(726, 290, 726, 314, color=k.RED, sw=1.7, dash="5 4")
    g.node(
        494,
        314,
        442,
        144,
        "interrupted",
        [
            "a track disappears or the media process exits",
            "remaining tracks are stopped",
            "session.json records the track and reason",
            "emits capture.state with state:interrupted",
        ],
        fill=k.RED_SOFT,
        stroke="#FECACA",
        title_color=k.RED_DARK,
        body_color=k.RED_DARK,
        title_size=16,
        body_size=12,
        align="left",
        accent=k.RED,
    )

    # Restart/recovery note
    g.box(24, 480, 912, 94, fill=k.BLUE_SOFT, stroke="#BFDBFE")
    g.text(42, 506, "Gateway restart", size=14.5, fill=k.BLUE_DARK, weight=700)
    g.text(
        42,
        531,
        "All requested tracks are still alive → adopt the session and resume monitoring.",
        size=12,
        fill=k.BLUE_DARK,
    )
    g.text(
        42,
        552,
        "A starting-only session or a missing track → stop what remains and finalize as interrupted.",
        size=12,
        fill=k.BLUE_DARK,
    )
    return g


draw().save("capture-lifecycle")
