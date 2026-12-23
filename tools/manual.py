#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The PDF manual: README.md (its sections for players: all but Building and Releasing) and docs/midi.md, with the
screens `make shots` draws, laid out for print and printed to PDF by headless Chrome / Chromium. CI builds it for
every push and attaches it to each release as TrimFX-manual.pdf; `make manual` does it here. The approach is
Columbia Street's.

    tools/manual.py --version 0.6.0 --shots build/shots --out build/TrimFX-manual.pdf

Needs markdown-it-py (pip install markdown-it-py: CommonMark, as GitHub reads the README) and Chrome or Chromium
($CHROME, else the first one found). A screen, a section or a picture that isn't there is an error, not a gap."""
import argparse
import datetime
import glob
import html
import os
import re
import shutil
import subprocess
import sys
import tempfile

from markdown_it import MarkdownIt

REPO = "https://github.com/sydilaxe/Trimui-Trimfx-dev"
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LEAVE_OUT = ("Building", "Releasing")  # README sections for building the app, not playing it
LAST = "Credits and licence"           # goes after the MIDI chapter
COVER = "board_mod"
SHORT = 1600                           # characters: a chapter under this doesn't start a new page

# the README's own screens, taken from this build instead (docs/ holds copies, which may be a version behind)
README_SHOTS = {"docs/screen-board.png": "board_mod", "docs/screen-deep.png": "deep_mod",
                "docs/screen-learn.png": "learn", "docs/screen-sticks.png": "sticks",
                "docs/screen-motion.png": "motion"}
# more screens, at the end of a section (by its heading's anchor), two to a row
SECTION_SHOTS = {
    "the-pedalboard": [("board_verb", "REVERB selected: its X/Y pads below"),
                       ("board_algo", "On a pedal's ALGORITHM"),
                       ("board_master", "On MASTER: the TEMPO row"),
                       ("board_toggles", "MASTER's M, L and H toggles")],
    "midi-control-korg-nanokontrol-studio": [("setup", "SETUP: presets, MIDI, updates, the log")],
    "deep-pop-ups": [("deep_verb", "A reverb's DEEP pop-up")],
    "crackles-levels-and-the-log": [("audio", "The audio pop-up (hold MENU)"),
                                    ("audio_routing", "... on a six-channel interface, with its ROUTING row"),
                                    ("routing", "The ROUTING page"),
                                    ("board_per_effect", "PER EFFECT: each pedal with its own IN and OUT meters")],
    "updates": [("update", "The update prompt")],
}

