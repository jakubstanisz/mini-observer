#!/usr/bin/env python3
"""Compares anomaly detectors on the Numenta Anomaly Benchmark (NAB) v1.1.

Methods: the server's rolling median/MAD (through build/anomaly_scores), a fixed threshold
(mean and standard deviation of the first 15% of a series), scikit-learn's IsolationForest.

Protocol: every second file is used to choose each method's parameters (best F1), the
others only for the reported numbers. The first 15% of a series is training time and not
scored, as in NAB. Flagged points at most 12 samples apart form one alarm. An alarm that
touches a labelled window is correct; a window touched by an alarm is found.
precision = correct alarms / alarms, recall = found windows / windows.
This is a simpler score than NAB's own, so the numbers are not comparable to its leaderboard.

NAB is AGPL-3.0 and is downloaded to eval/nab, not stored in this repository.
Needs: numpy, scikit-learn, git.
"""
import csv
import datetime
import json
import pathlib
import subprocess
import sys

import numpy as np
from sklearn.ensemble import IsolationForest

ROOT = pathlib.Path(__file__).resolve().parent
NAB = ROOT / "nab"
GROUPS = ["realAWSCloudwatch", "realAdExchange", "realKnownCause", "realTraffic", "realTweets"]
GAP = 12


def fetch():
    if NAB.exists():
        return
    git = lambda *a: subprocess.run(["git", *a], check=True)
    git("clone", "--quiet", "--depth", "1", "--branch", "v1.1", "--filter=blob:none", "--sparse",
        "-c", "advice.detachedHead=false", "https://github.com/numenta/NAB.git", str(NAB))
    git("-C", str(NAB), "sparse-checkout", "set", "data", "labels")


def load():
    windows = json.loads((NAB / "labels" / "combined_windows.json").read_text())
    parse = lambda s: datetime.datetime.fromisoformat(s.split(".")[0])
    out = []
    for group in GROUPS:
        for path in sorted((NAB / "data" / group).glob("*.csv")):
            with open(path) as f:
                rows = list(csv.DictReader(f))
            times = [parse(r["timestamp"]) for r in rows]
            values = np.array([float(r["value"]) for r in rows])
            train = int(0.15 * len(values))
            spans = []
            for lo, hi in windows[f"{group}/{path.name}"]:
                inside = [i for i, t in enumerate(times) if parse(lo) <= t <= parse(hi)]
                if inside and inside[-1] >= train:
                    spans.append((max(inside[0], train), inside[-1]))
            out.append({"name": f"{group}/{path.stem}", "values": values, "train": train, "windows": spans})
    return out


def mad_scores(binary, window):
    def score(s):
        text = "\n".join(repr(float(v)) for v in s["values"])
        r = subprocess.run([binary, str(window)], input=text, stdout=subprocess.PIPE, text=True, check=True)
        return np.abs(np.array([float(x) for x in r.stdout.split()]))
    return score


def fixed_scores(s):
    base = s["values"][:s["train"]]
    return np.abs(s["values"] - base.mean()) / max(base.std(), 1e-9)


def forest_scores(s):
    v = s["values"]
    # Value, change, and distance from the recent mean: the same past-only information.
    mean = np.array([v[max(0, i - 30):i].mean() if i else v[0] for i in range(len(v))])
    x = np.column_stack([v, np.diff(v, prepend=v[0]), v - mean])
    return -IsolationForest(n_estimators=100, random_state=0).fit(x[:s["train"]]).score_samples(x)


def count(series, scores, threshold):
    alarms = correct = found = total = 0
    for s, sc in zip(series, scores):
        hits = np.flatnonzero(sc[s["train"]:] > threshold) + s["train"]
        groups = np.split(hits, np.flatnonzero(np.diff(hits) > GAP) + 1) if len(hits) else []
        touches = lambda g, w: bool(np.any((g >= w[0]) & (g <= w[1])))
        alarms += len(groups)
        correct += sum(any(touches(g, w) for w in s["windows"]) for g in groups)
        total += len(s["windows"])
        found += sum(any(touches(g, w) for g in groups) for w in s["windows"])
    p, r = correct / alarms if alarms else 0.0, found / total
    return {"precision": p, "recall": r, "f1": 2 * p * r / (p + r) if p + r else 0.0, "alarms": alarms, "windows": total}


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else str(ROOT.parent / "build" / "anomaly_scores")
    fetch()
    series = load()
    tune, test = series[0::2], series[1::2]
    print(f"{len(tune)} files for tuning, {len(test)} for testing, "
          f"{sum(len(s['values']) for s in test):,} test points\n")

    methods = {
        "rolling median/MAD": {f"window={w}": mad_scores(binary, w) for w in (30, 100, 300)},
        "fixed threshold": {"": fixed_scores},
        "isolation forest": {"": forest_scores},
    }
    print(f"{'method':<20}{'precision':>10}{'recall':>8}{'F1':>7}{'alarms':>8}{'windows':>9}   chosen on the tuning files")
    results = {}
    for name, variants in methods.items():
        best = None
        for label, score in variants.items():
            scores = [score(s) for s in tune]
            pool = np.concatenate([sc[s["train"]:] for s, sc in zip(tune, scores)])
            for q in np.concatenate([np.linspace(0.9, 0.999, 100), np.linspace(0.9991, 0.9999, 9)]):
                t = float(np.quantile(pool, q))
                f1 = count(tune, scores, t)["f1"]
                if best is None or f1 > best[0]:
                    best = (f1, label, t, score)
        tuned_f1, label, threshold, score = best
        r = count(test, [score(s) for s in test], threshold)
        r.update(threshold=threshold, variant=label, tuning_f1=tuned_f1)
        results[name] = r
        print(f"{name:<20}{r['precision']:>10.2f}{r['recall']:>8.2f}{r['f1']:>7.2f}{r['alarms']:>8}{r['windows']:>9}   "
              f"threshold={threshold:.3g} {label} (F1 {tuned_f1:.2f})")
    default = count(test, [mad_scores(binary, 30)(s) for s in test], 4)
    print(f"\nserver defaults (window=30 threshold=4): precision {default['precision']:.2f}, "
          f"recall {default['recall']:.2f}, {default['alarms']} alarms")
    results["server defaults"] = default
    (ROOT / "results.json").write_text(json.dumps(results, indent=1) + "\n")


if __name__ == "__main__":
    main()
