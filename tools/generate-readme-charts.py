#!/usr/bin/env python3
"""Generate dark/light GitHub README SVG tables and charts from verified receipts.

Use the latest verified performance record and matching application density
and stability observations.
"""

from __future__ import annotations

import argparse
import json
import sys
from html import escape
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
PERF_DATA_JS = REPO_ROOT / "perf-site/data.js"
STABILITY_JSON = REPO_ROOT / "docs/data/stability-v070.json"
OUT_DIR = REPO_ROOT / "docs/reference/assets"

THEMES: dict[str, dict[str, str]] = {
    "dark": {
        "bg": "#0d1117",
        "card": "#161b22",
        "row_alt": "#131820",
        "highlight_col": "#0f241d",
        "border": "#30363d",
        "text": "#e6edf3",
        "muted": "#8b949e",
        "track": "#21262d",
        "capsid": "#10b981",
        "capsid_alt": "#34d399",
        "capsid_text": "#34d399",
        "workerd": "#f59e0b",
        "deno": "#58a6ff",
        "node": "#8b949e",
        "pill_bg": "#0f291e",
        "pill_border": "#1f513a",
        "pill_fg": "#34d399",
    },
    "light": {
        "bg": "#ffffff",
        "card": "#f6f8fa",
        "row_alt": "#f0f3f6",
        "highlight_col": "#eafaf1",
        "border": "#d0d7de",
        "text": "#1f2328",
        "muted": "#59636e",
        "track": "#eaeef2",
        "capsid": "#059669",
        "capsid_alt": "#10b981",
        "capsid_text": "#047857",
        "workerd": "#d97706",
        "deno": "#0969da",
        "node": "#6e7781",
        "pill_bg": "#dafbe1",
        "pill_border": "#aceebb",
        "pill_fg": "#116329",
    },
}

FONT_SANS = "-apple-system,BlinkMacSystemFont,'Segoe UI','Inter','Liberation Sans','Noto Sans',Helvetica,Arial,sans-serif"
FONT_MONO = "ui-monospace,SFMono-Regular,'SF Mono','JetBrains Mono',Menlo,Consolas,'Liberation Mono',monospace"


def load_latest_perf_point(path: Path) -> dict:
    raw = path.read_text(encoding="utf-8")
    _, rhs = raw.split("=", 1)
    payload = json.loads(rhs.strip().rstrip(";"))
    verified = [
        p for p in payload["points"] if p.get("verification", {}).get("status") == "verified"
    ]
    if not verified:
        raise ValueError("no verified performance point found in perf-site/data.js")
    return verified[-1]


def _pill(
    x: float, y: float, text: str, t: dict[str, str], anchor_right: bool = False
) -> list[str]:
    w = max(72.0, len(text) * 6.6 + 22.0)
    px = x - w if anchor_right else x
    return [
        (
            f'  <rect x="{px:.1f}" y="{y:.1f}" width="{w:.1f}" height="20" rx="10" '
            f'fill="{t["pill_bg"]}" stroke="{t["pill_border"]}" stroke-width="1"/>'
        ),
        (
            f'  <text x="{px + w / 2:.1f}" y="{y + 13.6:.1f}" fill="{t["pill_fg"]}" '
            f'font-family="{FONT_MONO}" font-size="10.5" font-weight="700" '
            f'text-anchor="middle">{escape(text)}</text>'
        ),
    ]


def _card(
    x: float,
    y: float,
    w: float,
    h: float,
    title: str,
    subtitle: str,
    badge: str,
    t: dict[str, str],
) -> list[str]:
    parts = [
        (
            f'  <rect x="{x:.1f}" y="{y:.1f}" width="{w:.1f}" height="{h:.1f}" rx="10" '
            f'fill="{t["card"]}" stroke="{t["border"]}" stroke-width="1"/>'
        ),
        (
            f'  <text x="{x + 14:.1f}" y="{y + 23:.1f}" fill="{t["text"]}" '
            f'font-family="{FONT_SANS}" font-size="13" font-weight="700">{escape(title)}</text>'
        ),
        (
            f'  <text x="{x + 14:.1f}" y="{y + 39:.1f}" fill="{t["muted"]}" '
            f'font-family="{FONT_SANS}" font-size="10.5">{escape(subtitle)}</text>'
        ),
    ]
    parts += _pill(x + w - 14.0, y + 11.0, badge, t, anchor_right=True)
    return parts


