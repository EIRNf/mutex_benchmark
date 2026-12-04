"""Lock variants: the registry, where they build, and the adoption rule (scripts/variants.py)."""

import tomllib
import unittest
from pathlib import Path

import pandas as pd

from scripts.builder import default_build_dir, is_lock_variant, required_cpp_args
from scripts.variants import bases_of, compare_points, judge, registered_variants

ROOT = Path(__file__).resolve().parent.parent


def points(levels, reps=5, spread=0.01, jain=None, reacquire=None, workload="contended-cs200ns-ncs1000ns"):
    """levels: {(lock, environment): {threads: throughput}}."""
    rows = []
    for (lock, environment), sweep in levels.items():
        for threads, level in sweep.items():
            for rep in range(reps):
                rows.append({"environment": environment, "workload": workload, "lock": lock,
                             "threads": threads, "rep": rep, "throughput": level * (1 + spread * (rep - 2) / 2),
                             "jain": (jain or {}).get(lock, 1.0), "slowest_share": 1.0,
                             "reacquire_share": (reacquire or {}).get(lock, 0.0)})
    return pd.DataFrame(rows)


def verdict(frame, ordering="FIFO"):
    result = judge(compare_points(frame, {"mcs": ordering}))
    return result.set_index("variant").loc["mcs+relaxed", "verdict"]


class RuleTests(unittest.TestCase):
    flat = {1: 100, 2: 100, 4: 100}

    def both(self, dram, cxl):
        return {("mcs", "dram"): self.flat, ("mcs", "cxl"): self.flat,
                ("mcs+relaxed", "dram"): dram, ("mcs+relaxed", "cxl"): cxl}

    def test_two_neighbouring_points_are_needed(self):
        self.assertEqual(verdict(points(self.both({1: 110, 2: 110, 4: 100}, self.flat))), "better")
        self.assertEqual(verdict(points(self.both({1: 110, 2: 100, 4: 110}, self.flat))), "tie")

    def test_small_or_overlapping_gains_are_ties(self):
        self.assertEqual(verdict(points(self.both({1: 104, 2: 104, 4: 104}, self.flat))), "tie")
        self.assertEqual(verdict(points(self.both({1: 106, 2: 106, 4: 106}, self.flat), spread=0.2)), "tie")

    def test_losses(self):
        self.assertEqual(verdict(points(self.both({1: 90, 2: 100, 4: 100}, self.flat))), "slower")
        self.assertEqual(verdict(points(self.both({1: 110, 2: 110, 4: 90}, self.flat))), "mixed")
        self.assertEqual(verdict(points(self.both({1: 110, 2: 110, 4: 110}, {1: 90, 2: 90, 4: 90}))), "split")

    def test_fairness_gates_fifo_locks_only(self):
        frame = points(self.both({1: 110, 2: 110, 4: 110}, self.flat), jain={"mcs+relaxed": 0.9})
        self.assertEqual(verdict(frame), "less fair")
        self.assertEqual(verdict(frame, "bounded overtaking"), "better")

    def test_barging_is_not_a_gain_for_an_unfair_lock(self):
        frame = points(self.both({1: 110, 2: 110, 4: 110}, self.flat), reacquire={"mcs+relaxed": 0.5})
        self.assertEqual(verdict(frame, "unfair"), "tie")
        self.assertEqual(verdict(frame, "bounded overtaking"), "better")

    def test_roof_never_makes_a_lock_better_and_judges_only_fair_ones(self):
        self.assertIn("NOT JUDGED", verdict(points(self.both({1: 110, 2: 110, 4: 110}, self.flat), workload="roof")))
        tied = points(self.both(self.flat, self.flat))
        faster = points(self.both({1: 110, 2: 110, 4: 110}, self.flat), workload="roof")
        self.assertEqual(verdict(pd.concat([tied, faster])), "tie")
        worse = pd.concat([tied, points(self.both({1: 90, 2: 90, 4: 90}, self.flat), workload="roof")])
        self.assertEqual(verdict(worse), "slower")
        self.assertEqual(verdict(worse, "unfair"), "tie")

        self.assertIn("NOT JUDGED", verdict(points(self.both(self.flat, self.flat), workload="roof")))

    def test_missing_points_and_few_repetitions_are_flagged(self):
        self.assertEqual(verdict(points(self.both({1: 100, 2: 100}, self.flat))), "incomplete (tie)")
        self.assertEqual(verdict(points(self.both(self.flat, self.flat), reps=3)), "incomplete (tie)")


class RegistryTests(unittest.TestCase):
    def test_every_variant_has_a_registered_base(self):
        with open(ROOT / "inventory" / "catalog.toml", "rb") as handle:
            catalog = set(tomllib.load(handle))
        variants = registered_variants()
        self.assertGreater(len(variants), 60)
        self.assertEqual(len(variants), len(set(variants)))
        for variant in variants:
            self.assertTrue(is_lock_variant(variant), variant)
            for base in bases_of(variant):
                self.assertIn(base, catalog | set(variants), variant)
        self.assertFalse(any(map(is_lock_variant, catalog)))

    def test_variants_build_in_a_folder_of_their_own(self):
        self.assertEqual(default_build_dir(False, ["mcs"]), "build")
        self.assertEqual(default_build_dir(False, ["mcs", "mcs+relaxed"]), "build-variants")
        self.assertEqual(default_build_dir(True, ["ref_litl_mcs"]), "build-hardware_cxl-variants")
        self.assertNotIn("-Dinc_variants", required_cpp_args(False, ["mcs", "exp_spin@wrapper"]))
        self.assertIn("-Dinc_variants", required_cpp_args(False, ["mcs", "mcs+relaxed"]))


if __name__ == "__main__":
    unittest.main()
