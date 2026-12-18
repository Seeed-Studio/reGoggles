"""USB gadget composition: NCM network and adb on the same port."""

import diagramkit as k


def draw() -> k.SVG:
    g = k.SVG(
        500,
        title="USB network and adb gadget",
        description=(
            "The USB Type-C port exposes a CDC NCM network and a FunctionFS adb "
            "interface at the same time. adb is linked first, then NCM; the "
            "usb-noadb marker turns adb off while the network stays up."
        ),
    )
    g.text(42, 44, "USB network and adb on one port", size=20, fill=k.INK, weight=700)
    g.text(
        42,
        66,
        "The device is always a USB network; adb debugging runs next to it by default and can be switched off.",
        size=12,
        fill=k.MUTED,
    )

    # Host
    g.node(
        24,
        110,
        190,
        170,
        "USB host",
        ["Linux · macOS · Windows", "cdc_ncm driver", "adb client"],
        fill=k.BLUE_SOFT,
        stroke="none",
        title_color=k.BLUE_DARK,
        body_color=k.BLUE_DARK,
        title_size=14.5,
        body_size=10.8,
        accent=k.BLUE,
    )
    g.arrow(214, 195, 270, 195, color=k.BLUE, sw=2)
    g.text(240, 182, "USB-C", size=11, fill=k.BLUE_DARK, weight=700, anchor="middle")

    # Gadget
    g.box(270, 96, 400, 260, fill=k.WHITE, stroke=k.BORDER, shadow=True)
    g.section_label(288, 122, "ConfigFS gadget g1", color=k.MUTED)
    g.node(
        288,
        136,
        170,
        92,
        "ncm.usb0",
        ["CDC NCM function", "bulk IN / OUT + int"],
        fill=k.GREEN_SOFT,
        stroke="none",
        title_color=k.GREEN_DARK,
        body_color=k.GREEN_DARK,
        title_size=13.2,
        body_size=10.4,
        accent=k.GREEN,
    )
    g.node(
        482,
        136,
        170,
        92,
        "ffs.adb",
        ["FunctionFS adb", "bulk IN / OUT"],
        fill=k.AMBER_SOFT,
        stroke="none",
        title_color=k.AMBER_DARK,
        body_color=k.AMBER_DARK,
        title_size=13.2,
        body_size=10.4,
        accent=k.AMBER,
    )
    g.text(288, 252, "link order:  ffs.adb  →  ncm.usb0", size=11.2, fill=k.MUTED, weight=600)
    g.text(
        288,
        270,
        "The UDC has ep1/ep2 bulk and ep3 interrupt on this SoC.",
        size=10.6,
        fill=k.MUTED,
    )
    g.box(288, 286, 364, 50, fill=k.SLATE_SOFT, stroke="none", rx=10)
    g.text(300, 306, "usb-noadb marker", size=11, fill=k.SLATE_DARK, weight=700)
    g.text(300, 324, "adb off, NCM stays up; factory reset removes the marker", size=10.5, fill=k.SLATE_DARK)

    # Device side
    g.arrow(670, 214, 716, 214, color=k.GREEN, sw=1.8)
    g.node(
        716,
        100,
        220,
        80,
        "usb0 · 192.168.9.1",
        ["host at 192.168.9.2", "udhcpd · HTTP API"],
        fill=k.GREEN_SOFT,
        stroke="none",
        title_color=k.GREEN_DARK,
        body_color=k.GREEN_DARK,
        title_size=13,
        body_size=10.4,
        accent=k.GREEN,
    )
    g.node(
        716,
        192,
        220,
        80,
        "adbd",
        ["root shell on the host", "started by usb-mode.sh"],
        fill=k.AMBER_SOFT,
        stroke="none",
        title_color=k.AMBER_DARK,
        body_color=k.AMBER_DARK,
        title_size=13,
        body_size=10.4,
        accent=k.AMBER,
    )
    g.text(
        716,
        304,
        "adb: true / false through sys.usb.mode",
        size=10.6,
        fill=k.MUTED,
    )
    g.text(
        716,
        322,
        "or the console switch",
        size=10.6,
        fill=k.MUTED,
    )

    g.text(
        42,
        400,
        "The USB network uses a /32 address so it can share 192.168.9.1 with the Wi-Fi hotspot.",
        size=11,
        fill=k.FAINT,
    )
    g.text(
        42,
        422,
        "Changing  sys.usb.mode  re-enumerates USB; an open USB connection drops for a few seconds.",
        size=11,
        fill=k.FAINT,
    )
    return g


if __name__ == "__main__":
    print(draw().save("usb-gadget"))
