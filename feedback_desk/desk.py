#!/usr/bin/env python3
"""Feedback Desk — collector service (issues #10-#14).

Drives delivery_module via logosctl, receives sealed feedback on the testnet topics,
decrypts with the Desk private key, enforces size limits, stores locally with dedup,
backfills via storeQuery on startup, and bridges each response to a private Discord
channel webhook.

Wire format (production): the Waku payload is the raw sealed-box ciphertext; delivery
hands it to us base64-wrapped in events, so we base64-decode once then open_sealed().

A watchdog checks the delivery daemon every minute and exits the Desk when it is gone or stays
disconnected, so systemd (Restart=always) brings everything back and backfill recovers what was
missed (#20). A heartbeat line every 10 minutes tells a quiet Desk from a dead one.

delivery_module 0.4.0 (Testnet v0.4, #23): the node uses the plain `logos.test` preset (the v0.4
fleet, RLN on; a listener needs no membership), events carry the payload as bytes, a subscribe is
refused until the node has started, and backfill asks the preset's store nodes in turn.

Run: python3 desk.py config.json   (see config.example.json)
Secrets (private key file, webhook URL) come from config/host, never the repo.
"""
from __future__ import annotations
import base64
import json
import os
import subprocess
import sys
import threading
import time
import urllib.request

import feedback_common as fc


def load_config(path: str) -> dict:
    with open(path) as f:
        cfg = json.load(f)
    with open(cfg["private_key_file"]) as f:
        cfg["_priv"] = f.read().strip()
    return cfg


def lc(cfg: dict, *args: str, timeout: int = 40) -> str:
    # logosctl's own per-call budget a bit under ours, so a slow call answers with an error, not a kill
    cmd = [cfg["logosctl"], "--config-dir", cfg["session_dir"], "--timeout", str(max(5, timeout - 5) * 1000), *args]
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout).stdout


def lc_result(out: str) -> tuple[bool, object, str]:
    """A `logosctl call` answer as (ok, value, error). The value may be a JSON string or an object."""
    try:
        res = json.loads(out)["result"]
    except Exception:
        return False, None, (out or "no answer").strip()[:200]
    if not isinstance(res, dict):
        return True, res, ""
    err = str(res.get("error") or "")
    ok = bool(res.get("success", not err)) and not err
    return ok, res.get("value"), err