CSS = """
@page { size: A4; margin: 18mm 16mm 20mm 16mm;
        @bottom-center { content: "TrimFX " var(--v) "   ·   " counter(page); font: 8.5pt sans-serif; color: #888; } }
@page :first { @bottom-center { content: none; } }
:root { --accent: #d9541e; --v: "v%(v)s"; }
html { font: 10.2pt/1.45 "DejaVu Sans", "Liberation Sans", Arial, sans-serif; color: #1c1c1c; }
body { margin: 0; }
h1, h2, h3, h4 { line-height: 1.2; break-after: avoid; }
h2 { font-size: 17pt; border-bottom: 2.5px solid var(--accent); padding-bottom: 3px; margin: 0 0 10px; break-before: page; }
h2.flow { break-before: auto; margin-top: 26px; }
h3 { font-size: 12.5pt; margin: 18px 0 6px; color: #2a2a2a; }
p, li { orphans: 3; widows: 3; }
a { color: #a8401a; text-decoration: none; }
code { font: 9pt "DejaVu Sans Mono", monospace; background: #f1efec; padding: 0 3px; border-radius: 2px; }
pre { background: #f1efec; padding: 8px 10px; border-radius: 3px; white-space: pre-wrap; font-size: 8.8pt; break-inside: avoid; }
pre code { background: none; padding: 0; }
table { border-collapse: collapse; width: 100%%; margin: 8px 0 12px; font-size: 9pt; }
th, td { border: 1px solid #d5d1cc; padding: 3px 6px; vertical-align: top; text-align: left; overflow-wrap: break-word; }
td:first-child { white-space: nowrap; }
th { background: #2b2b2b; color: #fff; }
th:empty { background: none; }
tr { break-inside: avoid; }
tr:nth-child(even) td { background: #faf8f6; }
p > img { display: block; width: 78%%; margin: 10px auto 14px; border: 1px solid #333; border-radius: 3px; }
p > img[src$=".svg"] { width: 100%%; border: 0; }
.grid { display: flex; flex-wrap: wrap; justify-content: center; gap: 6px 14px; margin-top: 12px; }
.grid figure { width: calc(50%% - 7px); margin: 6px 0; text-align: center; break-inside: avoid; }
.grid figure img { width: 100%%; border: 1px solid #333; border-radius: 3px; }
figcaption { font-size: 8.8pt; color: #555; margin-top: 3px; }
.cover { height: 250mm; display: flex; flex-direction: column; justify-content: center; text-align: center; break-after: page; }
.cover .mark { font-size: 46pt; font-weight: bold; letter-spacing: 1px; margin: 0; }
.cover .mark span { color: var(--accent); }
.cover .sub { font-size: 13pt; color: #444; margin: 8px 0 26px; }
.cover img { width: 82%%; margin: 0 auto; border: 1px solid #222; border-radius: 4px; }
.cover .meta { margin-top: 26px; font-size: 11pt; color: #333; }
.cover .meta b { color: var(--accent); }
.contents h2 { break-before: avoid; }
.contents > ul { list-style: none; padding: 0; font-weight: bold; }
.contents li { margin: 5px 0; break-inside: avoid; }
.contents ul ul { list-style: none; font-size: 9.2pt; padding-left: 16px; font-weight: normal; }
.contents ul ul li { margin: 1px 0; }
"""


def die(msg):
    sys.exit("manual: " + msg)


def gh_slug(text):
    """A heading's anchor as GitHub makes it (the README's own links use these)"""
    t = html.unescape(re.sub(r"<[^>]+>", "", text)).strip().lower()
    return re.sub(r"[^\w\- ]", "", t).replace(" ", "-")


def sections(text):
    """a page split at its "## " headings, outside code blocks: [(title, text)], what comes first titled ''"""
    out, title, cur, fence = [], "", [], False
    for line in text.splitlines(keepends=True):
        if line.startswith("```"):
            fence = not fence
        if not fence and line.startswith("## "):
            out.append((title, "".join(cur)))
            title, cur = line[3:].strip(), []
        cur.append(line)
    out.append((title, "".join(cur)))
    return out


def whole_links(text, folder):
    """links that only work on GitHub, made whole; pictures (![...]) are left"""
    text = text.replace("](../../releases", f"]({REPO}/releases")
    return re.sub(r"(?<!!)(\[[^\]]*\])\((?!https?:|#|mailto:)([^)]+)\)",
                  lambda m: f"{m.group(1)}({REPO}/blob/main/{folder}{m.group(2)})", text)


def readme_md():
    """README.md as the manual's chapters: (all but the credits, the credits)"""
    with open(os.path.join(ROOT, "README.md"), encoding="utf-8") as f:
        secs = sections(f.read())
    titles = [t for t, _ in secs]
    for t in LEAVE_OUT + (LAST,):
        if t not in titles:
            die(f"README.md has no section \"{t}\" any more: see LEAVE_OUT and LAST")
    intro = re.sub(r"\A# .*\n", "", secs[0][1])
    intro = re.sub(r"(?m)^\*\*Latest release:\*\*.*\n", "", intro)  # the PDF is that release's
    intro = re.sub(r"(?m)^Each release has this manual as a PDF.*\n", "", intro)
    intro = re.sub(r"(?m)^!\[[^\]]*\]\(docs/screen-board\.png\)\n", "", intro)  # on the cover
    body = "## About TrimFX\n\n" + intro + "".join(s for t, s in secs[1:] if t not in LEAVE_OUT + (LAST,))
    body = re.sub(r"(?m)^!\[[^\]]*\]\(docs/midi-template\.svg\)\n", "", body)  # in the MIDI chapter
    body = body.replace("](docs/midi.md)", "](#midi-reference)")
    return whole_links(body, ""), whole_links(dict(secs)[LAST], "")