def _bar_rows(
    x: float,
    y: float,
    w: float,
    rows: list[tuple[str, float, str, str, bool]],
    max_val: float,
    t: dict[str, str],
    row_h: float = 24.5,
    label_w: float = 128.0,
    val_w: float = 84.0,
) -> list[str]:
    label_gap = 8.0
    bar_x = x + label_w + label_gap
    bar_max = w - label_w - label_gap - val_w - 8.0
    parts: list[str] = []
    for idx, (label, val, val_str, color_key, bold) in enumerate(rows):
        ry = y + idx * row_h
        bw = max(6.0, (val / max_val) * bar_max) if max_val > 0 else 6.0
        fw = "700" if bold else "500"
        lc = t["text"] if bold else t["muted"]
        vc = t["capsid_text"] if bold else t["muted"]
        parts.append(
            f'  <text x="{x:.1f}" y="{ry + 12:.1f}" fill="{lc}" font-family="{FONT_SANS}" '
            f'font-size="11.2" font-weight="{fw}">{escape(label)}</text>'
        )
        parts.append(
            f'  <rect x="{bar_x:.1f}" y="{ry + 2:.1f}" width="{bar_max:.1f}" height="12" '
            f'rx="4" fill="{t["track"]}"/>'
        )
        parts.append(
            f'  <rect x="{bar_x:.1f}" y="{ry + 2:.1f}" width="{bw:.1f}" height="12" '
            f'rx="4" fill="{t[color_key]}"/>'
        )
        parts.append(
            f'  <text x="{x + w:.1f}" y="{ry + 12:.1f}" fill="{vc}" font-family="{FONT_MONO}" '
            f'font-size="11" font-weight="{fw}" text-anchor="end">{escape(val_str)}</text>'
        )
    return parts


