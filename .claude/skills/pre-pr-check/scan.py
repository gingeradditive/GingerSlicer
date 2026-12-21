#!/usr/bin/env python3
"""Pre-PR scan for GingerSlicer: checks the diff of the current branch against the rules in AGENTS.md.

Usage (from the repository root):
    python .claude/skills/pre-pr-check/scan.py [--base origin/main] [--worktree]

--base       branch the PR will target (default origin/main; fetch it first)
--worktree   also include uncommitted changes (default: committed branch only, i.e. what the PR shows)

Extra private terms (customer names, people, hostnames) that must never appear in the public repo
can be listed one per line in ~/.claude/pre-pr-check-terms.txt. That file lives outside the repo on
purpose: listing them here would publish them.

Exit code: 0 = no FAIL, 1 = at least one FAIL. WARN items need a human look but do not fail.
"""
import argparse
import os
import re
import subprocess
import sys
from collections import Counter, defaultdict
from pathlib import Path

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")

SELF = ".claude/skills/pre-pr-check/"
PROFILES = "resources/profiles/"
DOCS = ("docs/ginger/DFM.md", "docs/ginger/GLOSSARY.md")


def git(*args):
    return subprocess.run(["git", *args], capture_output=True, text=True, encoding="utf-8",
                          errors="replace", check=True).stdout


def added_lines(diff_args):
    """Yield (path, line_no, text) for every added line of the diff."""
    path, line_no = None, 0
    for raw in git("diff", "-U0", "--no-color", *diff_args).splitlines():
        if raw.startswith("+++ "):
            path = raw[6:] if raw.startswith("+++ b/") else None
        elif raw.startswith("@@"):
            m = re.search(r"\+(\d+)", raw)
            line_no = int(m.group(1)) if m else 0
        elif raw.startswith("+") and path:
            yield path, line_no, raw[1:]
            line_no += 1


