"""Pure parser checks for the three-host tmux Jam QA harness."""
import importlib.util
from pathlib import Path
import shlex
import subprocess
import sys
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location(
    "collab_lan_tmux_qa", ROOT / "scripts/collab-lan-tmux-qa.py")
qa = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = qa
SPEC.loader.exec_module(qa)


class CollabLanTmuxQaTest(unittest.TestCase):
    def test_parse_status_uses_latest_values(self):
        log = "\n".join([
            "Jam: clock eps 9.0ms drift +9ppm",
            "Jam: max delay 9.0ms",
            "Jam: window re-anchors 9",
            "Jam: epoch 0 solos on eval_seq 9",
            "Jam: clock eps 0.3ms drift -1ppm",
            "Jam: max delay 1.0ms",
            "Jam: window re-anchors 0",
            "Jam: epoch 0 solos on eval_seq 2",
        ])
        self.assertEqual(qa.parse_status(log), {
            "eps_ms": 0.3, "drift_ppm": -1, "max_delay_ms": 1.0,
            "reanchors": 0, "eval_seq": 2,
        })

    def test_parse_scan_keeps_only_result_lines(self):
        log = "\n".join([
            "Scanning LAN…",
            "lan 1: living-room (192.0.2.10:7420) fp=abcdefghijklmnop [mdns]",
            "Fetching LAN rooms…",
            "lan node 1: living-room (192.0.2.10:7420) fp=abcdefghijklmnop",
            "  room 1: private room (private, 2/16) invite required",
            "Jam: state connected room zzzzzzzzzzzzzzzzzzzzzzzzzz self 2",
        ])
        self.assertEqual(qa.parse_scan(log), [
            "lan 1: living-room (192.0.2.10:7420) fp=abcdefghijklmnop [mdns]",
            "lan node 1: living-room (192.0.2.10:7420) fp=abcdefghijklmnop",
            "  room 1: private room (private, 2/16) invite required",
        ])

    def test_extract_invite_single_line(self):
        pane = ("http://192.0.2.10:7420/j/aaaaaaaaaaaaaaaaaaaaaaaaaa"
                "#v=1&o=abc&n=def&i=ghi&k=jkl&e=0\n"
                "Private invite. Press any key to dismiss.\n")
        self.assertEqual(qa.extract_invite(pane),
                         "http://192.0.2.10:7420/j/aaaaaaaaaaaaaaaaaaaaaaaaaa"
                         "#v=1&o=abc&n=def&i=ghi&k=jkl&e=0")

    def test_extract_invite_joins_wrapped_url(self):
        url = ("http://192.0.2.10:7420/j/aaaaaaaaaaaaaaaaaaaaaaaaaa"
               "#v=1&o=" + "o" * 43 + "&n=" + "n" * 26 +
               "&k=" + "k" * 43 + "&i=" + "i" * 26 + "&e=0")
        width = 160
        pane = "\n".join([
            url[:width],
            url[width:].ljust(width),
            " " * width,
            "Private invite. Press any key to dismiss.".ljust(width),
        ])
        self.assertEqual(qa.extract_invite(pane), url)

    def test_safe_name(self):
        self.assertEqual(qa.safe_name("lan-host.example"), "lan-host-example")
        self.assertEqual(qa.safe_name("host / weird"), "host-weird")
        self.assertEqual(qa.safe_name("///"), "host")

    def test_ssh_command_round_trips_arguments(self):
        args = ["tmux", "send-keys", "-t", "lanqa-host-b-1-2", "-l",
                "cd /tmp/x && env FOO='a b' ./build/tompouce --console-log /tmp/y"]
        ssh = qa.ssh_command("host-b", args)
        self.assertEqual(ssh[:4], ["ssh", "-o", "ConnectTimeout=10", "host-b"])
        self.assertEqual(len(ssh), 5)
        self.assertEqual(shlex.split(ssh[4]), args)

    def test_ssh_command_keeps_plain_targets_intact(self):
        ssh = qa.ssh_command("host-b", ["tmux", "capture-pane", "-p",
                                        "-t", "lanqa-host-b-1-2"])
        self.assertEqual(ssh[-1], "tmux capture-pane -p -t lanqa-host-b-1-2")

    def test_remote_shell_quotes_command_exactly_once(self):
        completed = subprocess.CompletedProcess(args=[], returncode=0,
                                                stdout="/tmp\n", stderr="")
        with mock.patch.object(qa.subprocess, "run", return_value=completed) as fake:
            qa.shell("host-b", "cd /tmp && pwd")
        argv = fake.call_args.args[0]
        self.assertEqual(argv[0], "ssh")
        self.assertEqual(shlex.split(argv[-1]), ["sh", "-c", "cd /tmp && pwd"])


if __name__ == "__main__":
    unittest.main()
