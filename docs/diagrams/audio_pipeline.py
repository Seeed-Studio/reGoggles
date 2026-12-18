"""Audio capture and playback pipeline."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        440,
        title="Audio pipeline",
        description=(
            "Three microphones feed the WQ7036AX TDM codec; ALSA provides a 16 kHz "
            "four-slot capture to media-pipeline and audiod. Playback goes back to "
            "the speakers through the companion chip."
        ),
    )
    g.text(42, 44, "Audio pipeline", size=20, fill=k.INK, weight=700)
    g.text(
        42,
        66,
        "Three microphones and two speakers are managed through the WQ7036AX companion chip.",
        size=12,
        fill=k.MUTED,
    )

    g.box(24, 96, 200, 190, fill=k.AMBER_SOFT, stroke="#FED7AA")
    g.section_label(40, 120, "Microphones", color=k.AMBER_DARK)
    for i, label in enumerate(["Left (slot 0)", "Right (slot 1)", "Middle (slot 2)"]):
        g.chip(40, 132 + i * 46, label, fill=k.WHITE, stroke="#FED7AA", color=k.AMBER_DARK, size=11.2, height=30, pad=10)

    g.arrow(224, 150, 268, 150, color=k.AMBER, sw=1.8)
    g.node(
        268,
        106,
        170,
        100,
        "WQ7036AX",
        ["TDM codec", "16 kHz · 4 slots"],
        fill=k.AMBER_SOFT,
        stroke="none",
        title_color=k.AMBER_DARK,
        body_color=k.AMBER_DARK,
        title_size=14,
        body_size=10.8,
        accent=k.AMBER,
    )
    g.arrow(438, 156, 480, 156, color=k.AMBER, sw=1.8)
    g.node(
        480,
        106,
        160,
        100,
        "ALSA",
        ["hw:0,0 capture", "single subscriber"],
        fill=k.WHITE,
        stroke=k.BORDER,
        title_color=k.INK,
        body_color=k.MUTED,
        title_size=14,
        body_size=10.8,
        accent=k.AMBER,
    )
    g.arrow(640, 156, 682, 156, color=k.AMBER, sw=1.8)
    g.node(
        682,
        106,
        254,
        100,
        "media-pipeline · audiod",
        ["recording · capture session", "playback · volume · mic select"],
        fill=k.WHITE,
        stroke=k.BORDER,
        title_color=k.INK,
        body_color=k.MUTED,
        title_size=13.5,
        body_size=10.8,
        accent=k.AMBER,
    )

    # Outputs
    g.section_label(24, 322, "Outputs", color=k.MUTED)
    g.node(
        24,
        334,
        300,
        76,
        "Capture session",
        ["WAV 4-channel + audio.timing", "or AAC stereo inside MP4"],
        fill=k.AMBER_SOFT,
        stroke="none",
        title_color=k.AMBER_DARK,
        body_color=k.AMBER_DARK,
        title_size=13,
        body_size=10.8,
        accent=k.AMBER,
    )
    g.node(
        344,
        334,
        300,
        76,
        "Speakers",
        ["audiod playback", "volume and selection"],
        fill=k.WHITE,
        stroke=k.BORDER,
        title_color=k.INK,
        body_color=k.MUTED,
        title_size=13,
        body_size=10.8,
        accent=k.AMBER,
    )
    g.text(
        664,
        370,
        "No live audio stream endpoint:\nrecord, download, then play.",
        size=11,
        fill=k.MUTED,
    )
    return g


if __name__ == "__main__":
    print(draw().save("audio-pipeline"))
