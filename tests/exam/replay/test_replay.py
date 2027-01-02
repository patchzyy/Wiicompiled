import csv
import json
import random
import struct
import subprocess
import tempfile
import tomllib
import unittest
from pathlib import Path
from unittest.mock import patch

from compare import code_hash, compare, equality, linked_objects
from measure import Match, NotRun, Scene, interval, measure, paired
from session import Sessions, launch, validate


def scene():
    return Scene({"start": 5, "end": 105, "every": 50,
                  "watch": [{"name": "lap", "size": 1, "path": [0x80000000, 4]}],
                  "expected": {"lap": [1, 3]}, "changing": ["lap"],
                  "checkpoints": {"55": {"lap": 2}}}, 110)


class ReplayTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def states(self, name, field=0, value=1, at=1):
        folder = self.root / name
        (folder / "NAND").mkdir(parents=True)
        layout = struct.Struct("<6Q2I154Q")
        addresses = [0x80000000 + (i << 20) for i in range(26)]
        addresses += [0x90000000 + (i << 20) for i in range(128)]
        with (folder / "state.bin").open("wb") as stream:
            stream.write(struct.pack("<8sII154I", b"WCSTATE1", layout.size, 154, *addresses))
            for frame in range(4):
                data = [frame] + [1] * 161
                if frame == at:
                    data[field] = value
                stream.write(layout.pack(*data))
        return folder

    def test_every_field_on_intermediate_frame(self):
        a = self.states("a")
        for i in (0, 1, 2, 3, 4, 5, 6, 7, 8, 32, 161):
            with self.subTest(field=i), self.assertRaises(ValueError):
                compare(a, self.states(str(i), i, 9), 3)

    def test_effect_of_last_input(self):
        with self.assertRaisesRegex(ValueError, "3.memory.80000000"):
            compare(self.states("a"), self.states("b", 8, 9, at=3), 3)
        with self.assertRaisesRegex(ValueError, "extra"):
            compare(self.states("c"), self.states("d"), 2)

    def test_truncation_and_save(self):
        a, b = self.states("a"), self.states("b")
        compare(a, b, 3)
        with self.assertRaisesRegex(ValueError, "truncated"):
            compare(a, b, 4)
        (a / "NAND" / "data").write_bytes(b"save")
        with self.assertRaisesRegex(ValueError, "NAND/data"):
            compare(a, b, 3)

    def test_reference_exception_is_exact(self):
        a, b = self.states("a"), self.states("b", 4, 2)
        change = {"field": "1.audio", "old": 1, "new": 2, "verified": "Wii", "reason": "fixture"}
        compare(a, b, 3, [change])
        with self.assertRaises(ValueError):
            compare(b, a, 3, [change])
        with self.assertRaises(ValueError):
            compare(a, a, 3, [change])

    def test_control_stops_comparison(self):
        calls = []

        def run(build):
            calls.append(build)
            return self.states(str(len(calls)), 3, len(calls))

        with self.assertRaises(NotRun):
            equality(run, 3, [], {})
        self.assertEqual(calls, ["clang", "clang"])

    def test_network_and_early_exit(self):
        good = dict(mode="play", clock="virtual", frames=3, status="finished",
                    request_differences=0, first_request_difference=None)
        validate(good, "play", "virtual", 3)
        for bad in (dict(status="ended_by_game"), dict(clock="player"), dict(frames=2),
                    dict(request_differences=1, first_request_difference=0)):
            with self.assertRaises(ValueError):
                validate(good | bad, "play", "virtual", 3)

    def test_map_requires_text(self):
        path = self.root / "game.map"
        path.write_text("  1000  20  16 C:/obj/a.obj:(.text$fn)\n"
                        "  1000 1000 10 16 /obj/b.o:(.text.fn)\n"
                        "  1000 1000 10 16 /obj/table.o:(.data)\n")
        self.assertEqual(linked_objects(path), {"a.obj", "b.o"})

    def test_metadata_alone_is_not_new_code(self):
        pe = bytearray(257)
        pe[:2] = b"MZ"
        struct.pack_into("<I", pe, 60, 64)
        struct.pack_into("<4sHH12xH", pe, 64, b"PE\0\0", 0x8664, 1, 0)
        struct.pack_into("<II12xI", pe, 104, 1, 256, 0x60000020)
        elf = bytearray(257)
        struct.pack_into("<6s12xH12xQ14xHH", elf, 0, b"\x7fELF\x02\x01", 62, 64, 56, 1)
        struct.pack_into("<IIQ16xQ", elf, 64, 1, 5, 256, 1)
        for data in (pe, elf):
            exe = self.root / "binary"
            exe.write_bytes(data)
            original = code_hash(exe)
            data[230] = 1
            exe.write_bytes(data)
            self.assertEqual(code_hash(exe), original)
            data[256] = 1
            exe.write_bytes(data)
            self.assertNotEqual(code_hash(exe), original)

    def test_portable_launch(self):
        exe = self.root / "game.exe"
        exe.write_bytes(b"unused")
        case = {"disc": str(self.root), "recording": str(self.root / "fixture"),
                "frames": 3, "timeout": 4, "clang": {"exe": exe}}
        sessions = Sessions(case, Path, self.root, {}, None)
        seen = []

        def fake(command, cwd, env, log, timeout, cores):
            self.assertIn("--headless", command)
            self.assertTrue((cwd / "portable.txt").is_file())
            config = tomllib.loads((cwd / "UserData/Config.toml").read_text())
            self.assertEqual(Path(config["paths"]["nand_root"]).parent, cwd)
            self.assertNotIn("WIICOMPILED_NETPLAY_NAND", env)
            session = tomllib.loads(Path(env["WIICOMPILED_REPLAY"]).read_text())
            work = Path(session["work"])
            self.assertFalse(list(work.iterdir()))
            (work / "NAND").mkdir()
            self.assertEqual(session["observe"]["every"], 1)
            seen.append(work)
            (work / "result.json").write_text(json.dumps(dict(mode="play", clock="virtual",
                frames=3, status="finished", request_differences=0, first_request_difference=None)))
            return 1

        with patch.dict("os.environ", WIICOMPILED_NETPLAY_NAND="outside"), patch("session.launch", fake):
            sessions.run("clang")
            sessions.run("clang")
        self.assertEqual(len(set(seen)), 2)

    @patch("session.subprocess.Popen")
    def test_timeout_kills_and_reaps(self, popen):
        child = popen.return_value
        child.wait.side_effect = [subprocess.TimeoutExpired("fake", 5), 1]
        child.poll.return_value = None
        with patch("session.os.killpg", create=True) as group, self.assertRaises(TimeoutError):
            launch(["game", "--headless"], self.root, {}, self.root / "output", 5, None)
        self.assertTrue(child.kill.called or group.called)
        self.assertEqual(child.wait.call_count, 2)

    def test_scene_rejects_stall_or_wrong_result(self):
        path = self.root / "watch.tsv"
        for state in ("1", "3", "-"):
            path.write_text(f"frame\tdraws\tlap\n5\t20\t1\n55\t20\t{state}\n")
            with self.assertRaises(ValueError):
                scene().read(path)

    def test_distribution_margin_does_not_mask_other_fields(self):
        match = Match({"draws": 2})
        for _ in range(30):
            match.add("a", {(5, "draws"): 10, (5, "lap"): 1})
            match.add("b", {(5, "draws"): 13, (5, "lap"): 1})
        with self.assertRaises(ValueError):
            match.compare("a", "b")
        with self.assertRaises(ValueError):
            match.add("b", {(5, "lap"): 2})

    def test_cpu_uses_both_workers_and_excludes_warmup(self):
        path = self.root / "timing.csv"
        with path.open("w", newline="") as stream:
            writer = csv.writer(stream)
            writer.writerow(["frame", "replay_frame", "interval_ms"] + [
                f"{t}_{kind}" for t in ("game", "gx", "audio") for kind in ("ns", "ticks", "instructions")])
            for i in range(110):
                row = [i, i, 16 if 5 <= i < 105 else 300]
                for ms in (1, 2, 3):
                    row.extend([i * ms * 1000000, i * ms, i * 10])
                writer.writerow(row)
        metrics = measure(path, scene())
        self.assertEqual(metrics["presents"], 100)
        self.assertEqual(metrics["interval_ms"], 16)
        self.assertEqual(metrics["mean_ms"], 6)
        self.assertEqual(metrics["p95_ms"], 6)
        self.assertEqual(metrics["instructions"], 30)

    def test_speed_rejects_mean_tail_and_wrong_work(self):
        for mean, tail, lap in ((1.15, 1, 1), (1, 1.20, 1), (1, 1, 2)):
            def sample(build):
                a = build == "a"
                return {(5, "lap"): 1 if a else lap}, dict(
                    mean_ms=1 if a else mean, p95_ms=1 if a else tail, instructions=1)
            with self.assertRaises(ValueError):
                paired(scene(), sample, "a", "b", 15, {})

    def test_paired_measurement_cancels_shared_variation(self):
        control = [1, 2, 3, 2, 1, 3]
        bounds = interval(control, [1.125 * x for x in control])
        self.assertAlmostEqual(bounds["percent"], 12.5)
        self.assertAlmostEqual(bounds["high"], 12.5, places=4)
        self.assertAlmostEqual(bounds["low"], 12.5, places=4)

    def test_missing_instructions_retains_cpu_report(self):
        def sample(build):
            return {}, dict(mean_ms=1, p95_ms=1, instructions=None)

        report = {}
        self.assertFalse(paired(scene(), sample, "a", "b", 15, report))
        self.assertEqual(report["pairs"], 6)
        self.assertEqual(report["intervals"]["mean_ms"]["high"], 0)

    def test_noisy_clang_control_resolves_before_deciding(self):
        for seed in range(10):
            rng = random.Random(seed)
            # the first six estimates lean positive. the last two balance the noise.
            noise = [rng.uniform(0.78, 0.82) for _ in range(4)]
            noise += [-x for x in noise]
            for slowdown in (0, 3):
                with self.subTest(seed=seed, slowdown=slowdown):
                    report = {}
                    deviations = iter(noise)

                    def sample(build):
                        mean = 100 if build == "reference" else 100 + slowdown + next(deviations)
                        return {}, dict(mean_ms=mean, p95_ms=120, instructions=1)

                    if slowdown:
                        with self.assertRaisesRegex(ValueError, "mean_ms upper bound"):
                            paired(scene(), sample, "reference", "clang", 1, report)
                        self.assertGreater(report["intervals"]["mean_ms"]["low"], 1)
                    else:
                        first = interval([100] * 6, [100 + x for x in noise[:6]])
                        self.assertLess(first["high"] - first["low"], 2)
                        self.assertGreater(first["high"], 1)
                        self.assertTrue(paired(scene(), sample, "reference", "clang", 1, report))
                        self.assertEqual(report["pairs"], 8)
                        self.assertLess(report["intervals"]["mean_ms"]["high"], 1)

    def test_narrow_but_inconclusive_interval_cannot_pass(self):
        for metric, limit in (("mean_ms", 1), ("mean_ms", 15), ("p95_ms", 20)):
            with self.subTest(metric=metric, limit=limit):
                report = {}
                noise = iter([0.8, -0.8] * 50)

                def sample(build):
                    result = dict(mean_ms=100, p95_ms=100, instructions=1)
                    if build == "b":
                        result[metric] += limit + next(noise)
                    return {}, result

                with self.assertRaisesRegex(ValueError, "inconclusive after 100 pairs"):
                    paired(scene(), sample, "a", "b", min(limit, 15), report)
                self.assertEqual(report["pairs"], 100)
                bounds = report["intervals"][metric]
                self.assertLess(bounds["low"], limit)
                self.assertGreater(bounds["high"], limit)
                self.assertLess(bounds["high"] - bounds["low"], 2)

    def test_unsettled_uses_upper_bound_at_cap(self):
        calls, report = [], {}

        def sample(build):
            calls.append(build)
            slow = build == "b" and len(calls) % 4 == 2
            return {}, dict(mean_ms=1.28 if slow else 1, p95_ms=1, instructions=1)

        with self.assertRaisesRegex(ValueError, "upper bound"):
            paired(scene(), sample, "a", "b", 15, report)
        self.assertEqual(calls, list("abba") * 50)
        self.assertLess(report["intervals"]["mean_ms"]["percent"], 15)
        self.assertGreater(report["intervals"]["mean_ms"]["high"], 15)
