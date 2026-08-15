import csv
import math
import re
import statistics
import subprocess


TIMER_PATTERN = re.compile(r"TOTAL:\s*(\d+)H-(\d+)M-(\d+)S-(\d+)us")
CSV_FIELDS = [
    "case",
    "clang_status",
    "clang_seconds",
    "clang_wall_seconds",
    "clang_exit_code",
    "macrohard_status",
    "macrohard_seconds",
    "macrohard_wall_seconds",
    "macrohard_exit_code",
    "macrohard_over_clang_time",
    "macrohard_speed_vs_clang",
    "clang_asm_bytes",
    "macrohard_asm_bytes",
    "repetitions",
]


def parse_timer(stderr):
    matches = TIMER_PATTERN.findall(stderr)
    if not matches:
        return None
    hours, minutes, seconds, micros = (int(value) for value in matches[-1])
    return hours * 3600 + minutes * 60 + seconds + micros / 1_000_000


def parse_wall_time(text):
    for line in reversed(text.splitlines()):
        try:
            return float(line.strip())
        except ValueError:
            continue
    return 0.0


def parse_time_signal(text):
    match = re.search(r"Command terminated by signal (\d+)", text)
    return int(match.group(1)) if match else None


def normalized_output(stdout, exit_code):
    result = stdout
    if result and not result.endswith("\n"):
        result += "\n"
    return result + f"{exit_code}\n"


def output_matches(expected, actual):
    if expected == actual:
        return True
    return expected.rstrip() == actual.rstrip()


def load_checkpoint(path):
    if not path.is_file():
        return {}
    with path.open(newline="", encoding="utf-8") as source:
        return {row["case"]: row for row in csv.DictReader(source)}


def write_checkpoint(path, rows):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + ".tmp")
    with temporary.open("w", newline="", encoding="utf-8") as output:
        writer = csv.DictWriter(output, fieldnames=CSV_FIELDS)
        writer.writeheader()
        writer.writerows(rows)
    temporary.replace(path)


def format_seconds(value):
    return f"{value:.6f}"


def geometric_mean(values):
    return math.exp(statistics.fmean(math.log(value) for value in values))


def report_ratio(value):
    if value < 0.01:
        return f"{value:.6f}x"
    return f"{value:.3f}x"


def command_output(command):
    return subprocess.run(
        [str(part) for part in command],
        check=True,
        text=True,
        capture_output=True,
    ).stdout


