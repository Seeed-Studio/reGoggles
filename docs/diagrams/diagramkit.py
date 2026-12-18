"""Shared SVG helpers for the public reGoggles documentation diagrams."""

from __future__ import annotations

import html
import math
import pathlib


WIDTH = 960

FONT = (
    "Inter, -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, "
    "'Helvetica Neue', Arial, sans-serif"
)

INK = "#0F172A"
BODY = "#334155"
MUTED = "#64748B"
FAINT = "#94A3B8"
BORDER = "#CBD5E1"
DIVIDER = "#E2E8F0"
PANEL = "#F8FAFC"
WHITE = "#FFFFFF"

GREEN = "#2E8B3A"
GREEN_DARK = "#216E2C"
GREEN_SOFT = "#ECFDF3"

BLUE = "#2563EB"
BLUE_DARK = "#1D4ED8"
BLUE_SOFT = "#EFF6FF"

VIOLET = "#7C3AED"
VIOLET_DARK = "#5B21B6"
VIOLET_SOFT = "#F5F3FF"

AMBER = "#C2670A"
AMBER_DARK = "#8A4705"
AMBER_SOFT = "#FFF7ED"

RED = "#DC2626"
RED_DARK = "#991B1B"
RED_SOFT = "#FEF2F2"

TEAL = "#0F766E"
TEAL_DARK = "#115E59"
TEAL_SOFT = "#F0FDFA"

SLATE = "#334155"
SLATE_DARK = "#1E293B"
SLATE_SOFT = "#F1F5F9"

OUT = pathlib.Path(__file__).resolve().parent.parent / "public" / "diagrams"


def esc(value: object) -> str:
    return html.escape(str(value), quote=True)


def text_width(value: str, size: float, weight: int = 400) -> float:
    width = 0.0
    for char in value:
        if char == " ":
            width += 0.28
        elif char in "·•":
            width += 0.36
        elif char in "ilI.,:;|!":
            width += 0.28
        elif char.isupper() or char.isdigit():
            width += 0.62
        elif char in "mwMW@":
            width += 0.78
        else:
            width += 0.52
    if weight >= 600:
        width *= 1.025
    return width * size


