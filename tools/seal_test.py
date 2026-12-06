#!/usr/bin/env python3
"""Print a sealed test feedback payload, as the app sends it, for a CLI sender (#23).

The app hands delivery `send` the text base64(crypto_box_seal(json)) (feedback_core.seal ->
ciphertext_b64); this prints the same text, sealed to the Desk's PUBLIC key, so a logosctl node can
stand in for the app:

    logosctl --config-dir <sender session> call delivery_module send /logos-feedback/1/quick/json \
        "$(python3 tools/seal_test.py <pub.hex> --title '[test] ...')"

Needs PyNaCl (the Desk venv has it). Never reads the private key.
"""
from __future__ import annotations
import argparse
import os
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "feedback_desk"))
import feedback_common as fc  # noqa: E402


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("pub_hex_file")
    ap.add_argument("--kind", choices=["quick", "questionnaire"], default="quick")
    ap.add_argument("--title", default="[test] Desk v0.4 probe")
    ap.add_argument("--message", default="Test message from a logosctl delivery 0.4.0 sender. Ignore.")
    ap.add_argument("--topic", default="delivery")
    ap.add_argument("--ref", default="FB-TEST")
    a = ap.parse_args()
    with open(a.pub_hex_file) as f:
        pub = f.read().strip()
    p = {"v": 1, "ts": int(time.time() * 1000), "kind": a.kind, "build": "cli-probe", "public_share": False, "ref": a.ref}
    if a.kind == "quick":
        p.update(title=a.title, topic=a.topic, message=a.message)
    else:
        p["answers"] = {"q1": 5, "q2": a.title, "q3": "", "q4": a.message}
    print(fc.wire_payload(fc.seal(pub, p)).decode())


if __name__ == "__main__":
    main()