def midi_md():
    """docs/midi.md as a chapter: its title the chapter's heading, the rest a level down"""
    with open(os.path.join(ROOT, "docs", "midi.md"), encoding="utf-8") as f:
        secs = sections(re.sub(r"\A# .*\n", "", f.read()))
    text = "## MIDI reference\n\n" + "".join("#" + s if t else s for t, s in secs)
    text = re.sub(r"(!\[[^\]]*\]\()(?!https?:)", r"\1docs/", text)  # its pictures, from the README's folder
    return whole_links(text, "docs/")


class Shots:
    """the screens `make shots` drew (trimfx_<tag>.bmp), copied beside the page as they are used"""

    def __init__(self, src, dst):
        self.src, self.dst, self.used = src, dst, set()

    def get(self, tag):
        src = os.path.join(self.src, f"trimfx_{tag}.bmp")
        if not os.path.exists(src):
            die(f"no screen {src} (make shots)")
        shutil.copy(src, os.path.join(self.dst, tag + ".bmp"))
        self.used.add(tag)
        return tag + ".bmp"


def contents(body):
    """the headings given GitHub's anchors, and the list of them"""
    toc, seen = [], {}

    def anchor(m):
        level, inner = int(m.group(1)), m.group(2)
        slug = gh_slug(inner)
        n = seen[slug] = seen.get(slug, -1) + 1
        if n:
            slug = f"{slug}-{n}"
        toc.append((level, slug, re.sub(r"<[^>]+>", "", inner)))
        return f'<h{level} id="{slug}">{inner}</h{level}>'

    body = re.sub(r"<h([23])>(.*?)</h\1>", anchor, body, flags=re.S)
    out, sub = "", False
    for level, slug, text in toc:
        if (level == 3) != sub:
            out, sub = out + ("<ul>" if level == 3 else "</ul></li>"), level == 3
        elif level == 2 and out:
            out += "</li>"
        out += f'<li><a href="#{slug}">{text}</a>' + ("</li>" if level == 3 else "")
    return body, f'<ul>{out}{"</ul>" if sub else ""}</li></ul>', {s for _, s, _ in toc}


