"""Watchdog liveness: run with `python3 -m unittest feedback_desk/test_watchdog.py` from the repo root."""
import os
import sys
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(__file__))
import desk  # noqa: E402


class FakeProc:
    """A watch stream that stays alive for `alive` polls, then ends."""

    def __init__(self, alive: int):
        self.left = alive
        self.killed = False

    def poll(self):
        if self.killed or self.left <= 0:
            return 0
        self.left -= 1
        return None

    def kill(self):
        self.killed = True


CFG = {"watchdog_interval_s": 0, "watchdog_max_disconnected": 2, "heartbeat_interval_s": 10**9}


class WatchdogTest(unittest.TestCase):
    def run_watchdog(self, status: str, peers: int) -> FakeProc:
        proc = FakeProc(alive=6)
        with mock.patch.object(desk, "connection_status", return_value=status), \
                mock.patch.object(desk, "peer_count", return_value=peers, create=True), \
                mock.patch.object(desk.time, "sleep"):
            desk.watchdog(CFG, proc, {})
        return proc

    def test_disconnected_status_with_peers_keeps_running(self):
        # 2026-12-18: delivery 0.4 reported "Disconnected" while relaying with 6 peers;
        # the watchdog restarted a working Desk every ~18 min.
        self.assertFalse(self.run_watchdog("Disconnected", 6).killed)

    def test_disconnected_without_peers_restarts(self):
        self.assertTrue(self.run_watchdog("Disconnected", 0).killed)

    def test_unknown_peer_count_counts_as_down(self):
        self.assertTrue(self.run_watchdog("Disconnected", -1).killed)

    def test_connected_keeps_running(self):
        self.assertFalse(self.run_watchdog("Connected", 0).killed)


class PeerCountTest(unittest.TestCase):
    def test_reads_libp2p_peers_gauge(self):
        out = '{"result":{"success":true,"value":"# HELP libp2p_peers x\\nlibp2p_peers 6.0\\nfoo 1"}}'
        with mock.patch.object(desk, "lc", return_value=out):
            self.assertEqual(desk.peer_count({}), 6)

    def test_no_answer_is_unknown(self):
        with mock.patch.object(desk, "lc", return_value='{"code":"NO_DAEMON"}'):
            self.assertEqual(desk.peer_count({}), -1)


if __name__ == "__main__":
    unittest.main()
