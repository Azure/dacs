#!/usr/bin/env python3

# Copyright (c) Microsoft Corporation.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Render unit-test coverage reports as Markdown.

Reads the reports produced by the unit-test scripts when COVERAGE_DIR is set:

  <dir>/native/*.lcov   C++ (llvm-cov export)
  <dir>/rust/*.lcov     Rust (cargo llvm-cov)
  <dir>/go/*.xml        Go (gocover-cobertura)
  <dir>/python/*.xml    Python (pytest-cov)

Each --report LABEL=DIR becomes one column (for example one per architecture).
With --diff-base, files changed between that ref and HEAD are listed with their
line coverage and the coverage of their changed lines. Uses only the stdlib.
"""

import argparse
import os
import posixpath
import re
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

LANGUAGES = (
    ("native", "C++"),
    ("rust", "Rust"),
    ("go", "Go"),
    ("python", "Python"),
)
LCOV_SUFFIXES = (".lcov", ".info")
SOURCE_SUFFIXES = {
    "C++": (".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp"),
    "Rust": (".rs",),
    "Go": (".go",),
    "Python": (".py",),
}
# Test and generated sources are excluded from collection, so they are never expected to
# have coverage data. Keep in sync with the native -ignore-filename-regex.
UNMEASURED_EXCLUDE = re.compile(
    r"(^|/)(dependency|_deps|tests?|stress_tests|unittest|\.tests)/"
    r"|\.pb\.(cc|h)$|Test[^/]*\.(cpp|h)$|_test\.go$|(^|/)test_[^/]*\.py$|_test\.py$"
)

# A coverage map is {repository-relative path: {line number: hit count}}.


def warn(message):
    print(f"warning: {message}", file=sys.stderr)


def merge_line(coverage, path, line, hits):
    lines = coverage.setdefault(path, {})
    lines[line] = max(lines.get(line, 0), hits)


class PathNormalizer:
    def __init__(self, repo_root):
        self.repo_root = Path(repo_root).resolve()
        self.bad_paths = set()

    def __call__(self, path, sources=()):
        path = path.replace("\\", "/")
        candidates = [path]
        if not posixpath.isabs(path):
            candidates += [posixpath.join(s, path) for s in sources if s and s != "."]
        for candidate in candidates:
            if posixpath.isabs(candidate):
                try:
                    candidate = Path(candidate).resolve().relative_to(self.repo_root).as_posix()
                except ValueError:
                    continue
            candidate = posixpath.normpath(candidate)
            if not candidate.startswith("../") and (self.repo_root / candidate).is_file():
                return candidate
        normalized = posixpath.normpath(path)
        if posixpath.isabs(normalized) or normalized.startswith("../"):
            self.bad_paths.add(path)
        return normalized


def parse_lcov(report, normalize, coverage):
    path = None
    with open(report, encoding="utf-8", errors="replace") as handle:
        for raw in handle:
            line = raw.strip()
            if line.startswith("SF:"):
                path = normalize(line[3:])
            elif line.startswith("DA:") and path is not None:
                fields = line[3:].split(",")
                try:
                    merge_line(coverage, path, int(fields[0]), int(float(fields[1])))
                except (IndexError, ValueError):
                    warn(f"{report}: ignoring malformed record {line!r}")
            elif line == "end_of_record":
                path = None


def parse_cobertura(report, normalize, coverage):
    root = ET.parse(report).getroot()
    sources = [(s.text or "").strip() for s in root.iter("source")]
    for cls in root.iter("class"):
        filename = cls.get("filename")
        if not filename:
            continue
        path = normalize(filename, sources)
        lines = cls.find("lines")
        if lines is None:
            continue
        for line in lines.iter("line"):
            try:
                merge_line(coverage, path, int(line.get("number")), int(line.get("hits", "0")))
            except (TypeError, ValueError):
                continue


def load_report_dir(report_dir, normalize):
    """Returns {language: coverage map} for the languages present in report_dir."""
    result = {}
    for subdir, language in LANGUAGES:
        directory = Path(report_dir) / subdir
        if not directory.is_dir():
            continue
        coverage = {}
        found = False
        for report in sorted(directory.rglob("*")):
            if not report.is_file() or report.stat().st_size == 0:
                continue
            if report.suffix in LCOV_SUFFIXES:
                parse_lcov(report, normalize, coverage)
            elif report.suffix == ".xml":
                try:
                    parse_cobertura(report, normalize, coverage)
                except ET.ParseError as error:
                    warn(f"{report}: {error}")
                    continue
            else:
                continue
            found = True
        if found:
            result[language] = coverage
    return result


def totals(coverage):
    total = sum(len(lines) for lines in coverage.values())
    covered = sum(1 for lines in coverage.values() for hits in lines.values() if hits > 0)
    return covered, total


def percent(covered, total):
    return f"{100.0 * covered / total:.1f}%" if total else "n/a"


def cell(covered, total):
    return f"{percent(covered, total)} ({covered:,}/{total:,})" if total else "n/a"


def expects_coverage(path, languages):
    """Whether a changed file is a non-test source file of a language with reports."""
    suffixes = tuple(s for language in languages for s in SOURCE_SUFFIXES.get(language, ()))
    return path.endswith(suffixes) and not UNMEASURED_EXCLUDE.search(path)


def changed_lines(repo_root, base):
    """Returns {path: set of added/modified line numbers} for base..HEAD."""
    diff = subprocess.run(
        ["git", "-C", str(repo_root), "diff", "--no-color", "--no-ext-diff", "--no-renames",
         "--unified=0", base, "HEAD", "--"],
        check=True,
        capture_output=True,
        text=True,
    ).stdout
    changes = {}
    path = None
    hunk = re.compile(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@")
    for line in diff.splitlines():
        if line.startswith("+++ "):
            target = line[4:]
            path = target[2:] if target.startswith("b/") else None
        elif path is not None:
            match = hunk.match(line)
            if match:
                start = int(match.group(1))
                count = int(match.group(2)) if match.group(2) is not None else 1
                changes.setdefault(path, set()).update(range(start, start + count))
    return changes


def render(reports, labels, diff, args):
    out = []
    if args.marker:
        out.append(f"<!-- {args.marker} -->")
    out.append(f"## {args.title}")
    out.append("")

    languages = [lang for _, lang in LANGUAGES if any(lang in r for r in reports)]
    if not languages:
        out.append("No coverage reports were found.")
        return "\n".join(out) + "\n"

    out.append("| Language | " + " | ".join(labels) + " |")
    out.append("|---|" + "---:|" * len(labels))
    grand = [[0, 0] for _ in labels]
    for language in languages:
        cells = []
        for index, report in enumerate(reports):
            covered, total = totals(report.get(language, {}))
            grand[index][0] += covered
            grand[index][1] += total
            cells.append(cell(covered, total))
        out.append(f"| {language} | " + " | ".join(cells) + " |")
    out.append("| **Total** | " + " | ".join(f"**{cell(c, t)}**" for c, t in grand) + " |")
    out.append("")
    out.append("Line coverage of unit tests; generated and test files are excluded.")

    if diff is not None:
        merged = {}
        for report in reports:
            for coverage in report.values():
                for path, lines in coverage.items():
                    for line, hits in lines.items():
                        merge_line(merged, path, line, hits)
        rows = []
        unmeasured = []
        for path in sorted(diff):
            lines = merged.get(path)
            if not lines:
                if expects_coverage(path, languages):
                    unmeasured.append(path)
                continue
            covered, total = totals({path: lines})
            instrumented = [line for line in diff[path] if line in lines]
            changed_covered = sum(1 for line in instrumented if lines[line] > 0)
            rows.append((path, covered, total, changed_covered, len(instrumented)))
        # Files with the most uncovered changed lines first.
        rows.sort(key=lambda row: (row[3] - row[4], row[0]))

        out.append("")
        out.append("### Changed files")
        out.append("")
        if not rows:
            out.append("No changed file has coverage data.")
        else:
            changed_covered = sum(row[3] for row in rows)
            changed_total = sum(row[4] for row in rows)
            out.append(
                f"Changed lines covered: **{cell(changed_covered, changed_total)}** "
                f"across {len(rows)} file(s)."
            )
            out.append("")
            out.append("| File | File coverage | Changed lines covered |")
            out.append("|---|---:|---:|")
            for path, covered, total, ch_covered, ch_total in rows[: args.max_files]:
                out.append(
                    f"| `{path}` | {percent(covered, total)} | {cell(ch_covered, ch_total)} |"
                )
            if len(rows) > args.max_files:
                out.append("")
                out.append(f"{len(rows) - args.max_files} more file(s) not shown.")
        if unmeasured:
            # Listed separately so an unmeasured file can't look like full coverage.
            out.append("")
            out.append(
                f"{len(unmeasured)} changed source file(s) have no coverage data "
                "and are not counted in changed-line coverage:"
            )
            out.append("")
            out.extend(f"- `{path}`" for path in unmeasured[: args.max_files])
            if len(unmeasured) > args.max_files:
                out.append(f"- {len(unmeasured) - args.max_files} more file(s) not shown.")
        out.append("")
        out.append(
            "Merged across columns: a line counts as covered if any run executed it."
        )

    if args.footer:
        out.append("")
        out.append(args.footer)
    return "\n".join(out) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--report",
        action="append",
        required=True,
        metavar="LABEL=DIR",
        help="Coverage directory to summarize; repeat for each column.",
    )
    parser.add_argument("--repo-root", default=".", help="Repository root (default: .).")
    parser.add_argument("--diff-base", help="Git ref to diff HEAD against for changed files.")
    parser.add_argument("--title", default="Unit-test coverage")
    parser.add_argument("--marker", help="HTML comment marker to put on the first line.")
    parser.add_argument("--footer", help="Markdown appended after the report.")
    parser.add_argument("--max-files", type=int, default=50)
    parser.add_argument("--output", help="File to append to (default: stdout).")
    parser.add_argument(
        "--strict",
        action="store_true",
        help="Fail if a report has source paths outside the repository.",
    )
    args = parser.parse_args()

    normalize = PathNormalizer(args.repo_root)
    labels, reports = [], []
    for spec in args.report:
        label, sep, directory = spec.partition("=")
        if not sep or not label or not directory:
            parser.error(f"--report expects LABEL=DIR, got {spec!r}")
        labels.append(label)
        reports.append(load_report_dir(directory, normalize) if os.path.isdir(directory) else {})
        if not os.path.isdir(directory):
            warn(f"{directory}: not a directory")

    diff = None
    if args.diff_base:
        try:
            diff = changed_lines(normalize.repo_root, args.diff_base)
        except (OSError, subprocess.CalledProcessError) as error:
            warn(f"cannot diff against {args.diff_base}: {error}")

    for path in sorted(normalize.bad_paths)[:20]:
        warn(f"source path is not repository-relative: {path}")

    markdown = render(reports, labels, diff, args)
    if args.output:
        with open(args.output, "a", encoding="utf-8") as handle:
            handle.write(markdown)
    else:
        sys.stdout.write(markdown)
    return 1 if args.strict and normalize.bad_paths else 0


if __name__ == "__main__":
    sys.exit(main())
