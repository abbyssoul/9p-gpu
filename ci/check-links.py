#!/usr/bin/env python3
"""Check that links between the documents lead to a file, and to a heading, that exists. Others are not looked at."""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent


def without_code(text):
    return re.sub(r"^( *)```.*?^\1```", "", text, flags=re.S | re.M)


def anchors(path):
    """As GitHub makes them."""
    found = set()
    for title in re.findall(r"^#{1,6} +(.+?)\s*$", without_code(path.read_text()), flags=re.M):
        title = re.sub(r"\[([^]]*)\]\([^)]*\)", r"\1", title).lower()
        name = re.sub(r"[^\w\- ]", "", title).replace(" ", "-")
        number = 0
        while (name if number == 0 else f"{name}-{number}") in found:
            number += 1
        found.add(name if number == 0 else f"{name}-{number}")
    return found


def problems():
    for path in sorted(ROOT.rglob("*.md")):
        if "build" in path.relative_to(ROOT).parts:
            continue
        for link in re.findall(r"\]\(([^)\s]+)\)", without_code(path.read_text())):
            if re.match(r"[a-z]+:", link):
                continue
            name, _, anchor = link.partition("#")
            target = (path.parent / name).resolve() if name else path
            where = f"{path.relative_to(ROOT)}: {link}"
            if not target.is_relative_to(ROOT):
                yield f"{where}: outside of the repository"
            elif not target.exists():
                yield f"{where}: no such file"
            elif anchor and target.suffix == ".md" and anchor not in anchors(target):
                yield f"{where}: no such heading"


if __name__ == "__main__":
    found = list(problems())
    print("\n".join(found) or "all links are good")
    sys.exit(1 if found else 0)