def ensure_node(cfg: dict) -> None:
    """Bring up the daemon + a testnet delivery node (adopt-or-create), wait until Connected.

    Readiness is confirmed by a successful `module load` (retried), not by the `status`
    subcommand, which can hang right after a daemon restart.
    """
    subprocess.Popen([cfg["logosctl"], "--config-dir", cfg["session_dir"], "-D"],
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
    for _ in range(12):  # wait for the daemon to accept commands
        try:  # delivery 0.4 loads its RLN modules (rln_module, rln_lez_module, membership client) too
            out = lc(cfg, "module", "load", "delivery_module", timeout=120)
        except subprocess.TimeoutExpired:
            out = ""
        if '"status":"ok"' in out or "loaded" in out:
            break
        time.sleep(3)
    cn = lc(cfg, "call", "delivery_module", "createNode", json.dumps(cfg["node_config"]), timeout=90)
    if "already initialized" in cn:
        print("[desk] adopting existing delivery node")
    else:
        ok, _, err = lc_result(cn)
        print(f"[desk] createNode: {'ok' if ok else 'failed: ' + err}", flush=True)
    lc(cfg, "call", "delivery_module", "start", timeout=120)
    for i in range(36):
        st = connection_status(cfg)
        if st in ("Connected", "PartiallyConnected"):
            print(f"[desk] node {st} ({i*5}s)", flush=True)
            return
        time.sleep(5)
    print("[desk] warning: node not Connected yet; proceeding (the watchdog restarts us if it stays down)")


def subscribe_all(cfg: dict) -> None:
    """Subscribe to every topic. delivery 0.4 refuses a subscribe until the node has started
    ("node is not started"), where 0.3 queued it, so check each answer and retry."""
    for topic in cfg["topics"]:
        for attempt in range(24):
            ok, _, err = lc_result(lc(cfg, "call", "delivery_module", "subscribe", topic, timeout=30))
            if ok:
                print(f"[desk] subscribed {topic}", flush=True)
                break
            if attempt == 0 or attempt % 6 == 5:
                print(f"[desk] subscribe {topic} refused ({err}); retrying", flush=True)
            time.sleep(5)
        else:
            print(f"[desk] warning: could not subscribe {topic}", file=sys.stderr, flush=True)


class Store:
    """Append-only JSONL store + a persisted set of seen messageHashes (dedup)."""

    def __init__(self, path: str, seen_path: str):
        self.path, self.seen_path = path, seen_path
        self.seen: set[str] = set()
        if os.path.exists(seen_path):
            with open(seen_path) as f:
                self.seen = set(l.strip() for l in f if l.strip())

    def is_new(self, mhash: str) -> bool:
        return mhash not in self.seen

    def add(self, mhash: str, record: dict) -> None:
        with open(self.path, "a") as f:
            f.write(json.dumps(record, ensure_ascii=False) + "\n")
        self.seen.add(mhash)
        with open(self.seen_path, "a") as f:
            f.write(mhash + "\n")


def _open_payload(priv: str, payload_b64: str) -> dict:
    """Recover + open the sealed payload. Delivery base64-wraps the Waku payload in events/store;
    after undoing that wrapper the payload is either the raw ciphertext (C app sends bytes) or
    base64(ciphertext) (text-safe wire / CLI). The live and store paths differ by one base64 layer,
    so try opening at both depths and use whichever decrypts; a wrong depth simply fails to open.
    """
    def _b64(b):
        if isinstance(b, str):
            b = b.encode()
        return base64.b64decode(b + b"=" * (-len(b) % 4))  # tolerate missing padding
    candidates = []
    try:
        raw = _b64(payload_b64)      # undo the delivery event/store base64 wrapper
        candidates.append(raw)
        try:
            candidates.append(_b64(raw))  # wire = base64(ciphertext): one more layer
        except Exception:
            pass
    except Exception:
        pass
    last: Exception = fc.FeedbackError("no decodable ciphertext")
    for ct in candidates:
        try:
            return fc.open_sealed(priv, ct)
        except fc.FeedbackError:
            raise  # a size/validation failure is terminal, not a wrong-depth guess
        except Exception as e:
            last = e
    raise last


def payload_text(payload: object) -> str:
    """messageReceived's payload as the base64 text _open_payload expects. delivery 0.4 types it as
    bytes, which a bridge may hand over as {"_bytes": base64} (logosctl), a list of numbers, or base64
    text; 0.3 sent base64 text. The same shapes as xAlisher/receiver-basecamp#117."""
    if isinstance(payload, dict):
        b = payload.get("_bytes")
        return b if isinstance(b, str) else ""
    if isinstance(payload, list):
        try:
            return base64.b64encode(bytes(int(x) for x in payload)).decode()
        except (TypeError, ValueError):
            return ""
    return payload if isinstance(payload, str) else ""


def to_discord(cfg: dict, record: dict) -> None:
    url = cfg.get("discord_webhook")
    if not url:
        return  # bridge optional (e.g. local test)
    p = record["payload"]
    if p.get("kind") == "questionnaire":
        ans = p.get("answers", {})
        body = "\n".join(f"- **{k}**: {str(v)[:300]}" for k, v in ans.items())
        head = "**Questionnaire response**"
    else:
        head = f"**Feedback — {p.get('topic','?')}**: {p.get('title','') or '(no title)'}"
        body = str(p.get("message", ""))[:1500]
    # Opt-in flag for the team: all feedback lands in this same private channel either way; this only
    # records whether the person is OK with us discussing it in a public channel. No contact field.
    share = "allowed" if p.get("public_share") else "not allowed"
    ref = p.get("ref")
    flags = f"Public sharing: {share}" + (f" · Ref {ref}" if ref else "")
    ctx = f"app {p.get('build','?')}"   # feedback app version; the user types any OS/Basecamp/module versions in the message
    msg = f"{head}\n{body}\n\n{flags}\n_{ctx}_"
    msg = msg[:1990]  # Discord 2000-char cap
    data = json.dumps({"content": msg}).encode()
    # Discord 403s the default python-urllib User-Agent; set an explicit one.
    req = urllib.request.Request(url, data=data, headers={
        "Content-Type": "application/json",
        "User-Agent": "FeedbackDesk/1.0 (+https://github.com/xAlisher/feedback-bc)",
    })
    try:
        urllib.request.urlopen(req, timeout=10)
    except Exception as e:  # a failed post must not drop the (already-stored) feedback
        print(f"[warn] discord post failed: {e}", file=sys.stderr)


def handle(cfg: dict, store: Store, mhash: str, topic: str, payload_b64: str, source: str) -> None:
    if not mhash or not store.is_new(mhash):
        return  # dedup: skip already-seen (prevents re-posting on backfill/restart)
    try:
        payload = _open_payload(cfg["_priv"], payload_b64)  # decrypt + size limits
    except fc.FeedbackError as e:
        print(f"[skip] {mhash[:10]} limit/validation: {e}", file=sys.stderr)
        store.add(mhash, {"mhash": mhash, "skipped": str(e), "ts": time.time()})
        return
    except Exception as e:
        print(f"[skip] {mhash[:10]} undecryptable: {e}", file=sys.stderr)
        return
    record = {"mhash": mhash, "topic": topic, "source": source, "recv_ts": time.time(), "payload": payload}
    store.add(mhash, record)
    to_discord(cfg, record)
    print(f"[ok] {source} {mhash[:10]} kind={payload.get('kind')} topic={topic}")


def store_peers(cfg: dict) -> list[str]:
    peers = cfg.get("store_peers") or []
    if cfg.get("store_peer"):
        peers = [cfg["store_peer"], *[p for p in peers if p != cfg["store_peer"]]]
    return peers


def store_query(cfg: dict, q: dict) -> tuple[dict | None, str]:
    """Ask the store peers in turn; returns (response, peer) from the first that answers."""
    errors = []
    for peer in store_peers(cfg):
        ok, val, err = lc_result(lc(cfg, "call", "delivery_module", "storeQuery", json.dumps(q), peer, "15000", timeout=40))
        if ok:
            try:  # 0.3 answered a JSON string, a bridge may already hand over the object
                resp = json.loads(val) if isinstance(val, str) else val
            except ValueError:
                resp = None
            if isinstance(resp, dict) and str(resp.get("statusCode", 200)) in ("200", "0"):
                return resp, peer
            err = f"status {resp.get('statusCode')} {resp.get('statusDesc', '')}" if isinstance(resp, dict) else "unreadable answer"
        errors.append(f"{peer.split('/')[2]}: {err[:80]}")
    print("[warn] storeQuery: no store peer answered (" + "; ".join(errors) + ")", file=sys.stderr, flush=True)
    return None, ""


def backfill(cfg: dict, store: Store) -> None:
    for topic in cfg["topics"]:
        cursor, pages, count = None, 0, 0
        while pages < 20:
            q = {"requestId": f"desk-{int(time.time())}-{pages}", "includeData": True,
                 "paginationForward": True, "contentTopics": [topic], "paginationLimit": 50}
            if cursor:
                q["paginationCursor"] = cursor
            resp, peer = store_query(cfg, q)
            if resp is None:
                break
            for m in resp.get("messages") or []:
                msg = m.get("message") or {}
                count += 1
                handle(cfg, store, m.get("messageHash", ""), msg.get("contentTopic", topic),
                       payload_text(msg.get("payload", "")), "history")
            pages += 1
            cursor = resp.get("paginationCursor")
            if not cursor:
                break
        print(f"[desk] backfill {topic}: {count} message(s) in the store", flush=True)


def connection_status(cfg: dict) -> str:
    """delivery_module's connection status, or "" when the daemon or module doesn't answer."""
    try:
        out = lc(cfg, "call", "delivery_module", "getConnectionStatus", timeout=20)
    except subprocess.TimeoutExpired:
        return ""
    if "NO_DAEMON" in out:
        return ""
    try:
        res = json.loads(out)["result"]
        return str(res.get("value") or "") if res.get("success") else ""
    except Exception:
        return ""


def peer_count(cfg: dict) -> int:
    """Connected libp2p peers from the node's metrics, or -1 when unknown.

    delivery 0.4 can report "Disconnected" while relaying with peers (seen 2026-12-18 after a
    reboot), so the watchdog asks the peer gauge before calling the node down.
    """
    try:
        out = lc(cfg, "call", "delivery_module", "collectOpenMetricsText", timeout=20)
        res = json.loads(out).get("result")
    except Exception:
        return -1
    text = res if isinstance(res, str) else (res or {}).get("value") or ""
    for line in str(text).splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0] == "libp2p_peers":
            try:
                return int(float(parts[1]))
            except ValueError:
                return -1
    return -1