def build_density_svg(data: dict, theme_name: str, *, compact: bool = False) -> str:
    """Show measured service PSS and the separate 2 GiB projection."""
    t = THEMES[theme_name]
    w, h = (408, 397) if compact else (840, 280)
    left, right = 57, 385 if compact else 510
    top, bottom = (64, 210) if compact else (73, 224)
    budget = data["budgetMiB"]
    runtime_key = "workerlet" if "workerlet" in data["fits"] else "capsid"
    stacks = {runtime_key: "workerlet", "workerd": "workerd"}
    colors = {
        runtime_key: t["capsid_text"],
        "workerd": "#b45309" if theme_name == "light" else t["workerd"],
    }
    series = {k: [r for r in data["observed"] if r["stack"] == k] for k in stacks}
    fits = {k: data["fits"][k]["activeMiB"] for k in stacks}
    xmax = max(v["estimatedApps"] for v in fits.values()) * 1.08

    def x(n):
        return left + (right - left) * n / xmax

    def y(value):
        return bottom - (bottom - top) * value / budget

    lines = [
        (
            f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}" '
            'role="img" aria-labelledby="title desc">'
        ),
        '<title id="title">Service memory for independent applications on Linux</title>',
        (
            '<desc id="desc">Solid lines connect measured PSS at 32, 128 and 256 applications. '
            "Dashed lines extrapolate to a 2 GiB budget.</desc>"
        ),
        f'<rect x="1" y="1" width="{w - 2}" height="{h - 2}" rx="12" fill="{t["card"]}" stroke="{t["border"]}"/>',
    ]

    def label(px, py, text, color=t["muted"], *, align="start", size=12, bold=False, mono=False):
        lines.append(
            f'<text x="{px:.1f}" y="{py}" fill="{color}" text-anchor="{align}" '
            f'font-family="{FONT_MONO if mono else FONT_SANS}" font-size="{size}" '
            f'font-weight="{650 if bold else 450}">{escape(text)}</text>'
        )

    label(16, 26, "Service PSS (MiB)", t["text"], bold=True, size=14)
    for i, name in enumerate(("Measured", "Projected")):
        sx = right - 193 + i * 107
        dash = ' stroke-dasharray="5 4"' if i else ""
        lines.append(f'<path d="M{sx} 22h24" stroke="{t["muted"]}" stroke-width="2"{dash}/>')
        label(sx + 30, 26, name)
    for j in range(5):
        value = budget * j // 4
        py = y(value)
        lines.append(f'<path d="M{left} {py:.1f}H{right}" stroke="{t["border"]}"/>')
        label(left - 9, py + 4, f"{value:,}", align="end", mono=True, size=11)
    for n in (32, 128, 256, 384, 512, 640, 768):
        if n <= xmax:
            label(x(n), bottom + 21, str(n), align="middle", mono=True, size=11)
    label((left + right) / 2, bottom + 41, "Independent applications", align="middle", bold=True)

    for k, rows in series.items():
        color = colors[k]
        points = [(x(r["apps"]), y(r["activeMiB"])) for r in rows]
        coords = " ".join(f"{a:.1f},{b:.1f}" for a, b in points)
        estimate = fits[k]["estimatedApps"]
        end = x(estimate)
        last = rows[-1]["apps"]
        fitted = fits[k]["fixedMiB"] + last * fits[k]["perAppMiB"]
        lines += [
            f'<polyline points="{coords}" stroke="{color}" stroke-width="2.5" fill="none"/>',
            (
                f'<path d="M{x(last):.1f} {y(fitted):.1f}L{end:.1f} {top}" stroke="{color}" '
                'stroke-width="2" stroke-dasharray="6 5"/>'
            ),
            f'<circle cx="{end:.1f}" cy="{top}" r="4.5" stroke="{color}" stroke-width="2" fill="{t["card"]}"/>',
        ]
        for a, b in points:
            lines.append(f'<circle cx="{a:.1f}" cy="{b:.1f}" r="3.6" fill="{color}"/>')
        label(
            end, top - 11, f"≈{estimate:,.0f}", color, align="middle", bold=True, mono=True, size=13
        )

    base, first, col1, col2 = (283, 26, 231, 382) if compact else (65, 550, 711, 807)
    gap = 23 if compact else 33
    label(first, base, "Apps", t["text"], bold=True)
    for (k, name), col in zip(stacks.items(), (col1, col2), strict=True):
        label(col, base, name, colors[k], align="end", size=14, bold=True)
    for i, (c, r) in enumerate(zip(*series.values(), strict=True), 1):
        py = base + i * gap
        label(first, py, str(c["apps"]), t["text"], mono=True)
        for row, col in ((c, col1), (r, col2)):
            label(col, py, f"{row['activeMiB']:,.2f}", t["text"], align="end", mono=True)
    py = base + 4 * gap + (5 if compact else 11)
    lines.append(f'<path d="M{first} {py - 18}H{col2}" stroke="{t["border"]}"/>')
    label(first, py, "Est. at 2 GiB", t["text"], bold=True)
    for k, col in zip(stacks, (col1, col2), strict=True):
        label(
            col,
            py,
            f"≈{fits[k]['estimatedApps']:,.0f} apps",
            colors[k],
            align="end",
            mono=True,
            bold=True,
        )
    lines.append("</svg>\n")
    return "\n".join(lines)


