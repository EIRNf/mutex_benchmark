"""Config-driven entry point.

    python -m scripts run   [CONFIG.toml] [-o KEY=VALUE ...] [--dir DIR] [--print-config]
    python -m scripts plot  RUN_DIR [-o plot.KEY=VALUE ...]
    python -m scripts suite SUITE.toml [-o KEY=VALUE ...] [--list] [--only GLOB ...]
    python -m scripts suite --resume SUITE_DIR
    python -m scripts compare SUITE_DIR [--by environment|experiment] [--baseline NAME]
    python -m scripts characterize SUITE_DIR [--only GLOB ...] [--clusters N]
    python -m scripts variants SUITE_DIR [--only GLOB ...]
    python -m scripts inventory [--build DIR ...] [--no-build] [--table-only]

``run`` executes one experiment into a new run folder (default
data/runs/<timestamp>-<name>[-<work>]/, where <work> declares a max run's
added work and pinning, e.g. cs200ns-ncs1000ns-pin-compact) holding
config.toml, run.json, raw/, plots/ and logs/. CONFIG is a TOML experiment file (see experiments/ and the
README); each ``-o`` sets one setting by its dotted key and wins over the
file. With no CONFIG, the run uses the defaults plus the overrides.

``plot`` re-plots a recorded run from its config.toml, without re-running.
Only plot.* settings (and output.log_level) can be overridden there.

``suite`` runs a set of distinct experiments (see scripts/suite.py), each in
its own run folder under data/suites/<timestamp>-<name>/, and can resume a
suite that stopped part way.

``compare`` plots a suite's runs against each other (see scripts/compare.py):
each experiment across environments, or the experiments within each
environment, into SUITE_DIR/compare/.

``characterize`` profiles every lock of a max-benchmark suite (see
scripts/characterize.py): per-lock costs, scaling and fairness, behaviour
groups from the data, and the best lock of each family, into
SUITE_DIR/characterize/.

``variants`` compares lock variants (mcs+relaxed, ref_litl_mcs) with the locks
they came from and applies the adoption rule of LOCK_ALIGNMENT_PLAN.md (see
scripts/variants.py), into SUITE_DIR/variants/.

``inventory`` writes inventory/LOCK_INVENTORY.md: what each registered lock
is (class, atomics and wait calls in its compiled lock()/unlock(), memory,
shared state), joined with inventory/catalog.toml (see scripts/inventory.py).

The flag CLI (``python -m scripts.main THREADS SECONDS REPS ...``) still works
and shares the same validation.
"""

import argparse
import os
import sys

from .builder import setup
from .config import (
    CONFIG_FILE,
    ConfigError,
    RunPaths,
    check_host,
    check_new_run,
    load_config,
    run_title,
    to_toml,
    with_run_defaults,
)
from .settings import resolve_run

_PLOT_OVERRIDABLE = ("plot.", "output.log_level")


def _add_override_option(parser, help_text):
    parser.add_argument(
        "-o", "--override",
        action="append",
        default=[],
        metavar="KEY=VALUE",
        help=help_text,
    )


