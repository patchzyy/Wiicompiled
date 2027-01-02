import io
import json
import os
import struct
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import Mock, patch

import run
from build import (ENTRY_HELPER, TRACE_HELPER, Build, BuildBlocked, SharedSteps, check_probe_calls,
                   execute, helper_symbol, probe_helpers)
from oracles import POINT, Wii, compare_bean, score
from run import direct_wii


class SharedBuildTests(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def test_probe_helpers_do_not_replace_real_missing_target(self):
        sdk = self.root / "sdk.txt"
        output = self.root / "helpers.txt"
        real = helper_symbol("")
        self.assertEqual(real, "fgh_5132f44449885293")
        sdk.write_text(real + "\n")
        probe_helpers(sdk, output)
        self.assertEqual(output.read_text().splitlines(), [real, ENTRY_HELPER, TRACE_HELPER])
        self.assertEqual(len(set(output.read_text().splitlines())), 3)
        self.assertEqual(sdk.read_text(), real + "\n")
        for invalid in ("", real + "\n" + TRACE_HELPER, real + "\n" + ENTRY_HELPER):
            with self.subTest(invalid), self.assertRaises(ValueError):
                sdk.write_text(invalid)
                probe_helpers(sdk, output)

    def test_only_instrumented_shards_can_call_probe(self):
        test = self.root / "accuracy"
        test.mkdir()
        host = "ReportMissingCpuTarget<false>(0u, ctx);"
        trace = "ReportMissingCpuTarget<true>(0x80004000u, ctx);"
        (test / "host.cpp").write_text(host)
        (test / "trace_0.cpp").write_text(trace)
        original = self.root / "guest.cpp"
        original.write_text("ReportMissingCpuTarget(ctx->lr, ctx);\nPPC_TrapWord(1u, 2u, 3u);")
        check_probe_calls(self.root)
        for file, call in ((original, trace), (test / "stock_0.cpp", trace), (test / "wii_0.cpp", host),
                           (test / "host.cpp", trace), (test / "trace_0.cpp", host)):
            with self.subTest(file=file), self.assertRaises(ValueError):
                previous = file.read_text() if file.exists() else ""
                file.write_text(call)
                try:
                    check_probe_calls(self.root)
                finally:
                    file.write_text(previous)

    def run_fixtures(self, rows, build, suite="hwtests"):
        args = SimpleNamespace(out=self.root, data=self.root, suite=suite)
        report = dict(results=[], errors=[], skipped=len(rows) + (2 if suite == "all" else 0))
        with (patch.object(run, "hardware", return_value=rows), patch.object(run, "Build", build),
              patch.object(run, "Wii"), patch.object(run, "bean_files", return_value=["cmp"]),
              patch.object(run, "probe_translator") as translator,
              redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO())):
            run.run(args, report)
        translator.assert_not_called()
        return json.loads((self.root / "report.json").read_bytes())

    def test_partial_build_preserves_reason_across_suites_and_other_images_run(self):
        rows = [dict(program=name, tested_dol="full.dol", group="CPU", index=i)
                for i, name in enumerate(("cr", "fctiw"))]
        rows.append(dict(AccuracyTests.clipping, tested_dol="poke5-files/sys/main.dol"))

        def launch(exe, folder, idx):
            folder.mkdir()
            (folder / "assertions.bin").write_bytes(AccuracyTests.counters())
            return "graphics backend: " + ("d3d12" if os.name == "nt" else "vulkan")

        def prepare(args, image, row):
            folder = args.out / image
            folder.mkdir()
            if image == "full":
                raise RuntimeError("fastgen syntax failure")
            return SimpleNamespace(folder=folder, run=launch, link=Mock(return_value="probe"))

        build = Mock(side_effect=prepare)
        report = self.run_fixtures(rows, build, "all")
        self.assertEqual([c.args[1] for c in build.call_args_list], ["full", "poke5"])
        self.assertEqual(report["errors"], ["full build: fastgen syntax failure"])
        self.assertEqual(report["blocked"], {"full build": ["cr", "fctiw", "WiiBench3", "BeanWii cmp"]})
        self.assertEqual(report["skipped"], 4)
        self.assertEqual([r["program"] for r in report["results"]], ["clipping"])

    def test_link_failure_is_shared_but_individual_run_failures_are_not(self):
        rows = [dict(program=name, tested_dol="gx.dol", group="GX", index=i)
                for i, name in enumerate(("lighting", "tev"))]
        rows += [dict(program=name, tested_dol="full.dol", group="CPU", index=i)
                 for i, name in enumerate(("cr", "fctiw"))]
        gx = Mock(folder=self.root / "gx")
        gx.link.side_effect = RuntimeError("missing symbol")
        cpu = Mock(folder=self.root / "full")
        cpu.run.side_effect = [RuntimeError("bad CR"), RuntimeError("bad FPU")]
        report = self.run_fixtures(rows, Mock(side_effect=[gx, cpu]))
        gx.link.assert_called_once()
        gx.run.assert_not_called()
        cpu.link.assert_called_once()
        self.assertEqual(cpu.run.call_count, 2)
        self.assertEqual(report["errors"], ["gx hardware link: missing symbol", "cr: bad CR", "fctiw: bad FPU"])
        self.assertEqual(report["skipped"], 2)

    def test_shared_clang_failure_stops_later_fixture_links_before_copy(self):
        target = Build.__new__(Build)
        target.folder = self.root
        target.steps = SharedSteps()
        target.common_step = "full shared clang compilation"
        target.compile = Mock(side_effect=RuntimeError("invalid clang input"))
        (self.root / "fastgen.tsv").write_text("fastgen\t1\nbase\tfunction\tunit.cpp\tfunc\n")
        steps = SharedSteps()
        for _ in range(2):
            with self.assertRaisesRegex(BuildBlocked, "full shared clang compilation: invalid clang input"):
                steps.get("full hardware link", lambda: target.clang(self.root, self.root))
        with self.assertRaisesRegex(BuildBlocked, "invalid clang input"):
            target.link(self.root / "other", "bean")
        target.compile.assert_called_once()

    def test_tool_failure_includes_diagnostic_and_log(self):
        def fail(*args, stdout, **kwargs):
            stdout.write(b"Compiling\nerror: func_8000B638: syntax:(\nThe log is in seed.log\n")
            return SimpleNamespace(returncode=5)

        with patch("build.subprocess.run", side_effect=fail):
            with self.assertRaisesRegex(RuntimeError, r"exited 5 .*builder\.log.*func_8000B638: syntax"):
                execute(["builder"], self.root, self.root / "builder.log")


