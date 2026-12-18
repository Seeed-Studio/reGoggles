"""ToF depth pipeline."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        400,
        title="ToF depth pipeline",
        description=(
            "The optional VL53L9 ToF module feeds VIN4 through a pass-through path "
            "and tofd; outputs are tof.samples events, frame.bin, and .rgtof capture. "
            "It shares the MIPI path with Camera 1."
        ),
    )
    g.text(42, 44, "ToF depth pipeline", size=20, fill=k.INK, weight=700)
    g.text(
        42,
        66,
        "The optional ToF module on the general expansion port publishes samples, frames, and .rgtof.",
        size=12,
        fill=k.MUTED,
    )

    g.node(
        24,
        110,
        180,
        110,
        "VL53L9",
        ["54 × 42 depth field", "MIPI · I2C control"],
        fill=k.TEAL_SOFT,
        stroke="none",
        title_color=k.TEAL_DARK,
        body_color=k.TEAL_DARK,
        title_size=14,
        body_size=10.6,
        accent=k.TEAL,
    )
    g.arrow(204, 165, 250, 165, color=k.TEAL, sw=1.8)
    g.node(
        250,
        110,
        190,
        110,
        "VIN4 · VIPP4",
        ["RAW8 pass-through", "30 fps"],
        fill=k.WHITE,
        stroke=k.BORDER,
        title_color=k.INK,
        body_color=k.MUTED,
        title_size=13.5,
        body_size=10.6,
        accent=k.TEAL,
    )
    g.arrow(440, 165, 486, 165, color=k.TEAL, sw=1.8)
    g.node(
        486,
        110,
        170,
        110,
        "tofd",
        ["stream control", "frame + samples"],
        fill=k.WHITE,
        stroke=k.BORDER,
        title_color=k.INK,
        body_color=k.MUTED,
        title_size=13.5,
        body_size=10.6,
        accent=k.TEAL,
    )
    g.arrow(656, 165, 702, 165, color=k.TEAL, sw=1.8)

    outputs = [
        (702, 96, "tof.samples", "nearest zone · distance"),
        (702, 156, "/v1/tof/frame.bin", "latest full frame"),
        (702, 216, "tofN.rgtof", "capture recording"),
    ]
    for x, y, title, note in outputs:
        g.node(
            x,
            y,
            234,
            52,
            title,
            note,
            fill=k.TEAL_SOFT,
            stroke="none",
            title_color=k.TEAL_DARK,
            body_color=k.TEAL_DARK,
            title_size=12.6,
            body_size=10.2,
            accent=k.TEAL,
        )

    g.box(24, 286, 912, 94, fill=k.PANEL, stroke=k.DIVIDER)
    g.section_label(40, 310, "Constraints", color=k.MUTED)
    g.lines(
        40,
        336,
        [
            "The ToF module and Camera 1 share a MIPI path: stop one before starting the other.",
            "Do not combine tof and video1 in the same capture session; camera 0 can run with ToF.",
            "The module is hot-pluggable and re-registers on power-up; start streaming after it appears in tof.status.",
        ],
        size=11.4,
        fill=k.BODY,
        gap=1.5,
    )
    return g


if __name__ == "__main__":
    print(draw().save("tof-pipeline"))