def _build_parser():
    parser = argparse.ArgumentParser(
        prog="python -m scripts",
        description="Run mutex benchmark experiments from TOML config files.",
    )
    commands = parser.add_subparsers(dest="command", required=True)

    run = commands.add_parser(
        "run",
        help="run and plot one experiment",
        description="Run and plot one experiment configuration into a new run folder.",
    )
    run.add_argument("config", nargs="?", help="TOML experiment file (optional)")
    _add_override_option(run, "set one config value by dotted key; repeatable; wins over the file")
    run.add_argument(
        "--dir",
        help="run folder to create (default: data/runs/<timestamp>-<name>)",
    )
    run.add_argument(
        "--print-config",
        action="store_true",
        help="print the resolved config as TOML and exit without running",
    )
    run.add_argument(
        "--build-dir",
        help="Meson build folder (default: build/, or build-hardware_cxl/ for placement = locks)",
    )
    run.add_argument(
        "--no-build",
        action="store_true",
        help="reuse the build folder as is; it is still checked against the config",
    )

    plot = commands.add_parser(
        "plot",
        help="re-plot a recorded run",
        description="Re-plot a recorded run folder from its config.toml without re-running.",
    )
    plot.add_argument("run_dir", help="run folder containing config.toml")
    _add_override_option(plot, "change a plot.* setting for this re-plot; repeatable")

    suite = commands.add_parser(
        "suite",
        help="run a set of experiments",
        description="Run a suite of distinct experiments, each into its own run folder, "
                    "or resume one that stopped part way.",
    )
    suite.add_argument("suite_file", nargs="?", help="TOML suite file (see experiments/suites/)")
    suite.add_argument(
        "--resume",
        metavar="SUITE_DIR",
        help="continue a suite folder: run every run that is not complete",
    )
    _add_override_option(suite, "set one setting in every experiment by dotted key; repeatable")
    suite.add_argument("--dir", help="suite folder to create (default: data/suites/<timestamp>-<name>)")
    suite.add_argument(
        "--list",
        action="store_true",
        help="print the runs, builds and estimated time, then exit without running",
    )
    suite.add_argument(
        "--only",
        action="append",
        default=[],
        metavar="GLOB",
        help="run only runs whose key, experiment or environment matches, "
             "e.g. 'cxl/*', 'max' or 'dram'; repeatable",
    )
    suite.add_argument(
        "--no-build",
        action="store_true",
        help="reuse existing build folders (each run still checks that its build fits)",
    )
    suite.add_argument(
        "--stop-on-failure",
        action="store_true",
        help="stop at the first failed run (default: carry on with the rest)",
    )

    compare = commands.add_parser(
        "compare",
        help="compare the runs of a suite",
        description="Plot a suite's runs against each other: each experiment across environments "
                    "(the default when the suite has several), or the experiments within each "
                    "environment. Writes figures and CSVs to SUITE_DIR/compare/.",
    )
    compare.add_argument("suite_dir", help="suite folder (data/suites/<timestamp>-<name>)")
    compare.add_argument(
        "--by",
        choices=["environment", "experiment"],
        help="what to compare (default: environment when the suite has two or more)",
    )
    compare.add_argument(
        "--baseline",
        metavar="NAME",
        help="environment (or experiment) the others are divided by (default: the first)",
    )
    compare.add_argument(
        "--only",
        action="append",
        default=[],
        metavar="GLOB",
        help="compare only runs whose key, experiment or environment matches; repeatable",
    )
    compare.add_argument("--out", metavar="DIR", help="output folder (default: SUITE_DIR/compare)")

    characterize = commands.add_parser(
        "characterize",
        help="profile every lock of a max-benchmark suite and propose a champion per family",
        description="Profile every lock of a max throughput suite (environments x workloads, each "
                    "a thread sweep): costs, scaling, fairness, behaviour groups and the best lock "
                    "of each family. Writes CSVs, figures and summary.md to SUITE_DIR/characterize/.",
    )
    characterize.add_argument("suite_dir", help="suite folder (data/suites/<timestamp>-<name>)")
    characterize.add_argument(
        "--only",
        action="append",
        default=[],
        metavar="GLOB",
        help="use only runs whose key, experiment or environment matches; repeatable",
    )
    characterize.add_argument(
        "--clusters", type=int, metavar="N",
        help="number of behaviour groups (default: the number of families present)",
    )
    characterize.add_argument("--out", metavar="DIR", help="output folder (default: SUITE_DIR/characterize)")
    characterize.add_argument(
        "--save-groups", action="store_true",
        help="also save the behaviour groups to inventory/behaviour_groups.csv, using only locks in "
             "the inventory, and regenerate nothing else (then run `inventory --table-only`)",
    )

    variants = commands.add_parser(
        "variants",
        help="judge lock variants against their base locks",
        description="Compare each lock variant of a max throughput suite with the lock it came from, "
                    "by the adoption rule of LOCK_ALIGNMENT_PLAN.md. Writes to SUITE_DIR/variants/.",
    )
    variants.add_argument("suite_dir", help="suite folder (data/suites/<timestamp>-<name>)")
    variants.add_argument(
        "--only", action="append", default=[], metavar="GLOB",
        help="use only runs whose key, experiment or environment matches; repeatable",
    )
    variants.add_argument("--out", metavar="DIR", help="output folder (default: SUITE_DIR/variants)")

    inventory = commands.add_parser(
        "inventory",
        help="describe every registered lock (inventory/LOCK_INVENTORY.md)",
        description="Probe and disassemble each build folder's lock library, save its facts as "
                    "inventory/facts/<os>-<arch>.csv, and regenerate inventory/LOCK_INVENTORY.md and "
                    "lock_inventory.csv from every saved platform and inventory/catalog.toml.",
    )
    inventory.add_argument(
        "--build", action="append", default=[], metavar="DIR",
        help="build folder to probe and disassemble; repeatable (default: build)",
    )
    inventory.add_argument("--no-build", action="store_true", help="do not compile the probe first")
    inventory.add_argument(
        "--table-only", action="store_true",
        help="only regenerate the table from the saved facts and the catalog",
    )
    return parser