class AccuracyTests(unittest.TestCase):
    clipping = dict(group="GX", program="clipping", index=1, checks_total="16", checks_failed="5", sha256="test")

    @staticmethod
    def counters(failures=5, total=16, line=221, marker=0xc0de0001, started=1):
        hist = [0] * 2048
        hist[line] = failures
        return struct.pack(">IIQQIII2048I", started, 1, total, failures, line, line, marker, *hist)

    def test_clipping_budget_is_specific(self):
        self.assertEqual(score(self.clipping, self.counters())["failures"], 5)
        self.assertEqual(score(self.clipping, self.counters(0, line=0))["failures"], 0)
        for change in (dict(failures=6), dict(line=222), dict(total=15), dict(marker=0), dict(started=2)):
            with self.subTest(change), self.assertRaises(ValueError):
                score(self.clipping, self.counters(**change))

    def test_large_counts_are_exact(self):
        row = dict(group="CPU", program="reciprocal", index=10, checks_total=str(1 << 33), checks_failed="0",
                   sha256="test")
        self.assertEqual(score(row, self.counters(0, 1 << 33, 0, 0xc0de000a))["checks"], 1 << 33)
        with self.assertRaises(ValueError):
            score(row, self.counters(0, 0, 0, 0xc0de000a))

    def test_hardware_carry_overrides_dolphin(self):
        wii = Wii.__new__(Wii)
        wii.carry = {(0, 1, 1, 0x20000000): (1, 0x20000000)}
        regs = [0] * 36
        regs[25], regs[34] = 1, 0x20000000
        wii.advance("addmex", 0x7f7905d4, regs)
        self.assertEqual((regs[27], regs[34]), (1, 0x20000000))
        wii.cases = [(65, 1, 0, 0, 0x20000000, 0, 0x20000000, 1)]
        wii.words = [0] * 68
        regs = [0] * 36
        regs[21] = regs[16] = 1
        with self.assertRaises(ValueError):
            direct_wii(wii, POINT.pack(65, *regs))
        regs[34] = 0x20000000
        self.assertEqual(direct_wii(wii, POINT.pack(65, *regs))["checks"], 1)
        with self.assertRaises(ValueError):
            direct_wii(wii, b"")

    def test_intermediate_and_final_state_are_both_required(self):
        base = 0x80004000
        dol = bytearray(256)
        for p, value in ((0, 256), (72, base), (144, 129 * 4), (224, base)):
            struct.pack_into(">I", dol, p, value)
        dol.extend(bytes(512) + struct.pack(">I", 0x48000000))
        golden = bytearray(b"Dolphin 2409-249-dirty | Interpreter64 DC\n")
        trace = bytearray()
        for n in range(129):
            pc = base + n * 4
            trace.extend(POINT.pack(pc, *([0] * 36)))
            if n < 128:
                fields = ["00000000"] * 94
                fields[1], fields[3] = "0x00000000", f"{pc:08x}"
                golden.extend((" ".join(fields) + "\n").encode())
        stock = trace[:POINT.size] + trace[-POINT.size:]

        def compare():
            return compare_bean("sanity", dol, io.BytesIO(golden), trace, stock, None)

        self.assertEqual(compare()["checks"], 128)
        trace[5 * POINT.size + 4] = 1
        with self.assertRaises(ValueError):
            compare()
        trace[5 * POINT.size + 4] = 0
        stock[-1] = 1
        with self.assertRaises(ValueError):
            compare()