class Report:
    def __init__(self):
        self.items = []

    def add(self, level, check, msg):
        self.items.append((level, check, msg))

    def print(self):
        order = {"FAIL": 0, "WARN": 1, "INFO": 2}
        for level, check, msg in sorted(self.items, key=lambda i: order[i[0]]):
            print(f"[{level}] {check}: {msg}")
        n = Counter(i[0] for i in self.items)
        print(f"\nsummary: {n['FAIL']} FAIL, {n['WARN']} WARN, {n['INFO']} INFO")
        return 1 if n["FAIL"] else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base", default="origin/main")
    ap.add_argument("--worktree", action="store_true")
    a = ap.parse_args()

    merge_base = git("merge-base", a.base, "HEAD").strip()
    diff_args = [merge_base] if a.worktree else [merge_base, "HEAD"]
    r = Report()

    # ---- size and topics -------------------------------------------------------------------------
    commits = git("log", "--format=%H%x09%ae%x09%s", f"{merge_base}..HEAD").splitlines()
    files = [f for f in git("diff", "--name-only", *diff_args).splitlines() if f]
    numstat = git("diff", "--numstat", *diff_args).splitlines()
    plus = sum(int(x.split("\t")[0]) for x in numstat if x.split("\t")[0].isdigit())
    minus = sum(int(x.split("\t")[1]) for x in numstat if x.split("\t")[1].isdigit())
    areas = Counter("/".join(f.split("/")[:3 if f.count("/") >= 3 else 2]) if f.startswith("src/")
                    else f.split("/")[0] for f in files)
    r.add("INFO", "size", f"{len(commits)} commits, {len(files)} files, +{plus}/-{minus} lines vs {a.base}")
    r.add("INFO", "areas", ", ".join(f"{k} ({v})" for k, v in areas.most_common(12)))
    if plus + minus > 3000 or len(files) > 40:
        r.add("WARN", "one-topic", "large PR: check that it is ONE topic, otherwise split it")
    other_open = git("branch", "-r", "--merged", "HEAD").split()
    head = git("rev-parse", "HEAD").strip()
    stale = [b for b in other_open if b.startswith("origin/") and b not in ("origin/HEAD", "origin/main", "->")
             and git("rev-parse", b).strip() != head
             and git("rev-list", "--count", f"{merge_base}..{b}").strip() != "0"]
    if stale:
        r.add("WARN", "other-branches", "this branch already contains these remote branches (open PRs?): "
              + ", ".join(stale[:10]))

    # ---- commits ---------------------------------------------------------------------------------
    for line in commits:
        sha, email, subject = (line.split("\t") + ["", ""])[:3]
        if re.match(r"(?i)\s*(wip|fixup!|squash!|tmp|test commit)\b", subject):
            r.add("WARN", "commit-subject", f"{sha[:9]} '{subject}' (squash-merge hides it, but name the change)")
        if email and not email.endswith("users.noreply.github.com"):
            r.add("WARN", "commit-email", f"{sha[:9]} author email {email} is public on GitHub")

    # ---- added lines -----------------------------------------------------------------------------
    terms_file = Path.home() / ".claude" / "pre-pr-check-terms.txt"
    terms = [t.strip() for t in terms_file.read_text(encoding="utf-8").splitlines()
             if t.strip() and not t.startswith("#")] if terms_file.exists() else []
    if not terms:
        r.add("INFO", "private-terms", f"no {terms_file} (optional list of names/customers/hosts to block)")

    private = [
        ("ip-address", re.compile(r"\b(?:25[0-5]|2[0-4]\d|1?\d?\d)(?:\.(?:25[0-5]|2[0-4]\d|1?\d?\d)){3}\b")),
        ("local-path", re.compile(r"(?i)\b[a-z]:[\\/](?:users|documents|drive)|/home/[a-z]|/Users/[A-Za-z]|"
                                  r"drive condivisi|shared drives|file:///")),
        ("email", re.compile(r"[\w.+-]+@[\w-]+\.[\w.]+")),
        ("secret", re.compile(r"(?i)(api[_-]?key|secret|passw(or)?d|bearer|token)\s*[:=]\s*['\"][^'\"]{6,}|"
                              r"-----BEGIN [A-Z ]*PRIVATE KEY|ghp_[A-Za-z0-9]{20,}|sk-[A-Za-z0-9]{20,}")),
        ("ai-paste", re.compile(r"cci:\d+://|<issue-number>|Suggerimento commit|As an AI")),
    ]
    hygiene = [
        ("conflict-marker", "FAIL", re.compile(r"^(<<<<<<<|>>>>>>>|=======$)")),
        ("todo", "WARN", re.compile(r"\b(TODO|FIXME|XXX|HACK)\b")),
        ("if-0", "WARN", re.compile(r"^\s*#\s*if\s+0\b")),
    ]
    stderr_re = re.compile(r"std::cerr|fprintf\s*\(\s*stderr|std::cout|\bprintf\s*\(")
    env_re = re.compile(r"getenv\s*\(\s*\"(GINGER_[A-Z0-9_]+)\"")
    new_env = defaultdict(list)
    prints = []
    by_file = defaultdict(list)
    for path, n, text in added_lines(diff_args):
        by_file[path].append((n, text))
        if path.startswith(SELF):
            continue
        is_version = path.startswith(PROFILES) and '"version"' in text
        for name, rx in private:
            m = rx.search(text)
            if not m or (name == "ip-address" and is_version):
                continue
            if name == "email" and m.group(0).endswith(("noreply.github.com", "anthropic.com")):
                continue
            r.add("FAIL", f"private:{name}", f"{path}:{n}: {text.strip()[:140]}")
        for t in terms:
            if re.search(r"(?i)\b" + re.escape(t) + r"\b", text):
                r.add("FAIL", "private:term", f"{path}:{n}: contains '{t}'")
        for name, level, rx in hygiene:
            if rx.search(text):
                r.add(level, name, f"{path}:{n}: {text.strip()[:140]}")
        if path.endswith((".cpp", ".hpp", ".h", ".c")):
            for v in env_re.findall(text):
                new_env[v].append(f"{path}:{n}")
            if stderr_re.search(text):
                prints.append((path, n))

    # stderr prints: a print with no debug guard in the 80 lines before it (whole file) is suspicious
    guard = re.compile(r"getenv|GINGER_|debug|dbg|DEBUG|profile|PROFILE|verbose|dump|stats|trace|hyst|"
                       r"enabled\(\)|catch\s*\(|^\s*#\s*if")
    cache = {}
    for path, n in prints:
        if path not in cache:
            f = Path(path)
            cache[path] = (f.read_text(encoding="utf-8", errors="replace").splitlines() if f.exists()
                           else [t for _, t in by_file[path]])
        ctx = cache[path][max(0, n - 81):n]
        if not any(guard.search(t) for t in ctx):
            r.add("WARN", "stderr-print", f"{path}:{n}: output not visibly behind a GINGER_* guard (check)")

    docs_text = "".join(Path(d).read_text(encoding="utf-8", errors="replace") for d in DOCS if Path(d).exists())
    for v, where in sorted(new_env.items()):
        if v not in docs_text:
            r.add("FAIL", "env-undocumented", f"{v} ({where[0]}) is not documented in DFM.md / GLOSSARY.md")

    # ---- whitespace-only edits (upstream files: keep the diff minimal) ---------------------------
    real = set(git("diff", "-w", "--ignore-blank-lines", "--name-only", *diff_args).split("\n"))
    for f in files:
        if f not in real and Path(f).suffix in (".cpp", ".hpp", ".h", ".c", ".cmake", ".txt"):
            r.add("FAIL", "whitespace-only", f"{f}: only whitespace/blank-line changes, restore the file")

    # ---- forbidden scaffolding -------------------------------------------------------------------
    for f in files:
        if f.startswith("tests/") or "catch2" in f.lower():
            r.add("FAIL", "no-tests", f"{f}: automated tests are not supported in this fork")
    for path, n, text in added_lines(diff_args + ["--", "CMakeLists.txt", "src/CMakeLists.txt"]):
        if re.search(r"BUILD_TESTS|enable_testing|add_subdirectory\s*\(\s*tests", text):
            r.add("FAIL", "no-tests", f"{path}:{n}: {text.strip()}")

    # ---- profiles --------------------------------------------------------------------------------
    prof = [f for f in files if f.startswith(PROFILES)]
    if prof:
        value_changes = []
        for path, n, text in added_lines(diff_args + ["--", PROFILES]):
            if '"version"' not in text and text.strip() not in ("{", "}", ""):
                value_changes.append(f"{path}:{n}: {text.strip()[:100]}")
        r.add("INFO", "profiles", f"{len(prof)} profile files changed; {len(value_changes)} non-version lines"
              " -> list them in the PR description, separately from the version bump")
        for v in value_changes[:20]:
            r.add("INFO", "profile-value", v)
        bump = subprocess.run([sys.executable, "scripts/check_profile_version_bump.py", "--base", a.base],
                              capture_output=True, text=True)
        if bump.returncode != 0:
            r.add("FAIL", "profile-version", "scripts/check_profile_version_bump.py failed:\n    "
                  + (bump.stdout + bump.stderr).strip().replace("\n", "\n    ")[:1500])

    # ---- docs in step with the code --------------------------------------------------------------
    watched = ("src/libslic3r/GCode/PelletScrewLaw", "src/libslic3r/Fill/", "src/libslic3r/WallRibs",
               "src/libslic3r/WallFusion", "src/libslic3r/GCode/CoolingBuffer", "src/libslic3r/calib")
    if any(f.startswith(watched) for f in files) and not any(f in files for f in DOCS):
        r.add("WARN", "docs", "pellet code changed but neither DFM.md nor GLOSSARY.md: update them if the"
              " behaviour or an option changed")

    return r.print()


if __name__ == "__main__":
    os.chdir(git("rev-parse", "--show-toplevel").strip())
    sys.exit(main())
