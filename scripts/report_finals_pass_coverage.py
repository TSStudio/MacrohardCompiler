#!/usr/bin/env python3

import argparse
import collections
import pathlib
import re
import subprocess


ROOT = pathlib.Path(__file__).resolve().parents[1]
TRACE_PATTERN = re.compile(
    r"^\[mir-pass \d+/\d+\] (?P<name>[^:]+): (?P<result>changed|no-change)$"
)


def load_pipeline(compiler):
    result = subprocess.run(
        [str(compiler), "--list-mir-pipeline", "-O1"],
        check=True,
        capture_output=True,
        text=True,
    )
    return [line.strip() for line in result.stdout.splitlines() if line.strip()]


def load_traces(trace_dir):
    changed_by_pass = collections.defaultdict(set)
    traced_programs = set()
    malformed = []
    for trace in sorted(trace_dir.glob("*.passes.txt")):
        program = trace.name.removesuffix(".passes.txt")
        traced_programs.add(program)
        for number, line in enumerate(
            trace.read_text(encoding="utf-8").splitlines(), start=1
        ):
            match = TRACE_PATTERN.match(line)
            if not match:
                malformed.append(f"{trace}:{number}: {line}")
                continue
            if match.group("result") == "changed":
                changed_by_pass[match.group("name")].add(program)
    if malformed:
        raise RuntimeError("malformed pass trace lines:\n" + "\n".join(malformed))
    return traced_programs, changed_by_pass


def markdown_report(pipeline, programs, changed_by_pass):
    invocation_counts = collections.Counter(pipeline)
    unique_pipeline = list(dict.fromkeys(pipeline))
    covered = [name for name in unique_pipeline if changed_by_pass[name]]
    uncovered = [name for name in unique_pipeline if not changed_by_pass[name]]
    percentage = 100.0 * len(covered) / len(unique_pipeline) if unique_pipeline else 0.0

    lines = [
        "# Finals Program MacroIR Pass Coverage",
        "",
        "This report is generated from the production `-O1` pipeline and "
        "`--trace-mir-passes` output. A pass is covered only when at least one "
        "program reports `changed`; merely executing and reporting `no-change` "
        "does not count.",
        "",
        "## Summary",
        "",
        f"- Traced programs: **{len(programs)}**",
        f"- Pipeline invocations: **{len(pipeline)}**",
        f"- Unique pass names: **{len(unique_pipeline)}**",
        f"- Passes changing at least one program: **{len(covered)}** "
        f"(**{percentage:.1f}%**)",
        f"- Passes not changed by this suite: **{len(uncovered)}**",
        "",
        "The report measures suite activation coverage, not semantic proof "
        "coverage. Rejection paths and narrowly guarded transformations remain "
        "the responsibility of optimizer-compliance tests.",
        "",
        "## Covered Passes",
        "",
        "| Pass | O1 invocations | Programs changed | Examples |",
        "| --- | ---: | ---: | --- |",
    ]
    for name in covered:
        examples = ", ".join(f"`{item}`" for item in sorted(changed_by_pass[name])[:5])
        lines.append(
            f"| `{name}` | {invocation_counts[name]} | "
            f"{len(changed_by_pass[name])} | {examples} |"
        )

    lines.extend(
        [
            "",
            "## Not Activated",
            "",
            "These passes are present in the production pipeline but did not "
            "change any finals-suite program. Dedicated positive and negative "
            "optimizer-compliance cases should continue to cover their proof "
            "boundaries.",
            "",
        ]
    )
    lines.extend(f"- `{name}`" for name in uncovered)
    lines.append("")
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(
        description="Summarize MacroIR pass activation in finals-program traces."
    )
    parser.add_argument(
        "--compiler",
        type=pathlib.Path,
        default=ROOT / "build-vector" / "compiler",
    )
    parser.add_argument(
        "--trace-dir",
        type=pathlib.Path,
        default=ROOT / "artifacts" / "finals_programs" / "pass_traces",
    )
    parser.add_argument(
        "--output",
        type=pathlib.Path,
        default=ROOT / "artifacts" / "finals_programs" / "pass_coverage.md",
    )
    args = parser.parse_args()

    pipeline = load_pipeline(args.compiler.resolve())
    programs, changed_by_pass = load_traces(args.trace_dir.resolve())
    report = markdown_report(pipeline, programs, changed_by_pass)
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(report, encoding="utf-8")
    activated = sum(bool(changed_by_pass[name]) for name in set(pipeline))
    print(
        f"wrote {output}: {len(programs)} programs, "
        f"{activated}/{len(set(pipeline))} passes activated"
    )


if __name__ == "__main__":
    main()