def _run(parser, ns):
    # Resolve user paths before setup() moves into the repository root.
    config_path = os.path.abspath(ns.config) if ns.config else None
    run_dir = os.path.abspath(ns.dir) if ns.dir else None
    build_dir = os.path.abspath(ns.build_dir) if ns.build_dir else None
    setup()
    try:
        cfg = load_config(config_path, ns.override)
        if ns.print_config:
            sys.stdout.write(to_toml(with_run_defaults(cfg)))
            return 0
        check_new_run(cfg)
        check_host(cfg)
        paths = RunPaths.for_new_run(run_title(cfg), run_dir)
    except ConfigError as exc:
        parser.error(str(exc))

    run = resolve_run(cfg, paths, build_dir=build_dir, skip_build=True if ns.no_build else None)
    from .main import run_configured  # imports plotting stack; keep --print-config light
    try:
        run_configured(run)
    except KeyboardInterrupt:
        print(f"\nInterrupted; {paths.run_dir}/run.json lists the data points written so far",
              file=sys.stderr)
        return 130
    print(f"Run folder: {paths.run_dir}")
    return 0


def _plot(parser, ns):
    run_dir = os.path.abspath(ns.run_dir)
    setup()
    try:
        for override in ns.override:
            key = override.partition("=")[0].strip()
            if not key.startswith(_PLOT_OVERRIDABLE):
                raise ConfigError(
                    f"only plot.* settings can change when re-plotting (got `{key}`); "
                    "use `run` for a new experiment"
                )
        paths = RunPaths.for_existing_run(run_dir)
        cfg = load_config(os.path.join(run_dir, CONFIG_FILE), ns.override)
        if cfg.plot.layout == "none":
            raise ConfigError("this run has `plot.layout = none`; add -o plot.layout=auto")
    except ConfigError as exc:
        parser.error(str(exc))

    from .rundir import read_record
    record = read_record(run_dir)
    if record and record.get("status") != "complete":
        print(f"note: this run's status is {record.get('status')!r}; plotting the data it wrote",
              file=sys.stderr)

    from .main import run_configured
    run_configured(resolve_run(cfg, paths))
    print(f"Plots: {paths.plots}")
    return 0


def _suite(parser, ns):
    if bool(ns.suite_file) == bool(ns.resume):
        parser.error("give a suite file, or --resume SUITE_DIR (not both)")
    if ns.resume and (ns.override or ns.dir):
        parser.error("--resume runs the recorded plan; -o and --dir cannot change it")
    suite_file = os.path.abspath(ns.suite_file) if ns.suite_file else None
    suite_dir = os.path.abspath(ns.resume or ns.dir) if (ns.resume or ns.dir) else None
    setup()

    from .suite import (
        SuiteOptions, SuiteRunner, describe_suite, load_suite, new_suite_dir, suite_from_record,
    )
    try:
        if ns.resume:
            suite = suite_from_record(suite_dir)
        else:
            suite = load_suite(suite_file, ns.override)
            suite_dir = suite_dir or os.path.abspath(new_suite_dir(suite.name))
        options = SuiteOptions(only=ns.only, no_build=ns.no_build, stop_on_failure=ns.stop_on_failure)
        runner = SuiteRunner(suite, suite_dir, options)
        selected = runner.selected_runs()
        if ns.list:
            statuses = {run.key: runner.status(run) for run in suite.runs} if ns.resume else None
            print(describe_suite(suite, statuses))
            if ns.only:
                print(f"--only selects {len(selected)} of {len(suite.runs)} runs: "
                      + ", ".join(run.key for run in selected))
            return 0
        if not ns.resume:
            runner.create(source=suite_file)
            print(f"Suite folder: {suite_dir}")
        code = runner.run()
    except ConfigError as exc:
        parser.error(str(exc))
    except KeyboardInterrupt:
        print(f"\nInterrupted. Resume with: python -m scripts suite --resume {suite_dir}", file=sys.stderr)
        return 130
    if code != 0:
        print(f"Some runs did not complete. Resume with: python -m scripts suite --resume {suite_dir}",
              file=sys.stderr)
    if len(suite.environments) >= 2:
        print(f"Compare environments with: python -m scripts compare {suite_dir}")
    return code