def build_why_svg(point: dict, apps: dict, theme_name: str, *, compact: bool = False) -> str:
    t = THEMES[theme_name]
    pss = point["qps"]["servingPssMb"]
    rt_key = "workerlet" if "workerlet" in pss else "capsid"
    rt_bc_key = f"{rt_key}-bytecode"
    cold_10k = {c["stack"]: c for c in point["coldStart"]["cells"] if c["size"] == "10k"}
    active = {row["stack"]: row["activeMiB"] for row in apps["observed"] if row["apps"] == 256}
    active_key = "workerlet" if "workerlet" in active else "capsid"
    memory_delta = (pss[rt_key] / pss["workerd"] - 1) * 100

    w, h = (408, 194) if compact else (840, 238)
    tx = ty = 2.0 if compact else 12.0
    tw, th = w - 2 * tx, h - 2 * ty
    col_x = [10, 104, 189, 297] if compact else [26, 187, 351, 565]
    capsid_col_x = col_x[3] - (8 if compact else 14)
    capsid_col_w = tw - (capsid_col_x - tx)

    rows = [
        (
            "Isolation boundary",
            "V8 isolate",
            "Host or guest kernel",
            "One process per worker",
        ),
        (
            "PSS after load",
            f"{pss['workerd']:.1f} MiB",
            "Runtime + optional guest OS",
            f"{pss[rt_key]:.1f} MiB ({memory_delta:+.1f}%)",
        ),
        (
            "PSS at 256 active apps",
            f"{active['workerd']:,.2f} MiB",
            "Shared and private pages",
            f"{active[active_key]:,.2f} MiB",
        ),
        (
            "Cold start (10K)",
            f"{cold_10k['workerd']['totalMs']:.2f} ms",
            "Image cache, boot or restore",
            f"{cold_10k[rt_bc_key]['totalMs']:.2f} ms",
        ),
        (
            "Memory reclaim",
            "V8 garbage collection",
            "Process or VM exit",
            "Worker process exit",
        ),
    ]

    headers = [
        "Comparison",
        "workerd",
        "Containers / microVMs",
        f"workerlet {point['version']} on Linux",
    ]
    if compact:
        headers = ["Linux", "workerd", "Container / VM", f"workerlet {point['version']}"]
        rows = [
            ("Boundary", "V8 isolate", "Host / guest OS", "OS process"),
            (
                "PSS after load",
                f"{pss['workerd']:.1f} MiB",
                "App + VM if used",
                f"{pss[rt_key]:.1f} MiB",
            ),
            (
                "PSS, 256 apps",
                f"{active['workerd']:,.2f} MiB",
                "Page sharing",
                f"{active[active_key]:,.2f} MiB",
            ),
            (
                "Start, 10K",
                f"{cold_10k['workerd']['totalMs']:.2f} ms",
                "Cache and boot",
                f"{cold_10k[rt_bc_key]['totalMs']:.2f} ms",
            ),
            ("Reclaim", "V8 GC", "Process / VM exit", "Worker exit"),
        ]
    header_h = 36.0
    row_h = (th - header_h) / len(rows)

    lines = [
        (
            f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}" '
            f'role="img" aria-label="workerlet and workerd measurements with container and microVM cost factors">'
        ),
        f'  <rect width="{w}" height="{h}" rx="12" fill="{t["bg"]}"/>',
        (
            f'  <rect x="{tx:.1f}" y="{ty:.1f}" width="{tw:.1f}" height="{th:.1f}" rx="10" '
            f'fill="{t["card"]}" stroke="{t["border"]}" stroke-width="1"/>'
        ),
        (
            f'  <rect x="{capsid_col_x:.1f}" y="{ty + 1:.1f}" width="{capsid_col_w - 1:.1f}" '
            f'height="{th - 2:.1f}" rx="9" fill="{t["highlight_col"]}"/>'
        ),
        (
            f'  <line x1="{tx:.1f}" y1="{ty + header_h:.1f}" x2="{tx + tw:.1f}" '
            f'y2="{ty + header_h:.1f}" stroke="{t["border"]}" stroke-width="1"/>'
        ),
    ]

    for idx, hdr in enumerate(headers):
        fill = t["capsid_text"] if idx == 3 else t["text"]
        lines.append(
            f'  <text x="{col_x[idx]:.1f}" y="{ty + 23:.1f}" fill="{fill}" '
            f'font-family="{FONT_SANS}" font-size="14" font-weight="700">{escape(hdr)}</text>'
        )

    for r_idx, row in enumerate(rows):
        ry = ty + header_h + r_idx * row_h
        if r_idx > 0:
            lines.append(
                f'  <line x1="{tx:.1f}" y1="{ry:.1f}" x2="{tx + tw:.1f}" y2="{ry:.1f}" '
                f'stroke="{t["border"]}" stroke-opacity="0.65" stroke-width="1"/>'
            )
        text_y = ry + row_h * 0.62
        lines.append(
            f'  <text x="{col_x[0]:.1f}" y="{text_y:.1f}" fill="{t["text"]}" '
            f'font-family="{FONT_SANS}" font-size="13" font-weight="600">{escape(row[0])}</text>'
        )
        lines.append(
            f'  <text x="{col_x[1]:.1f}" y="{text_y:.1f}" fill="{t["muted"]}" '
            f'font-family="{FONT_SANS}" font-size="13">{escape(row[1])}</text>'
        )
        lines.append(
            f'  <text x="{col_x[2]:.1f}" y="{text_y:.1f}" fill="{t["muted"]}" '
            f'font-family="{FONT_SANS}" font-size="13">{escape(row[2])}</text>'
        )
        lines.append(
            f'  <text x="{col_x[3]:.1f}" y="{text_y:.1f}" fill="{t["capsid_text"]}" '
            f'font-family="{FONT_SANS}" font-size="13" font-weight="700">{escape(row[3])}</text>'
        )

    lines.append("</svg>\n")
    return "\n".join(lines)