def watchdog(cfg: dict, proc: subprocess.Popen, state: dict) -> None:
    """Kill the watch stream when the node is gone, so watch_live returns and the Desk exits (#20).

    The 2026-11-06 failure: the daemon died, `logosctl watch` hung instead of exiting, and the
    Desk sat deaf for five days. A dead daemon or module must end the process, not stall it.
    """
    every = int(cfg.get("watchdog_interval_s", 60))
    max_fail = int(cfg.get("watchdog_max_failures", 3))            # no answer: ~3 min
    max_disc = int(cfg.get("watchdog_max_disconnected", 15))       # "Disconnected" with no peers: ~15 min
    beat_every = int(cfg.get("heartbeat_interval_s", 600))
    fails = disc = 0
    last_beat = time.time()
    while proc.poll() is None:
        time.sleep(every)
        status = connection_status(cfg)
        fails = 0 if status else fails + 1
        peers = peer_count(cfg) if status == "Disconnected" else None
        disc = disc + 1 if status == "Disconnected" and (peers is None or peers <= 0) else 0
        reason = ""
        if fails >= max_fail:
            reason = f"delivery not answering for {fails} checks"
        elif disc >= max_disc:
            reason = f"node Disconnected for {disc} checks"
        if reason:
            state["reason"] = reason
            print(f"[desk] watchdog: {reason}; exiting so systemd restarts the Desk", flush=True)
            proc.kill()
            return
        if time.time() - last_beat >= beat_every:
            last = state.get("last_msg")
            age = f"{int((time.time() - last) / 60)} min ago" if last else "none since start"
            peer_note = f" ({peers} peers)" if status == "Disconnected" and peers is not None else ""
            print(f"[desk] heartbeat: delivery {status or 'no answer'}{peer_note}, last message {age}", flush=True)
            last_beat = time.time()