def generate_report(args, rows):
    comparable = [
        row
        for row in rows
        if row["clang_status"] == "AC"
        and row["macrohard_status"] == "AC"
        and float(row["clang_seconds"]) > 0
        and float(row["macrohard_seconds"]) > 0
    ]
    slowdowns = [float(row["macrohard_over_clang_time"]) for row in comparable]
    geomean_slowdown = geometric_mean(slowdowns) if slowdowns else 0.0
    geomean_speed = 1.0 / geomean_slowdown if geomean_slowdown else 0.0
    meaningful = [
        row
        for row in comparable
        if min(float(row["clang_seconds"]), float(row["macrohard_seconds"])) >= 0.001
    ]
    without_hundredfold_wins = [
        row for row in comparable if float(row["macrohard_over_clang_time"]) >= 0.01
    ]
    bounded_codegen = [
        row
        for row in meaningful
        if 0.1 <= float(row["macrohard_over_clang_time"]) <= 10.0
    ]

    def subset_slowdown(subset):
        if not subset:
            return 0.0
        return geometric_mean(
            [float(row["macrohard_over_clang_time"]) for row in subset]
        )

    meaningful_slowdown = subset_slowdown(meaningful)
    without_hundredfold_slowdown = subset_slowdown(without_hundredfold_wins)
    bounded_codegen_slowdown = subset_slowdown(bounded_codegen)

    def relative_speed(slowdown):
        return 1.0 / slowdown if slowdown else 0.0

    total_clang = sum(float(row["clang_seconds"]) for row in comparable)
    total_macrohard = sum(float(row["macrohard_seconds"]) for row in comparable)
    ranked = sorted(
        comparable, key=lambda row: float(row["macrohard_over_clang_time"]), reverse=True
    )
    wins = [
        row
        for row in reversed(ranked)
        if float(row["macrohard_over_clang_time"]) < 1.0
    ]
    failures = [
        row
        for row in rows
        if row["clang_status"] != "AC" or row["macrohard_status"] != "AC"
    ]
    meaningful_ranked = [
        row
        for row in ranked
        if min(float(row["clang_seconds"]), float(row["macrohard_seconds"])) >= 0.001
    ]
    commit = command_output(["git", "-C", args.root, "rev-parse", "HEAD"]).strip()
    clang_version = command_output([args.clang, "--version"]).splitlines()[0]

    lines = [
        "# Cortex-A53: Macrohard vs Clang",
        "",
        "## Method",
        "",
        f"- Suite: `{args.suite}` ({len(rows)} cases)",
        f"- Macrohard source commit: `{commit}`",
        f"- Clang build: `{clang_version}`",
        "- Clang: `-O3 -ffast-math --target=aarch64-linux-gnu -mcpu=cortex-a53`",
        "- Macrohard: `-O1 --target=cortex-a53`",
        "- Both assemblies are linked on the A53 with the same `runtime/sylib.cpp`.",
        (
            f"- Each program is measured {args.repetitions} time(s); the minimum is "
            "reported."
        ),
        (
            f"- Initial cooldown: {args.initial_cooldown}s; cooldown between every "
            f"two executions: {args.cooldown}s."
        ),
        "- Primary time is the final SysY `starttime`/`stoptime` interval; wall time is retained in the CSV.",
        "- `macrohard_over_clang_time > 1` means Macrohard is slower.",
        "",
        "## Summary",
        "",
        f"- Comparable cases: **{len(comparable)}/{len(rows)}**",
        f"- Geometric mean Macrohard/Clang time: **{geomean_slowdown:.3f}x**",
        f"- Geometric mean Macrohard speed relative to Clang: **{geomean_speed:.3f}x**",
        (
            f"- Cases where both measurements are at least 1 ms: **{len(meaningful)}**, "
            f"Macrohard speed **{relative_speed(meaningful_slowdown):.3f}x**"
        ),
        (
            f"- Excluding Macrohard wins above 100x: **{len(without_hundredfold_wins)}** "
            f"cases, Macrohard speed "
            f"**{relative_speed(without_hundredfold_slowdown):.3f}x**"
        ),
        (
            f"- Bounded code-generation diagnostic (both >=1 ms, ratio 0.1x-10x): "
            f"**{len(bounded_codegen)}** cases, Macrohard speed "
            f"**{relative_speed(bounded_codegen_slowdown):.3f}x**"
        ),
        f"- Sum of measured Clang time: **{total_clang:.3f}s**",
        f"- Sum of measured Macrohard time: **{total_macrohard:.3f}s**",
        "",
        "The first geometric mean is the primary result. The bounded diagnostic is "
        "symmetric and intentionally removes algorithm-level wins and extreme losses; "
        "it is useful for inspecting ordinary code generation without replacing the "
        "primary metric.",
        "",
        "## Meaningful Gaps",
        "",
        "| Case | Clang (s) | Macrohard (s) | Macrohard/Clang |",
        "|---|---:|---:|---:|",
    ]
    for row in meaningful_ranked[:20]:
        lines.append(
            f"| {row['case']} | {float(row['clang_seconds']):.6f} | "
            f"{float(row['macrohard_seconds']):.6f} | "
            f"{report_ratio(float(row['macrohard_over_clang_time']))} |"
        )

    lines.extend(
        [
            "",
            "## Macrohard Wins",
            "",
            "| Case | Clang (s) | Macrohard (s) | Macrohard/Clang |",
            "|---|---:|---:|---:|",
        ]
    )
    for row in wins[:10]:
        lines.append(
            f"| {row['case']} | {float(row['clang_seconds']):.6f} | "
            f"{float(row['macrohard_seconds']):.6f} | "
            f"{report_ratio(float(row['macrohard_over_clang_time']))} |"
        )
    if not wins:
        lines.append("| _none_ | - | - | - |")

    lines.extend(
        [
            "",
            "## Interpretation",
            "",
            (
                f"- On the comparable set, Macrohard uses {geomean_slowdown:.3f}x "
                "Clang's time; ratios near 1 should be treated as measurement noise."
            ),
            "- AC status is checked for both executables before a case contributes to any geometric mean.",
            "- Algorithm-level wins and ordinary code-generation differences are reported separately by the bounded diagnostic; neither is silently discarded from the primary mean.",
            "- Absolute seconds are specific to this A53 Linux board. Only same-board paired "
            "ratios should be compared; they are not substitutes for official XCZU15EG times.",
        ]
    )

    if failures:
        lines.extend(
            [
                "",
                "## Non-comparable Cases",
                "",
                "| Case | Clang | Macrohard |",
                "|---|---|---|",
            ]
        )
        for row in failures:
            lines.append(
                f"| {row['case']} | {row['clang_status']} | "
                f"{row['macrohard_status']} |"
            )

    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return geomean_slowdown, failures