def build_html(version, shots_dir, out_dir):
    shots = Shots(shots_dir, out_dir)
    body_md, credits_md = readme_md()
    body = MarkdownIt("commonmark").enable("table").render(body_md + "\n\n" + midi_md() + "\n\n" + credits_md)
    body, toc, ids = contents(body)

    # the pictures: this build's screens for the README's, the rest from docs/
    def picture(m):
        src = m.group(1)
        if src in README_SHOTS:
            return f'<img src="{shots.get(README_SHOTS[src])}"'
        if not os.path.exists(os.path.join(ROOT, src)):
            die(f"no picture {src}")
        shutil.copy(os.path.join(ROOT, src), out_dir)
        return f'<img src="{os.path.basename(src)}"'

    body = re.sub(r'<img src="([^"]+)"', picture, body)
    # more screens at the end of their sections
    for slug, figs in SECTION_SHOTS.items():
        at = body.find(f'<h2 id="{slug}">')
        if at < 0:
            die(f"no section #{slug} for its screens: see SECTION_SHOTS")
        end = body.find("<h2 ", at + 4)
        end = end if end >= 0 else len(body)
        grid = "".join(f'<figure><img src="{shots.get(n)}" alt=""><figcaption>{html.escape(c)}</figcaption></figure>\n'
                       for n, c in figs)
        body = body[:end] + f'<div class="grid">\n{grid}</div>\n' + body[end:]
    # a short chapter goes on where the last one ended, not on a page of its own
    parts = re.split(r"(?=<h2 )", body)
    for i, p in enumerate(parts[1:], 1):
        if i > 1 and "<img" not in p and len(re.sub(r"<[^>]+>", "", p)) < SHORT:
            parts[i] = p.replace("<h2 ", '<h2 class="flow" ', 1)
    body = "".join(parts)
    body = re.sub(r"<td>([\d /-]+)</td>", r'<td style="white-space: nowrap">\1</td>', body)  # CC numbers: 31-34
    # a link to a section that was left out goes to the README's
    body = re.sub(r'href="#([^"]+)"', lambda m: m.group(0) if m.group(1) in ids else f'href="{REPO}#{m.group(1)}"', body)

    date = datetime.date.today().strftime("%d %B %Y").lstrip("0")
    v = html.escape(version)
    page = f"""<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"><title>TrimFX v{v} manual</title><style>{CSS % {"v": version}}</style></head>
<body>
<section class="cover">
<p class="mark">Trim<span>FX</span></p>
<p class="sub">A four-module FX chain for the TrimUI Brick Pro, Brick and Brick Hammer</p>
<img src="{shots.get(COVER)}" alt="">
<p class="meta">Manual for <b>v{v}</b> · {date}<br><a href="{REPO}">{REPO}</a></p>
</section>
<section class="contents"><h2>Contents</h2>{toc}</section>
<main>
{body}
</main>
</body></html>
"""
    path = os.path.join(out_dir, "manual.html")
    with open(path, "w", encoding="utf-8") as f:
        f.write(page)
    return path, len(shots.used)


def find_chrome():
    cands = [os.environ.get("CHROME")] + [shutil.which(n) for n in
                                          ("google-chrome", "google-chrome-stable", "chromium", "chromium-browser")]
    cands += sorted(glob.glob("/opt/pw-browsers/chromium-*/chrome-linux*/chrome"))
    return next((c for c in cands if c and os.path.exists(c)), None) or die("no Chrome or Chromium found (set CHROME)")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--version", required=True, help="the version the manual is for (0.6.0)")
    ap.add_argument("--shots", default=os.path.join(ROOT, "build", "shots"), help="where make shots put the screens")
    ap.add_argument("--out", default=os.path.join(ROOT, "build", "TrimFX-manual.pdf"))
    ap.add_argument("--html", help="also keep the page (and its pictures) in this folder")
    a = ap.parse_args()
    if not re.fullmatch(r"\d+(\.\d+)*", a.version):
        die(f"{a.version!r} isn't a version like 0.6.0")
    chrome, out = find_chrome(), os.path.abspath(a.out)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    if os.path.exists(out):
        os.unlink(out)  # an old one can't pass for this one
    with tempfile.TemporaryDirectory(prefix="trimfx-manual") as tmp:
        work = a.html or tmp
        os.makedirs(work, exist_ok=True)
        page, nshots = build_html(a.version, a.shots, work)
        r = subprocess.run([chrome, "--headless", "--no-sandbox", "--disable-gpu", "--no-first-run",
                            "--disable-background-networking", f"--user-data-dir={tmp}/profile", "--no-pdf-header-footer",
                            f"--print-to-pdf={out}", "file://" + os.path.abspath(page)],
                           capture_output=True, text=True, timeout=180)
    if r.returncode or not os.path.exists(out) or os.path.getsize(out) < 100000:
        die(f"printing failed ({r.returncode}):\n{r.stderr[-2000:]}")
    print(f"manual: {out} (v{a.version}, {nshots} screens, {os.path.getsize(out) // 1024} KB)")


if __name__ == "__main__":
    main()
