"""End-to-end tests. Usage: python3 test_heisentrap.py <build folder>"""
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

BUILD = Path(sys.argv.pop(1)).resolve()

# Example -> how it has to fail.
BUGS = {
    "lost_update": "crashed with SIGABRT",
    "lock_order": "deadlocked",
    "missed_wakeup": "deadlocked",
    "stolen_item": "crashed with SIGABRT",
    "last_ticket": "crashed with SIGABRT",
    "double_free": "crashed with SIGABRT",
    "sleepy_test": "crashed with SIGABRT",
    "torn_config": "crashed with SIGABRT",
}


class HeisentrapTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.trace = Path(folder.name) / "bug.trace"

    def run_tool(self, *arguments):
        return subprocess.run([BUILD / "heisentrap", *map(str, arguments)],
                              capture_output=True, text=True, errors="replace", timeout=300)

    def find(self, program, *options, arguments=()):
        return self.run_tool("find", "--output", self.trace, *options, "--", program, *arguments)

    def example(self, name):
        return BUILD / "examples" / name

    def decisions(self):
        return [line for line in self.trace.read_text().splitlines() if re.match("run|wake", line)]

    def test_finds_shrinks_and_replays_every_bug(self):
        for name, failure in BUGS.items():
            with self.subTest(name):
                found = self.find(self.example(name))
                self.assertEqual(found.returncode, 1, found.stdout + found.stderr)
                self.assertIn(failure, found.stdout)
                self.assertNotIn("warning", found.stdout)
                self.assertLessEqual(len(self.decisions()), 5)
                replay = self.run_tool("replay", "--times", 50, self.trace)
                self.assertIn("50 of 50 replays matched", replay.stdout)
                self.assertEqual(replay.returncode, 0)

    def test_reports_nothing_in_a_correct_program(self):
        result = self.find(self.example("correct"), "--runs", 5000)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("no bug found in 5000 schedules", result.stdout)
        self.assertNotIn("limit", result.stdout)

    def test_answer_does_not_depend_on_the_number_of_jobs(self):
        traces = []
        for jobs in (1, 8):
            self.find(self.example("stolen_item"), "--jobs", jobs)
            traces.append(self.trace.read_text())
        self.assertEqual(*traces)

    def test_explains_a_deadlock(self):
        output = self.find(self.example("lock_order")).stdout
        self.assertRegex(output, r"T1 waits for a mutex held by T2 at lock_order.cpp:\d+")
        self.assertRegex(output, r"T2 waits for a mutex held by T1 at lock_order.cpp:\d+")

    def test_lock_bugs_do_not_need_instrumentation(self):
        result = self.find(self.example("plain_lock_order"))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("deadlocked", result.stdout)

    def test_sleep_is_trusted_when_threads_are_never_stalled(self):
        result = self.find(self.example("sleepy_test"), "--max-delay", 0, "--runs", 2000)
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_arguments_and_exit_codes_survive_a_trace(self):
        result = self.find("/bin/sh", arguments=["-c", 'test "$0" = "a \\"b\\" c" && exit 3', 'a "b" c'])
        self.assertIn("exited with code 3", result.stdout)
        self.assertEqual(self.run_tool("replay", self.trace).returncode, 0)

    def test_replay_notices_a_different_run(self):
        self.find(self.example("lost_update"))
        text = re.sub(r"(?m)^(run \d+) \d+ \d+$", r"\1 999 0", self.trace.read_text())
        self.trace.write_text(text)
        self.assertEqual(self.run_tool("replay", self.trace).returncode, 1)

    def test_bad_input_is_an_error(self):
        self.trace.write_text("heisentrap-trace 1\nargument \"/bin/true\"\nrun 1 oops 2\n")
        result = self.run_tool("replay", self.trace)
        self.assertEqual(result.returncode, 2)
        self.assertIn(":3: cannot read this line", result.stderr)
        for arguments in (["find"], ["find", "--runs", "-5", "--", "/bin/true"], ["find", "--", "/no/such"], ["dance"]):
            self.assertEqual(self.run_tool(*arguments).returncode, 2, arguments)


if __name__ == "__main__":
    unittest.main()