class SVG:
    def __init__(
        self,
        height: int,
        *,
        width: int = WIDTH,
        title: str = "",
        description: str = "",
    ) -> None:
        self.w = width
        self.h = height
        self.title = title
        self.description = description
        self.parts: list[str] = []

    def box(
        self,
        x: float,
        y: float,
        w: float,
        h: float,
        *,
        fill: str = WHITE,
        stroke: str = BORDER,
        sw: float = 1.25,
        rx: float = 12,
        dash: str | None = None,
        shadow: bool = False,
    ) -> None:
        attrs = [
            f'x="{x}"',
            f'y="{y}"',
            f'width="{w}"',
            f'height="{h}"',
            f'rx="{rx}"',
            f'fill="{fill}"',
            f'stroke="{stroke}"',
            f'stroke-width="{sw}"',
        ]
        if dash:
            attrs.append(f'stroke-dasharray="{dash}"')
        if shadow:
            attrs.append('filter="url(#card-shadow)"')
        self.parts.append("<rect " + " ".join(attrs) + "/>")

    def line(
        self,
        x1: float,
        y1: float,
        x2: float,
        y2: float,
        *,
        color: str = MUTED,
        sw: float = 1.5,
        dash: str | None = None,
    ) -> None:
        attrs = [
            f'x1="{x1}"',
            f'y1="{y1}"',
            f'x2="{x2}"',
            f'y2="{y2}"',
            f'stroke="{color}"',
            f'stroke-width="{sw}"',
            'stroke-linecap="round"',
        ]
        if dash:
            attrs.append(f'stroke-dasharray="{dash}"')
        self.parts.append("<line " + " ".join(attrs) + "/>")

    def arrow(
        self,
        x1: float,
        y1: float,
        x2: float,
        y2: float,
        *,
        color: str = MUTED,
        sw: float = 1.6,
        dash: str | None = None,
        both: bool = False,
        head: float = 9,
    ) -> None:
        angle = math.atan2(y2 - y1, x2 - x1)
        bx = x2 - head * 0.8 * math.cos(angle)
        by = y2 - head * 0.8 * math.sin(angle)
        self.line(x1, y1, bx, by, color=color, sw=sw, dash=dash)

        ends = [(x2, y2, angle)]
        if both:
            ex = x1 + head * 0.8 * math.cos(angle)
            ey = y1 + head * 0.8 * math.sin(angle)
            self.line(x1, y1, ex, ey, color=color, sw=sw, dash=dash)
            ends.append((x1, y1, angle + math.pi))

        for px, py, heading in ends:
            p1 = (
                px - head * math.cos(heading) + head * 0.42 * math.sin(heading),
                py - head * math.sin(heading) - head * 0.42 * math.cos(heading),
            )
            p2 = (
                px - head * math.cos(heading) - head * 0.42 * math.sin(heading),
                py - head * math.sin(heading) + head * 0.42 * math.cos(heading),
            )
            self.parts.append(
                '<polygon points="%.1f,%.1f %.1f,%.1f %.1f,%.1f" fill="%s"/>'
                % (px, py, p1[0], p1[1], p2[0], p2[1], color)
            )

    def path(
        self,
        points: list[tuple[float, float]],
        *,
        color: str = MUTED,
        sw: float = 1.6,
        dash: str | None = None,
        end_arrow: bool = True,
        start_arrow: bool = False,
        head: float = 9,
    ) -> None:
        for (x1, y1), (x2, y2) in zip(points[:-2], points[1:-1]):
            self.line(x1, y1, x2, y2, color=color, sw=sw, dash=dash)
        x1, y1 = points[-2]
        x2, y2 = points[-1]
        if end_arrow:
            self.arrow(
                x1,
                y1,
                x2,
                y2,
                color=color,
                sw=sw,
                dash=dash,
                both=start_arrow,
                head=head,
            )
        else:
            self.line(x1, y1, x2, y2, color=color, sw=sw, dash=dash)

    def text(
        self,
        x: float,
        y: float,
        value: object,
        *,
        size: float = 14,
        fill: str = INK,
        weight: int = 400,
        anchor: str = "start",
        spacing: float | None = None,
    ) -> None:
        attrs = [
            f'x="{x}"',
            f'y="{y}"',
            f'font-size="{size}"',
            f'fill="{fill}"',
            f'font-weight="{weight}"',
            f'text-anchor="{anchor}"',
        ]
        if spacing is not None:
            attrs.append(f'letter-spacing="{spacing}"')
        self.parts.append("<text " + " ".join(attrs) + ">" + esc(value) + "</text>")

    def centered_text(
        self,
        x: float,
        y: float,
        value: object,
        *,
        size: float = 14,
        fill: str = INK,
        weight: int = 400,
    ) -> None:
        self.text(x, y, value, size=size, fill=fill, weight=weight, anchor="middle")

    def lines(
        self,
        x: float,
        y: float,
        values: list[str],
        *,
        size: float = 13,
        fill: str = BODY,
        gap: float = 1.45,
        weight: int = 400,
        anchor: str = "start",
    ) -> None:
        for index, value in enumerate(values):
            self.text(
                x,
                y + index * size * gap,
                value,
                size=size,
                fill=fill,
                weight=weight,
                anchor=anchor,
            )

    def pill(
        self,
        x: float,
        y: float,
        value: str,
        *,
        fill: str = SLATE,
        color: str = WHITE,
        size: float = 11.5,
        height: float = 24,
        pad: float = 10,
    ) -> float:
        width = text_width(value, size, 700) + pad * 2
        self.box(x, y, width, height, fill=fill, stroke="none", rx=height / 2)
        self.centered_text(
            x + width / 2,
            y + height / 2 + size * 0.35,
            value,
            size=size,
            fill=color,
            weight=700,
        )
        return x + width

    def chip(
        self,
        x: float,
        y: float,
        value: str,
        *,
        fill: str = WHITE,
        stroke: str = BORDER,
        color: str = INK,
        size: float = 12.5,
        height: float = 32,
        pad: float = 12,
        weight: int = 500,
    ) -> float:
        width = text_width(value, size, weight) + pad * 2
        self.box(x, y, width, height, fill=fill, stroke=stroke, rx=8, sw=1)
        self.centered_text(
            x + width / 2,
            y + height / 2 + size * 0.35,
            value,
            size=size,
            fill=color,
            weight=weight,
        )
        return x + width

    def node(
        self,
        x: float,
        y: float,
        w: float,
        h: float,
        title: str,
        subtitle: str | list[str] | None = None,
        *,
        fill: str = WHITE,
        stroke: str = BORDER,
        title_color: str = INK,
        body_color: str = MUTED,
        title_size: float = 15,
        body_size: float = 12.5,
        align: str = "center",
        accent: str | None = None,
        dash: str | None = None,
        shadow: bool = False,
    ) -> None:
        self.box(
            x,
            y,
            w,
            h,
            fill=fill,
            stroke=stroke,
            dash=dash,
            shadow=shadow,
        )
        if accent:
            self.box(x, y, 5, h, fill=accent, stroke="none", rx=2.5)

        subtitles = (
            []
            if subtitle is None
            else ([subtitle] if isinstance(subtitle, str) else list(subtitle))
        )
        line_gap = body_size * 1.45
        title_height = title_size * 1.35
        body_height = line_gap * len(subtitles)
        total = title_height + (body_height if subtitles else 0)
        top = y + (h - total) / 2

        if align == "left":
            tx = x + 18
            anchor = "start"
        else:
            tx = x + w / 2
            anchor = "middle"

        self.text(
            tx,
            top + title_size,
            title,
            size=title_size,
            fill=title_color,
            weight=700,
            anchor=anchor,
        )
        if subtitles:
            self.lines(
                tx,
                top + title_height + body_size + 2,
                subtitles,
                size=body_size,
                fill=body_color,
                gap=1.45,
                anchor=anchor,
            )

    def section_label(
        self,
        x: float,
        y: float,
        value: str,
        *,
        color: str = MUTED,
        size: float = 11.5,
    ) -> None:
        self.text(
            x,
            y,
            value.upper(),
            size=size,
            fill=color,
            weight=700,
            spacing=0.8,
        )

    def save(self, name: str) -> pathlib.Path:
        OUT.mkdir(parents=True, exist_ok=True)
        path = OUT / f"{name}.svg"
        title = (
            f"<title>{esc(self.title)}</title>" if self.title else ""
        )
        description = (
            f"<desc>{esc(self.description)}</desc>" if self.description else ""
        )
        defs = """
<defs>
  <filter id="card-shadow" x="-12%" y="-12%" width="124%" height="132%">
    <feDropShadow dx="0" dy="6" stdDeviation="9" flood-color="#0F172A" flood-opacity="0.08"/>
  </filter>
</defs>""".strip()
        content = (
            f'<svg xmlns="http://www.w3.org/2000/svg" width="{self.w}" '
            f'height="{self.h}" viewBox="0 0 {self.w} {self.h}" '
            f'font-family="{FONT}" role="img" aria-labelledby="title desc">\n'
            f"{title}\n{description}\n{defs}\n"
            f'<rect width="{self.w}" height="{self.h}" rx="16" fill="{WHITE}"/>\n'
            + "\n".join(self.parts)
            + "\n</svg>\n"
        )
        path.write_text(content, encoding="utf-8")
        return path
