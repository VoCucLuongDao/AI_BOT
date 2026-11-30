#!/usr/bin/env python3
"""Keep the two copies of bt_link_protocol.h in sync with the canonical file.

The S3 project (this repo) owns the protocol definition:

    shared/bt_link_protocol.h

Generated copies:

    src/link/bt_link_protocol.h                    (ESP32-S3)
    ../AI_BOT_speaker_transfer/src/bt/bt_link_protocol.h  (ESP32-WROOM)

Usage (from the S3 repo root):

    python scripts/sync_protocol.py            # write the copies
    python scripts/sync_protocol.py --check    # fail if a copy is stale

Exit code 0 = in sync, 1 = stale/missing (only with --check), 2 = usage error.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
CANONICAL = REPO_ROOT / "shared" / "bt_link_protocol.h"

BANNER = (
    "/* AUTO-GENERATED - DO NOT EDIT.\n"
    " * Source: AI_BOT/shared/bt_link_protocol.h\n"
    " * Regenerate from D:\\git\\AI_BOT with:\n"
    " *     python scripts/sync_protocol.py\n"
    " */\n"
)

TARGETS = (
    REPO_ROOT / "src" / "link" / "bt_link_protocol.h",
    REPO_ROOT.parent / "AI_BOT_speaker_transfer" / "src" / "bt" / "bt_link_protocol.h",
)


def render() -> str:
    body = CANONICAL.read_text(encoding="utf-8")
    # Normalise to LF so both repos compare byte-for-byte regardless of the
    # Windows checkout settings.
    body = body.replace("\r\n", "\n")
    return BANNER + body


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--check",
        action="store_true",
        help="verify the generated copies instead of writing them",
    )
    args = parser.parse_args()

    if not CANONICAL.is_file():
        print(f"error: canonical file not found: {CANONICAL}", file=sys.stderr)
        return 2

    expected = render()
    stale: list[Path] = []

    for target in TARGETS:
        if args.check:
            current = (
                target.read_text(encoding="utf-8").replace("\r\n", "\n")
                if target.is_file()
                else ""
            )
            if current != expected:
                stale.append(target)
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            # newline="\n" keeps the output stable across platforms.
            with target.open("w", encoding="utf-8", newline="\n") as handle:
                handle.write(expected)
            print(f"wrote {target}")

    if args.check:
        if stale:
            for target in stale:
                print(f"stale: {target}", file=sys.stderr)
            print(
                "error: run `python scripts/sync_protocol.py` and rebuild both firmwares",
                file=sys.stderr,
            )
            return 1
        print("bt_link_protocol.h copies are in sync")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