def _compare(parser, ns):
    suite_dir = os.path.abspath(ns.suite_dir)
    out_dir = os.path.abspath(ns.out) if ns.out else None
    setup()
    from .compare import compare_suite  # imports the plotting stack
    try:
        result = compare_suite(suite_dir, by=ns.by, baseline=ns.baseline, only=ns.only, out_dir=out_dir)
    except ConfigError as exc:
        parser.error(str(exc))
    for note in result.notes:
        print(f"note: {note}", file=sys.stderr)
    print(f"Compared by {result.by} against {result.baseline}: "
          f"{len(result.groups)} group(s): {', '.join(group.name for group in result.groups)}")
    for path in result.written:
        print(f"  {path}")
    return 0


def _characterize(parser, ns):
    suite_dir = os.path.abspath(ns.suite_dir)
    out_dir = os.path.abspath(ns.out) if ns.out else None
    setup()
    from .characterize import GROUPS_CSV, characterize_suite  # imports the plotting stack
    try:
        result = characterize_suite(suite_dir, only=ns.only, out_dir=out_dir, clusters=ns.clusters,
                                    save_groups=GROUPS_CSV if ns.save_groups else None)
    except ConfigError as exc:
        parser.error(str(exc))
    for note in result.notes:
        print(f"note: {note}", file=sys.stderr)
    locks = result.profiles["lock"].nunique() if not result.profiles.empty else 0
    print(f"Characterized {locks} locks over {len(result.regimes)} regime(s).")
    if not result.families.empty:
        print("Best lock per family: " + ", ".join(
            f"{row.family}={row.champion}" for row in result.families.itertuples()))
    for path in result.written:
        print(f"  {path}")
    if ns.save_groups:
        print("Next: python -m scripts inventory --table-only (puts the groups in the lock inventory)")
    return 0


def _variants(parser, ns):
    out_dir = os.path.abspath(ns.out) if ns.out else None
    setup()
    from .variants import compare_variants
    try:
        result = compare_variants(os.path.abspath(ns.suite_dir), only=ns.only, out_dir=out_dir)
    except ConfigError as exc:
        parser.error(str(exc))
    for note in result.notes:
        print(f"note: {note}", file=sys.stderr)
    for row in result.verdicts.itertuples():
        print(f"{row.variant:26s} vs {row.base:22s} {row.verdict:22s} geomean {row.geomean_ratio:.2f}  "
              f"best {row.best_ratio:.2f}  worst {row.worst_ratio:.2f}")
    for path in result.written:
        print(f"  {path}")
    return 0


def _inventory(parser, ns):
    builds = [] if ns.table_only else [os.path.abspath(b) for b in (ns.build or ["build"])]
    setup()
    from pathlib import Path
    from .inventory import InventoryError, inventory
    try:
        written = inventory([Path(b) for b in builds], build=not ns.no_build)
    except InventoryError as exc:
        parser.error(str(exc))
    for path in written:
        print(path)
    return 0


def main(argv=None):
    parser = _build_parser()
    ns = parser.parse_args(argv)
    if ns.command == "run":
        return _run(parser, ns)
    if ns.command == "plot":
        return _plot(parser, ns)
    if ns.command == "suite":
        return _suite(parser, ns)
    if ns.command == "compare":
        return _compare(parser, ns)
    if ns.command == "characterize":
        return _characterize(parser, ns)
    if ns.command == "variants":
        return _variants(parser, ns)
    if ns.command == "inventory":
        return _inventory(parser, ns)
    parser.error(f"unknown command {ns.command!r}")  # pragma: no cover


if __name__ == "__main__":
    sys.exit(main())
