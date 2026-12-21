---
name: pre-pr-check
description: Check the current GingerSlicer branch against the repository rules (AGENTS.md) before a commit is pushed or a pull request is opened or updated - private data in a public repo, undocumented GINGER_* debug variables, unguarded stderr output, whitespace-only edits in upstream files, test scaffolding, profile version bumps, PR size and topics - and draft the PR description from the real diff. Use when the user asks to open, update or prepare a PR, asks whether a branch or commit is clean, or before any git push.
---

# Pre-PR check

Read-only: this skill reports, it never fixes, commits, pushes or opens a PR on its own.

## 1. Run the scan

```
git fetch origin main
python .claude/skills/pre-pr-check/scan.py --base origin/main            # what the PR will show
python .claude/skills/pre-pr-check/scan.py --base origin/main --worktree # also uncommitted changes
```

Use another `--base` when the PR targets a different branch. The script prints `[FAIL]`, `[WARN]` and
`[INFO]` lines and exits 1 if anything FAILs.

Private names (people, customers, hosts) are blocked through `~/.claude/pre-pr-check-terms.txt`, one
term per line, outside the repo. If the scan says the file is missing, tell the user; never write
those terms into the repository.

## 2. Read the results

- **FAIL** must be fixed before the PR:
  - `private:*` — IPs, local paths, emails, secrets, pasted assistant output, private terms.
  - `env-undocumented` — add the variable to `docs/ginger/DFM.md` §7 (Debug tooling index), or
    delete the variable and its code if it is dead.
  - `whitespace-only` — restore the file from the base branch.
  - `no-tests` — automated tests are not supported in this fork.
  - `profile-version` — bump `version` in all 41 versioned Ginger profiles.
  - `conflict-marker`.
- **WARN** needs a look:
  - `stderr-print` — open the line and confirm a `GINGER_*` guard really covers it; the scan only
    looks at the 80 lines above.
  - `todo` — do it or open an issue.
  - `commit-subject`, `commit-email`.
  - `docs` — update DFM/GLOSSARY when behaviour or options changed.
  - `one-topic`, `other-branches` — see step 3.
- **INFO**: size, areas touched, profile value changes (they go in the description).

## 3. Check what the scan cannot

- **One topic.** From the `areas` line and `git log --oneline <base>..HEAD`, say whether the branch is
  one topic. If not, propose how to split it (which commits or files go in which PR). If the branch
  contains another open PR (`other-branches`), say so: that PR would be merged twice or superseded.
- **Upstream files.** For files that exist in OrcaSlicer, skim the hunks: no reformatting, no
  unrelated edits.
- **Gated behaviour.** New Ginger behaviour is behind an option that is off by default; with it off,
  output is unchanged. Old `.3mf` projects still load (`handle_legacy`).
- **Comments and docs** explain the code as it is, without chronicle or people's names.
- **Verification.** Ask the user what was built and sliced (project, plate, printer test). Do not
  invent tests.

## 4. Draft the PR

Only when the user asks. Start from `.github/pull_request_template.md` and write from the diff, in
short plain English:

- **Title**: what the PR changes (e.g. `feat: strappo stop exit for the pellet screw law`), never the
  branch name.
- **Description**: what changes and why; every group of files touched, including profile version
  bumps and, separately, profile value changes; anything that changes default output.
- **Tests**: what was actually built, sliced or printed, and what could not be tested.

Show the draft to the user. They open the PR, or tell you to.

## 5. Report

Reply with a short table: FAIL count and items, WARN items worth acting on, one-topic verdict, and
the next action. Do not paste the full scan output unless asked.