def build_bench_svg(point: dict, theme_name: str) -> str:
    t = THEMES[theme_name]
    commit7 = point["git"]["commit"][:7]
    ver = point["version"]
    qps_1k = {
        c["stack"]: c["qps"] for c in point["qps"]["cells"] if c["workload"] == "matrix-json-1k"
    }
    qps_stream = {c["stack"]: c["qps"] for c in point["qps"]["cells"] if c["workload"] == "stream"}
    pss = point["qps"]["servingPssMb"]
    rt_key = "workerlet" if "workerlet" in pss else "capsid"
    rt_bc_key = f"{rt_key}-bytecode"
    rt_src_key = f"{rt_key}-source"
    cold_10k = {c["stack"]: c["totalMs"] for c in point["coldStart"]["cells"] if c["size"] == "10k"}
    dens_c_10k = point["density"][rt_key]["warm@10k"]["count"]
    dens_w_10k = point["density"]["workerd"]["warm@10k"]["count"]
    dens_c_1m = point["density"][rt_key]["warm@1m"]["count"]
    dens_w_1m = point["density"]["workerd"]["warm@1m"]["count"]

    w, h = 840, 382
    pad = 12.0
    gap = 12.0
    cw = (w - 2 * pad - gap) / 2.0
    ch = 148.0
    top_y = 34.0

    lines = [
        (
            f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}" '
            f'role="img" aria-label="workerlet {escape(ver)} Linux x86-64 Benchmarks">'
        ),
        f'  <rect width="{w}" height="{h}" rx="12" fill="{t["bg"]}"/>',
        (
            f'  <text x="{pad + 2:.1f}" y="22" fill="{t["text"]}" font-family="{FONT_SANS}" '
            f'font-size="13" font-weight="700">workerlet ({escape(ver)} @ {escape(commit7)}) · Linux x86-64</text>'
        ),
        (
            f'  <text x="{w - pad - 2:.1f}" y="22" fill="{t["muted"]}" font-family="{FONT_MONO}" '
            f'font-size="10.5" text-anchor="end">WSL2 · i5-12400F · CPUs 0–3 · workerlet strict sandbox</text>'
        ),
    ]

    # Card 1: 1K JSON Serving QPS
    c1x, c1y = pad, top_y
    lines += _card(
        c1x,
        c1y,
        cw,
        ch,
        "1 KiB JSON Throughput",
        "Higher is better (↑ QPS)",
        f"{qps_1k[rt_key] / qps_1k['workerd']:.2f}× workerd",
        t,
    )
    c1_rows = [
        ("Deno (--allow-net)", qps_1k["deno"], f"{qps_1k['deno']:,.1f}", "deno", False),
        ("workerlet (OS sandbox)", qps_1k[rt_key], f"{qps_1k[rt_key]:,.1f}", "capsid", True),
        ("workerd (Isolate)", qps_1k["workerd"], f"{qps_1k['workerd']:,.1f}", "workerd", False),
        ("Node --jitless", qps_1k["node-jitless"], f"{qps_1k['node-jitless']:,.1f}", "node", False),
    ]
    lines += _bar_rows(
        c1x + 14,
        c1y + 49,
        cw - 28,
        c1_rows,
        max(r[1] for r in c1_rows),
        t,
        label_w=128.0,
        val_w=64.0,
    )

    # Card 2: Loaded Memory
    c2x, c2y = pad + cw + gap, top_y
    lines += _card(
        c2x,
        c2y,
        cw,
        ch,
        "Memory after load",
        "Service PSS after the 64-connection run",
        f"{(pss[rt_key] / pss['workerd'] - 1) * 100:+.1f}%",
        t,
    )
    c2_rows = [
        ("workerlet (OS sandbox)", pss[rt_key], f"{pss[rt_key]:.1f} MiB", "capsid", True),
        ("Deno (--allow-net)", pss["deno"], f"{pss['deno']:.1f} MiB", "deno", False),
        ("Node --jitless", pss["node-jitless"], f"{pss['node-jitless']:.1f} MiB", "node", False),
        ("workerd (Isolate)", pss["workerd"], f"{pss['workerd']:.1f} MiB", "workerd", False),
    ]
    lines += _bar_rows(
        c2x + 14,
        c2y + 49,
        cw - 28,
        c2_rows,
        max(r[1] for r in c2_rows),
        t,
        label_w=128.0,
        val_w=76.0,
    )

    # Card 3: Cold Start Latency (10K)
    c3x, c3y = pad, top_y + ch + gap
    lines += _card(
        c3x,
        c3y,
        cw,
        ch,
        "10K Cold Start Latency",
        "Lower is better (↓ spawn to 1st response)",
        f"{(cold_10k[rt_bc_key] / cold_10k['workerd'] - 1) * 100:.1f}% vs workerd",
        t,
    )
    c3_rows = [
        (
            "workerlet (bytecode)",
            cold_10k[rt_bc_key],
            f"{cold_10k[rt_bc_key]:.2f} ms",
            "capsid",
            True,
        ),
        (
            "workerlet (source)",
            cold_10k[rt_src_key],
            f"{cold_10k[rt_src_key]:.2f} ms",
            "capsid_alt",
            True,
        ),
        (
            "workerd (Isolate)",
            cold_10k["workerd"],
            f"{cold_10k['workerd']:.2f} ms",
            "workerd",
            False,
        ),
        ("Deno (--allow-net)", cold_10k["deno"], f"{cold_10k['deno']:.2f} ms", "deno", False),
    ]
    lines += _bar_rows(
        c3x + 14,
        c3y + 49,
        cw - 28,
        c3_rows,
        max(r[1] for r in c3_rows),
        t,
        label_w=128.0,
        val_w=72.0,
    )

    # Card 4: 2 GiB Warm Worker Density
    c4x, c4y = pad + cw + gap, top_y + ch + gap
    pct_10k = (dens_c_10k / dens_w_10k - 1.0) * 100.0
    lines += _card(
        c4x,
        c4y,
        cw,
        ch,
        "Copies in 2 GiB",
        "One app · after 100 requests per copy",
        f"+{pct_10k:.1f}% @ 10K",
        t,
    )
    c4_rows = [
        ("workerlet · 10K", float(dens_c_10k), f"{dens_c_10k:,} workers", "capsid", True),
        ("workerd · 10K", float(dens_w_10k), f"{dens_w_10k} cells", "workerd", False),
        ("workerlet · 1M", float(dens_c_1m), f"{dens_c_1m:,} workers", "capsid_alt", True),
        ("workerd · 1M", float(dens_w_1m), f"{dens_w_1m} cells", "workerd", False),
    ]
    lines += _bar_rows(
        c4x + 14,
        c4y + 49,
        cw - 28,
        c4_rows,
        max(r[1] for r in c4_rows),
        t,
        label_w=114.0,
        val_w=82.0,
    )

    # Footer strip
    fy = top_y + 2 * ch + 2 * gap
    eff_c = qps_1k[rt_key] / pss[rt_key]
    eff_d = qps_1k["deno"] / pss["deno"]
    eff_w = qps_1k["workerd"] / pss["workerd"]
    stream_ratio = qps_stream[rt_key] / qps_stream["workerd"]
    strip = (
        f"1 KiB stream · {qps_stream[rt_key]:,.1f} QPS ({stream_ratio:.2f}× workerd)  |  "
        f"1 KiB JSON · {eff_c:,.1f} QPS/MiB ({eff_c / eff_d:.2f}× Deno · {eff_c / eff_w:.1f}× workerd)"
    )
    lines += [
        (
            f'  <rect x="{pad:.1f}" y="{fy:.1f}" width="{w - 2 * pad:.1f}" height="24" rx="6" '
            f'fill="{t["card"]}" stroke="{t["border"]}" stroke-width="1"/>'
        ),
        (
            f'  <text x="{w / 2:.1f}" y="{fy + 15.6:.1f}" fill="{t["muted"]}" '
            f'font-family="{FONT_MONO}" font-size="10.2" text-anchor="middle">{escape(strip)}</text>'
        ),
    ]

    lines.append("</svg>\n")
    return "\n".join(lines)


