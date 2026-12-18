"""IMU pipeline: sensors, events, and recording."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        420,
        title="IMU pipeline",
        description=(
            "Two 6-DOF IMUs feed the lsm6dsv IIO drivers and sensord. Samples are "
            "read on demand, streamed as imu.samples events, or recorded into "
            ".rgimu files; camera frames synchronize through DEN."
        ),
    )
    g.text(42, 44, "IMU pipeline", size=20, fill=k.INK, weight=700)
    g.text(
        42,
        66,
        "Two 6-DOF sensors share one driver path; each can be read, streamed, or recorded.",
        size=12,
        fill=k.MUTED,
    )

    g.box(24, 96, 220, 180, fill=k.GREEN_SOFT, stroke="#BBF7D0")
    g.section_label(40, 120, "Sensors", color=k.GREEN_DARK)
    g.node(
        40,
        132,
        188,
        60,
        "IMU 0",
        "on-board · TWI2 0x6A",
        fill=k.WHITE,
        stroke="#BBF7D0",
        title_color=k.GREEN_DARK,
        body_color=k.GREEN_DARK,
        title_size=13.5,
        body_size=10.6,
        accent=k.GREEN,
    )
    g.node(
        40,
        200,
        188,
        60,
        "IMU 1",
        "expansion · TWI2 0x6B",
        fill=k.WHITE,
        stroke="#BBF7D0",
        title_color=k.GREEN_DARK,
        body_color=k.GREEN_DARK,
        title_size=13.5,
        body_size=10.6,
        accent=k.GREEN,
    )
    g.arrow(244, 186, 290, 186, color=k.GREEN, sw=1.8)
    g.node(
        290,
        138,
        200,
        96,
        "IIO · lsm6dsv",
        ["kernel driver", "DEN / FSYNC with camera"],
        fill=k.WHITE,
        stroke=k.BORDER,
        title_color=k.INK,
        body_color=k.MUTED,
        title_size=13.5,
        body_size=10.6,
        accent=k.GREEN,
    )
    g.arrow(490, 186, 536, 186, color=k.GREEN, sw=1.8)
    g.node(
        536,
        138,
        160,
        96,
        "sensord",
        ["events", "capture writer"],
        fill=k.WHITE,
        stroke=k.BORDER,
        title_color=k.INK,
        body_color=k.MUTED,
        title_size=13.5,
        body_size=10.6,
        accent=k.GREEN,
    )
    g.arrow(696, 186, 742, 186, color=k.GREEN, sw=1.8)

    outputs = [
        (742, 100, "sensor.imu.read", "single sample"),
        (742, 160, "imu.samples", "live event stream"),
        (742, 220, "imuN.rgimu", "capture recording"),
    ]
    for x, y, title, note in outputs:
        g.node(
            x,
            y,
            194,
            52,
            title,
            note,
            fill=k.GREEN_SOFT,
            stroke="none",
            title_color=k.GREEN_DARK,
            body_color=k.GREEN_DARK,
            title_size=12.6,
            body_size=10.2,
            accent=k.GREEN,
        )

    g.box(24, 300, 912, 94, fill=k.PANEL, stroke=k.DIVIDER)
    g.section_label(40, 324, "Notes", color=k.MUTED)
    g.lines(
        40,
        350,
        [
            "Defaults: 120 Hz ODR; live streaming and recording on the same IMU are mutually exclusive.",
            "On the current bench unit imu1's INT1 line (PD8) does not trigger; the host bridge falls back to polling.",
            "IMU samples carry their own device timestamps on the same boot-time clock as video and audio.",
        ],
        size=11.4,
        fill=k.BODY,
        gap=1.5,
    )
    return g


if __name__ == "__main__":
    print(draw().save("imu-pipeline"))
