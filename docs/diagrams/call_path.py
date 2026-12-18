"""Synchronous call path and asynchronous event completion."""

import diagramkit as k


def label_box(
    g: k.SVG,
    x: float,
    y: float,
    value: str,
    *,
    fill: str,
    color: str = k.BODY,
    size: float = 11.8,
) -> None:
    width = k.text_width(value, size, 500) + 14
    g.box(x - width / 2, y - 16, width, 21, fill=fill, stroke="none", rx=6)
    g.centered_text(x, y, value, size=size, fill=color, weight=500)


def draw() -> k.SVG:
    g = k.SVG(
        614,
        title="Control call path and event delivery",
        description=(
            "A call enters through HTTP, WebSocket, or BLE, passes authentication and "
            "validation in regogglesd, then reaches the owning service through ubus. "
            "Long-running work returns accepted and reports completion as events."
        ),
    )

    # Region backgrounds
    g.box(24, 94, 912, 270, fill=k.PANEL, stroke=k.DIVIDER)
    g.box(24, 378, 912, 184, fill=k.GREEN_SOFT, stroke="#BBF7D0")

    g.section_label(40, 116, "Synchronous call path", color=k.MUTED)
    g.text(
        920,
        116,
        "fast result, or accepted response",
        size=11.8,
        fill=k.MUTED,
        anchor="end",
    )
    g.section_label(
        40,
        400,
        "Asynchronous completion and state replication",
        color=k.GREEN_DARK,
    )

    # Participants
    participants = [
        (44, 170, "Client", ["console · SDK · BLE host"], k.SLATE_SOFT, k.BORDER),
        (252, 216, "regogglesd", ["gateway"], k.BLUE_SOFT, k.BLUE),
        (520, 128, "ubus", ["bus"], k.SLATE_DARK, k.SLATE_DARK),
        (704, 212, "Owning service", ["state + hardware access"], k.GREEN_SOFT, k.GREEN),
    ]
    centers = (129, 360, 584, 810)
    for (x, width, title, sub, fill, stroke), center in zip(participants, centers):
        if title == "ubus":
            g.box(x, 24, width, 56, fill=fill, stroke=stroke, rx=12)
            g.centered_text(center, 47, title, size=15, fill=k.WHITE, weight=700)
            g.centered_text(center, 65, sub[0], size=11, fill="#CBD5E1")
        else:
            g.node(
                x,
                24,
                width,
                56,
                title,
                sub,
                fill=fill,
                stroke=stroke,
                title_size=14.5,
                body_size=11,
                title_color=k.BLUE_DARK if title == "regogglesd" else k.INK,
            )

    # Lifelines
    for center in centers:
        g.line(center, 82, center, 540, color=k.DIVIDER, sw=1.4, dash="5 6")

    # Request
    g.arrow(129, 142, 360, 142, color=k.BLUE, sw=1.8)
    label_box(
        g,
        245,
        139,
        "POST /v1/call · JSON envelope (or BLE call frame)",
        fill=k.PANEL,
        color=k.BLUE_DARK,
        size=11.5,
    )

    # Gateway validation
    g.box(273, 166, 174, 38, fill=k.WHITE, stroke="#BFDBFE", rx=9)
    g.centered_text(
        360,
        190,
        "auth → role → schema validation",
        size=11.8,
        fill=k.BLUE_DARK,
        weight=600,
    )

    # Invoke
    g.arrow(360, 238, 512, 238, color=k.SLATE, sw=1.7)
    g.arrow(576, 238, 704, 238, color=k.SLATE, sw=1.7)
    label_box(
        g,
        448,
        235,
        "invoke object.method(args)",
        fill=k.PANEL,
        color=k.SLATE_DARK,
    )
    label_box(
        g,
        670,
        235,
        "invoke",
        fill=k.PANEL,
        color=k.SLATE_DARK,
    )

    # Reply
    g.arrow(704, 292, 592, 292, color=k.GREEN, sw=1.7)
    g.arrow(576, 292, 360, 292, color=k.GREEN, sw=1.7)
    label_box(
        g,
        463,
        289,
        "reply: {result} or {error, message}",
        fill=k.PANEL,
        color=k.GREEN_DARK,
    )
    label_box(
        g,
        684,
        289,
        "bus status",
        fill=k.PANEL,
        color=k.GREEN_DARK,
    )

    # Response
    g.arrow(360, 338, 129, 338, color=k.BLUE, sw=1.8)
    label_box(
        g,
        244,
        335,
        "{result} or {accepted: true, id}",
        fill=k.PANEL,
        color=k.BLUE_DARK,
    )

    # Events
    g.arrow(704, 437, 592, 437, color=k.GREEN, sw=1.7)
    g.arrow(576, 437, 360, 437, color=k.GREEN, sw=1.7)
    label_box(
        g,
        466,
        434,
        "X.state event · complete snapshot",
        fill=k.GREEN_SOFT,
        color=k.GREEN_DARK,
    )
    label_box(
        g,
        682,
        434,
        "broadcast",
        fill=k.GREEN_SOFT,
        color=k.GREEN_DARK,
    )

    g.arrow(360, 486, 129, 486, color=k.GREEN, sw=1.8, dash="6 4")
    label_box(
        g,
        245,
        483,
        "WebSocket /v1/events  or  BLE bt.events",
        fill=k.GREEN_SOFT,
        color=k.GREEN_DARK,
        size=11.5,
    )

    g.text(
        918,
        512,
        "Events are not replayed after disconnect.",
        size=11.5,
        fill=k.GREEN_DARK,
        anchor="end",
    )
    g.text(
        918,
        530,
        "Fetch X.status once, then rely on state events.",
        size=11.5,
        fill=k.GREEN_DARK,
        anchor="end",
    )
    g.text(
        918,
        548,
        "Capabilities come from api.manifest.",
        size=11.5,
        fill=k.GREEN_DARK,
        anchor="end",
    )

    g.text(
        40,
        582,
        "The gateway validates and routes only. It never relays sensor samples or media bytes.",
        size=12.2,
        fill=k.MUTED,
    )
    return g


draw().save("call-path")