def watch_live(cfg: dict, store: Store) -> None:
    proc = subprocess.Popen([cfg["logosctl"], "--config-dir", cfg["session_dir"],
                             "watch", "delivery_module"], stdout=subprocess.PIPE, text=True)
    state: dict = {}
    threading.Thread(target=watchdog, args=(cfg, proc, state), daemon=True).start()
    topics = set(cfg["topics"])
    for line in proc.stdout:
        line = line.strip()
        if '"messageReceived"' not in line:
            continue
        try:
            ev = json.loads(line)["data"]
        except Exception:
            continue
        topic = ev.get("arg1")
        if topic not in topics:
            continue
        state["last_msg"] = time.time()
        handle(cfg, store, ev.get("arg0", ""), topic, payload_text(ev.get("arg2")), "live")
    # The stream ended (the watchdog killed it, or logosctl exited): never keep running deaf.
    print(f"[desk] watch stream ended ({state.get('reason', 'logosctl watch exited')}); exiting", flush=True)
    sys.exit(1)


def main() -> None:
    cfg = load_config(sys.argv[1] if len(sys.argv) > 1 else "config.json")
    store = Store(cfg["store_file"], cfg["seen_file"])
    print("[desk] bringing up testnet node…", flush=True)
    ensure_node(cfg)
    subscribe_all(cfg)
    print("[desk] backfilling…")
    backfill(cfg, store)
    print("[desk] watching live…")
    watch_live(cfg, store)


if __name__ == "__main__":
    main()
