"""Authority and exclusion rules for shared resources."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        652,
        title="Exclusive resource ownership",
        description=(
            "Every exclusive resource has one authoritative owner. Callers request access "
            "through that owner, which checks and claims the resource in its serialized "
            "control path. Conflicts return HTTP 409 E_STATE."
        ),
    )

    g.box(24, 18, 912, 66, fill=k.SLATE_SOFT, stroke=k.DIVIDER)
    g.text(
        42,
        51,
        "One owner per exclusive resource",
        size=20,
        fill=k.INK,
        weight=700,
    )
    g.text(
        42,
        70,
        "Owners serialize checks and claims. Other services ask the owner instead of coordinating with shared locks.",
        size=12,
        fill=k.MUTED,
    )

    g.section_label(40, 111, "Exclusive resource", color=k.MUTED)
    g.section_label(506, 111, "Authoritative owner", color=k.MUTED)

    rows = [
        ("Capture session (one per device)", "regogglesd · capture orchestrator", k.BLUE),
        ("Video recording (one camera set)", "camerad", k.VIOLET),
        ("Shared audio capture (hw:0,0)", "media-pipeline with video · audiod audio-only", k.AMBER),
        ("IMU live lease or recording (per IMU)", "sensord", k.GREEN),
        ("ToF live stream or recording", "tofd", k.TEAL),
        ("Wi-Fi scan · connection · hotspot", "sysd", k.BLUE),
        ("Firmware install (board or companion)", "otad", k.RED),
        ("Expansion power · Bluetooth pairing", "sysd through the companion driver", k.AMBER),
        ("Input focus stack", "inputd", k.SLATE),
        ("Deleting an active capture session", "regogglesd · file library", k.BLUE),
    ]

    for index, (resource, owner, color) in enumerate(rows):
        y = 122 + index * 45
        g.box(24, y, 438, 40, fill=k.WHITE, stroke=k.DIVIDER, rx=8)
        g.box(24, y, 5, 40, fill=color, stroke="none", rx=2.5)
        g.text(42, y + 25, resource, size=12.7, fill=k.INK, weight=600)
        g.box(486, y, 450, 40, fill=k.PANEL, stroke=k.BORDER, rx=8)
        g.text(502, y + 25, owner, size=12.4, fill=k.BODY, weight=500)

    g.box(24, 590, 912, 46, fill=k.BLUE_SOFT, stroke="#BFDBFE")
    g.text(
        42,
        611,
        "Conflict path",
        size=12.4,
        fill=k.BLUE_DARK,
        weight=700,
    )
    g.text(
        126,
        611,
        "request  →  owner checks and claims  →  ok, or HTTP 409 E_STATE",
        size=12.1,
        fill=k.BLUE_DARK,
        weight=500,
    )
    g.text(
        42,
        629,
        "No cross-service file locks: the authoritative state stays inside the owning service.",
        size=11.4,
        fill=k.BLUE_DARK,
    )
    return g


draw().save("resource-ownership")
