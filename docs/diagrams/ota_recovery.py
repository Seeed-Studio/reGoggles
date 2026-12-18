"""Main-board A/B OTA and recovery flow."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        470,
        title="A/B update and recovery flow",
        description=(
            "An uploaded image installs into the inactive slot. On the next boot "
            "the slot is confirmed after a healthy run, otherwise rollback or the "
            "USB FEL recovery path takes over."
        ),
    )
    g.text(42, 44, "A/B update and recovery", size=20, fill=k.INK, weight=700)
    g.text(
        42,
        66,
        "Updates never overwrite the running slot; an unhealthy boot falls back, and a dead board enters USB FEL.",
        size=12,
        fill=k.MUTED,
    )

    steps = [
        (24, "1 · Upload", ["POST /v1/ota/upload", ".swu in the upload area"]),
        (196, "2 · Install", ["ota.install.local", "write the inactive slot"]),
        (368, "3 · Reboot", ["switch boot slot", "bootcount armed"]),
        (540, "4 · Verify", ["health check", "confirm the new slot"]),
    ]
    for i, (x, title, lines) in enumerate(steps):
        g.node(
            x,
            110,
            158,
            96,
            title,
            lines,
            fill=k.BLUE_SOFT,
            stroke="none",
            title_color=k.BLUE_DARK,
            body_color=k.BLUE_DARK,
            title_size=13.2,
            body_size=10.2,
            accent=k.BLUE,
        )
        if i < len(steps) - 1:
            g.arrow(x + 158, 158, x + 172, 158, color=k.BLUE, sw=1.8)

    g.arrow(540 + 79, 206, 540 + 79, 250, color=k.GREEN, sw=1.8)
    g.node(
        500,
        250,
        280,
        66,
        "Healthy boot → confirmed",
        "bootcount cleared, slot becomes active",
        fill=k.GREEN_SOFT,
        stroke="none",
        title_color=k.GREEN_DARK,
        body_color=k.GREEN_DARK,
        title_size=13,
        body_size=10.2,
        accent=k.GREEN,
    )

    g.arrow(160, 206, 160, 250, color=k.AMBER, sw=1.8, dash="5 4")
    g.node(
        24,
        250,
        420,
        66,
        "Failed boot → rollback",
        "bootcount reaches the limit: switch to the previous slot",
        fill=k.AMBER_SOFT,
        stroke="none",
        title_color=k.AMBER_DARK,
        body_color=k.AMBER_DARK,
        title_size=13,
        body_size=10.2,
        accent=k.AMBER,
    )

    g.arrow(230, 316, 230, 360, color=k.RED, sw=1.8, dash="5 4")
    g.node(
        24,
        360,
        360,
        66,
        "Both slots fail → USB FEL",
        "the board waits in efex; flash a verified image",
        fill=k.RED_SOFT,
        stroke="none",
        title_color=k.RED_DARK,
        body_color=k.RED_DARK,
        title_size=13,
        body_size=10.2,
        accent=k.RED,
    )

    g.node(
        500,
        360,
        436,
        66,
        "Manual recovery",
        "ota.rollback · sys.reboot {mode:\"efex\"} · factory reset",
        fill=k.PANEL,
        stroke=k.BORDER,
        title_color=k.INK,
        body_color=k.MUTED,
        title_size=13,
        body_size=10.2,
        accent=k.SLATE,
    )
    return g


if __name__ == "__main__":
    print(draw().save("ota-recovery"))
