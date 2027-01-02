"""Paired real-clock measurements. All frame ranges are half-open."""

import csv
import math
import statistics
from collections import defaultdict


class NotRun(Exception):
    """A prerequisite was missing or a control run was not reproducible."""


def require(condition, message):
    if not condition:
        raise ValueError(message)


def number(value, low, high):
    require(type(value) is int and low <= value <= high, f"expected {low}..{high}, got {value!r}")
    return value


class Scene:
    def __init__(self, spec, frames):
        self.start = number(spec["start"], 1, frames - 1)
        self.end = number(spec["end"], self.start + 2, frames)
        self.every = number(spec["every"], 1, (self.end - self.start) // 2)
        self.watch = spec["watch"]
        self.names = [probe["name"] for probe in self.watch]
        require(self.names and len(set(self.names)) == len(self.names), "need unique state probes")
        self.expected = spec["expected"]
        require(set(self.names) == self.expected.keys(), "each probe needs expected bounds")
        self.changing = spec["changing"]
        require(self.changing and set(self.changing) <= set(self.names), "specify changing game state")
        self.points = range(self.start, self.end, self.every)
        self.checkpoints = spec.get("checkpoints", {})
        for frame, checks in self.checkpoints.items():
            require(str(int(frame)) == frame and int(frame) in self.points, f"bad checkpoint {frame}")
            require(checks and checks.keys() <= set(self.names), f"bad checks for {frame}")
        self.margins = spec.get("margins", {})
        for field, margin in self.margins.items():
            require(field in ["draws", "presents", *self.names] and math.isfinite(margin) and margin > 0,
                    f"bad distribution margin for {field}")

    def read(self, path):
        values = {}
        with path.open(encoding="utf-8", newline="") as stream:
            rows = csv.DictReader(stream, delimiter="\t")
            require(rows.fieldnames == ["frame", "draws", *self.names], "invalid watch header")
            for row in rows:
                frame = int(row["frame"])
                if frame not in self.points:
                    continue
                require((frame, "draws") not in values, f"duplicate watch frame {frame}")
                draws = int(row["draws"])
                require(draws >= 0, f"invalid draw count at {frame}")
                values[frame, "draws"] = draws
                for name in self.names:
                    low, high = self.expected[name]
                    raw = row[name]
                    require(raw != "-", f"{name} unresolved at frame {frame}")
                    value = int(raw, 16)
                    require(low <= value <= high, f"{name}={value} outside scene at frame {frame}")
                    if name in self.checkpoints.get(str(frame), {}):
                        require(value == self.checkpoints[str(frame)][name], f"wrong {name} at {frame}")
                    values[frame, name] = value
        require(len(values) == len(self.points) * (1 + len(self.names)), "incomplete scene")
        require(any(values[f, "draws"] for f in self.points), "no draws in scene")
        for name in self.changing:
            require(len({values[f, name] for f in self.points}) > 1, f"stuck {name}")
        return values


class Match:
    def __init__(self, margins):
        self.margins = margins
        self.fixed = {}
        self.samples = defaultdict(lambda: defaultdict(list))

    def add(self, build, values):
        for key, value in values.items():
            frame, field = key
            if field in self.margins:
                self.samples[key][build].append(value)
            else:
                expected = self.fixed.setdefault(key, value)
                require(value == expected, f"{build} scene differs at {frame}: {field}={value}, expected {expected}")

    def compare(self, left, right):
        worst = defaultdict(float)
        for (frame, field), samples in self.samples.items():
            a, b = sorted(samples[left]), sorted(samples[right])
            require(len(a) == len(b) >= 30, "need at least 30 pairs for distributions")
            # 1d Wasserstein distance compares the full distributions in the probe's units.
            distance = statistics.mean(abs(x - y) for x, y in zip(a, b))
            require(distance <= self.margins[field], f"{field} at {frame} differs by {distance} units")
            worst[field] = max(worst[field], distance)
        return dict(worst)


def p95(values):
    return sorted(values)[math.ceil(0.95 * len(values)) - 1]


def measure(path, scene):
    with path.open(encoding="utf-8", newline="") as stream:
        rows = csv.DictReader(stream)
        before = None
        window = []
        previous = -1
        past = False
        for index, row in enumerate(rows):
            frame = int(row["replay_frame"])
            require(index == int(row["frame"]) and frame >= previous, "trace skipped or reordered")
            previous = frame
            if frame < scene.start:
                before = row
            elif frame < scene.end:
                window.append(row)
            else:
                past = True
                break
    require(before and past and len(window) >= 100, "need warmup, 100 presents and cooldown")
    pacing = [float(row["interval_ms"]) for row in window]
    require(all(math.isfinite(x) and x > 0 for x in pacing), "invalid frame pacing")
    result = {"presents": len(window), "interval_ms": statistics.mean(pacing),
              "interval_p95_ms": p95(pacing), "instructions": 0}
    totals = [0.] * len(window)
    times = {}
    for thread in ("game", "gx", "audio"):
        def deltas(column):
            key = f"{thread}_{column}"
            start = int(before[key])
            series = [start, *(int(row[key]) for row in window)]
            if start < 0 or any(b < a for a, b in zip(series, series[1:])):
                return None
            return [b - a for a, b in zip(series, series[1:])]

        ticks, cpu = deltas("ticks"), deltas("ns")
        if not ticks or not cpu or not sum(ticks) or not sum(cpu):
            raise NotRun(f"{thread} worker or CPU clock unavailable during scene")
        # Windows charges CPU time in coarse quanta. Distribute this thread's actual
        # scene time by its cycle deltas. Linux supplies thread nanoseconds directly.
        scale = sum(cpu) / sum(ticks) / 1e6
        result[f"{thread}_ms"] = statistics.mean(cpu) / 1e6
        times[thread] = [delta * scale for delta in ticks]
        totals = [total + delta for total, delta in zip(totals, times[thread])]
        counts = deltas("instructions")
        if not counts or not sum(counts):
            result["instructions"] = None
        elif result["instructions"] is not None:
            result["instructions"] += statistics.mean(counts)
    result.update(mean_ms=statistics.mean(totals), p95_ms=p95(totals))
    require(result["p95_ms"] > 0, "empty CPU trace")
    with path.with_name("scene.csv").open("w", newline="", encoding="utf-8") as output:
        writer = csv.writer(output)
        writer.writerow(("replay_frame", "interval_ms", "game_ms", "gx_ms", "audio_ms", "total_ms"))
        writer.writerows(zip((row["replay_frame"] for row in window), pacing, *times.values(), totals))
    return result


# two-sided 95% Student t critical values, rounded up. use the lower df at gaps.
_CRITICAL = {5: 2.571, 6: 2.447, 7: 2.365, 8: 2.307, 9: 2.263, 10: 2.229,
             12: 2.179, 15: 2.132, 20: 2.086, 25: 2.060, 30: 2.043, 40: 2.022,
             50: 2.009, 60: 2.001, 80: 1.991, 90: 1.987}


def interval(baseline, candidate):
    # invert the paired t test for the ratio of means (Fieller's interval).
    # averaging per-pair ratios would give fast control runs extra weight.
    n = len(baseline)
    critical = _CRITICAL[max(df for df in _CRITICAL if df < n)]
    scale = critical ** 2 / n
    x, y = statistics.mean(baseline), statistics.mean(candidate)
    a = x * x - scale * statistics.variance(baseline)
    b = x * y - scale * statistics.covariance(baseline, candidate)
    c = y * y - scale * statistics.variance(candidate)
    if a <= 0:
        return None
    radius = math.sqrt(max(0., b * b - a * c))
    return {"percent": 100 * (y / x - 1), "low": 100 * ((b - radius) / a - 1),
            "high": 100 * ((b + radius) / a - 1)}


def below_limit(value, limit):
    return value < limit and not math.isclose(value, limit)


def settled(ci, limit):
    # a narrow interval can still straddle the limit, especially for the 1% control.
    return ci["high"] - ci["low"] <= 2 and (below_limit(ci["high"], limit) or ci["low"] >= limit)


def paired(scene, run, left, right, limit, report):
    match = Match(scene.margins)
    readings = {left: [], right: []}
    report.update(runs=readings, limits={"mean_ms": limit, "p95_ms": 20})
    for pair in range(1, 101):
        for build in ((left, right) if pair % 2 else (right, left)):
            values, metrics = run(build)
            match.add(build, values)
            readings[build].append(metrics)
        if pair < (30 if scene.margins else 6) or pair % 2:
            continue
        bounds = {}
        for name in report["limits"]:
            bounds[name] = interval([r[name] for r in readings[left]], [r[name] for r in readings[right]])
        if None in bounds.values():
            if pair == 100:
                raise NotRun("unbounded CPU confidence interval after 100 pairs")
            continue
        report.update(pairs=pair, intervals=bounds)
        if all(settled(ci, report["limits"][name]) for name, ci in bounds.items()):
            break
    report["distribution_distances"] = match.compare(left, right)
    for name, maximum in report["limits"].items():
        ci = bounds[name]
        reason = "inconclusive after 100 pairs, " if ci["low"] < maximum <= ci["high"] else ""
        require(below_limit(ci["high"], maximum),
                f"{right} vs {left}: {name} {reason}upper bound {ci['high']:.3f}% >= {maximum}%")
    return all(row["instructions"] is not None for rows in readings.values() for row in rows)