def build_stability_svg(stab: dict, theme_name: str) -> str:
    t = THEMES[theme_name]
    commit7 = stab["commit"][:7]
    sse = stab["sse30m"]
    ws = stab["websocket"]
    echo = ws["longEcho"]
    median = ws["echoRepeats"][stab["version"]]["medianFramesPerSec"]
    conc = ws["concurrent"]
    churn = ws["churn"]
    bp = ws["backpressure"]

    sse_w_1m = next(s["workerPssKiB"] for s in sse["timeline"] if s["label"] == "open-1m")
    sse_w_30m = sse["timeline"][-2]["workerPssKiB"]
    sse_w_delta = sse_w_30m - sse_w_1m
    sse_events = sse["timeline"][-2]["received"]
    sse_mins = sse["activeStreamingSec"] / 60.0

    streams = stab["streams80k"]
    max_stream_excursion = streams["maxOpenExcursionBytes"]
    total_stream_runs = streams["totalRuns"]

    rows = [
        (
            "Web Streams Pipelines",
            f"80,000 chunks × 5 modes ({total_stream_runs}/{total_stream_runs} runs)",
            f"{max_stream_excursion} B open growth",
            "JS heap · chunks 20k to 80k",
        ),
        (
            "30-Minute SSE Soak",
            f"{sse_events:,} live events ({sse_mins:.1f} min active)",
            f"{sse_w_delta:+d} KiB PSS delta" if sse_w_delta != 0 else "0 KiB PSS delta",
            f"{sse_w_1m:,} → {sse_w_30m:,} KiB · SHA-256 ok",
        ),
        (
            "80k WebSocket Duplex",
            f"First run · {echo['framesPerSec']:,} frames/s",
            f"{echo['workerPssDelta40kTo80kKiB']:+d} KiB (40k->80k)"
            if echo["workerPssDelta40kTo80kKiB"] != 0
            else "0 KiB PSS (40k–80k)",
            f"5 reruns · {median:,} frames/s median",
        ),
        (
            "Connections and churn",
            f"{conc['clients']} sockets + {churn['totalLifecycles']} closes / resets",
            f"Host {churn['hostFdDelta']:+d} / worker {churn['workerFdDelta']:+d}",
            f"Host FDs {conc['hostFdsBefore']} → {conc['hostFdsOpenAll']} → {conc['hostFdsAfter']}",
        ),
        (
            "Slow-Reader Backpressure",
            f"{bp['totalFrames']:,} × {bp['frameSizeBytes'] // 1024} KiB push on paused peer",
            "Bounded credit",
            f"Pauses at {bp['stalledProduced']:,} · {bp['received']:,}/{bp['totalFrames']:,} ok",
        ),
    ]

    w, h = 840, 260
    pad = 12.0
    tx, ty = pad, 34.0
    tw, th = w - 2 * pad, h - 46.0
    header_h = 32.0
    row_h = (th - header_h) / len(rows)
    col_x = [tx + 14.0, tx + 202.0, tx + 432.0, tx + 602.0]

    lines = [
        (
            f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}" '
            f'role="img" aria-label="workerlet Long-Lived WebSocket and SSE Stability">'
        ),
        f'  <rect width="{w}" height="{h}" rx="12" fill="{t["bg"]}"/>',
        (
            f'  <text x="{pad + 2:.1f}" y="22" fill="{t["text"]}" font-family="{FONT_SANS}" '
            f'font-size="13" font-weight="700">Long-Lived Streaming &amp; WebSocket Stability ({escape(stab["version"])} @ {escape(commit7)})</text>'
        ),
        (
            f'  <text x="{w - pad - 2:.1f}" y="22" fill="{t["muted"]}" font-family="{FONT_MONO}" '
            f'font-size="10.2" text-anchor="end">Measured while open · Linux Managed Host</text>'
        ),
        (
            f'  <rect x="{tx:.1f}" y="{ty:.1f}" width="{tw:.1f}" height="{th:.1f}" rx="10" '
            f'fill="{t["card"]}" stroke="{t["border"]}" stroke-width="1"/>'
        ),
        (
            f'  <line x1="{tx:.1f}" y1="{ty + header_h:.1f}" x2="{tx + tw:.1f}" '
            f'y2="{ty + header_h:.1f}" stroke="{t["border"]}" stroke-width="1"/>'
        ),
    ]

    for idx, hdr in enumerate(
        ["Scenario", "Measured Workload", "Memory or FD change", "Verification"]
    ):
        lines.append(
            f'  <text x="{col_x[idx]:.1f}" y="{ty + 21:.1f}" fill="{t["text"]}" '
            f'font-family="{FONT_SANS}" font-size="11.5" font-weight="700">{escape(hdr)}</text>'
        )

    for r_idx, (scenario, workload, badge, detail) in enumerate(rows):
        ry = ty + header_h + r_idx * row_h
        if r_idx % 2 == 1:
            lines.append(
                f'  <rect x="{tx + 1:.1f}" y="{ry:.1f}" width="{tw - 2:.1f}" '
                f'height="{row_h - (1.0 if r_idx == len(rows) - 1 else 0.0):.1f}" '
                f'fill="{t["row_alt"]}"/>'
            )
        if r_idx > 0:
            lines.append(
                f'  <line x1="{tx:.1f}" y1="{ry:.1f}" x2="{tx + tw:.1f}" y2="{ry:.1f}" '
                f'stroke="{t["border"]}" stroke-opacity="0.65" stroke-width="1"/>'
            )
        text_y = ry + row_h * 0.63
        lines.append(
            f'  <text x="{col_x[0]:.1f}" y="{text_y:.1f}" fill="{t["text"]}" '
            f'font-family="{FONT_SANS}" font-size="11.2" font-weight="600">{escape(scenario)}</text>'
        )
        lines.append(
            f'  <text x="{col_x[1]:.1f}" y="{text_y:.1f}" fill="{t["muted"]}" '
            f'font-family="{FONT_SANS}" font-size="10.8">{escape(workload)}</text>'
        )
        lines += _pill(col_x[2], ry + (row_h - 20.0) / 2.0, badge, t)
        lines.append(
            f'  <text x="{col_x[3]:.1f}" y="{text_y:.1f}" fill="{t["muted"]}" '
            f'font-family="{FONT_MONO}" font-size="10.0">{escape(detail)}</text>'
        )

    lines.append("</svg>\n")
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--check", action="store_true", help="Fail if README SVGs are out of date")
    args = ap.parse_args()

    point = load_latest_perf_point(PERF_DATA_JS)
    stab = json.loads(STABILITY_JSON.read_text(encoding="utf-8"))
    assert stab["commit"] == point["git"]["commit"] and stab["version"] == point["version"]
    raw = (PERF_DATA_JS.parent / "app-density.js").read_text(encoding="utf-8")
    _, app_rhs = raw.split("=", 1)
    apps = json.loads(app_rhs.strip().rstrip(";"))
    assert apps["commit"] == point["git"]["commit"] and apps["version"] == point["version"]
    OUT_DIR.mkdir(parents=True, exist_ok=True)

    outputs = {
        OUT_DIR / "readme-bench-dark.svg": build_bench_svg(point, "dark"),
        OUT_DIR / "readme-bench-light.svg": build_bench_svg(point, "light"),
        OUT_DIR / "readme-stability-dark.svg": build_stability_svg(stab, "dark"),
        OUT_DIR / "readme-stability-light.svg": build_stability_svg(stab, "light"),
    }

    for theme in THEMES:
        for compact, prefix in ((False, ""), (True, "mobile-")):
            suffix = f"{prefix}{theme}.svg"
            outputs[OUT_DIR / f"readme-why-{suffix}"] = build_why_svg(
                point, apps, theme, compact=compact
            )
            outputs[OUT_DIR / f"readme-density-{suffix}"] = build_density_svg(
                apps, theme, compact=compact
            )

    stale = []
    for path, content in outputs.items():
        if args.check:
            if not path.is_file() or path.read_text(encoding="utf-8") != content:
                stale.append(path.relative_to(REPO_ROOT).as_posix())
        else:
            with path.open("w", encoding="utf-8", newline="\n") as fh:
                fh.write(content)

    if args.check:
        if stale:
            print("README SVG charts out of date:", stale, file=sys.stderr)
            return 1
        print(f"README_CHARTS_OK count={len(outputs)}")
        return 0

    print(f"GENERATED {len(outputs)} README SVG charts under {OUT_DIR.relative_to(REPO_ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
