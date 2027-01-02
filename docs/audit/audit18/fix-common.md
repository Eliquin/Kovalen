# Kovalen audit 18 fixes - common brief for every agent

You are fixing confirmed audit 18 findings in Kovalen, an x86-64 OS written from scratch.
Read first: CLAUDE.md (the rules and quality bar bind you), then your findings in the review report named in your task (full text: description, evidence, fix, verify),
and the code around each item; docs/audit/OWNER_AUDIT_COMMAND.md for the standard.
Also read PLAN.md sections 5-7 for security and definition of done.

How to work:
- You are in your own git worktree, based on wip/audit18 (e03d2f7, = Development Helium-856).
  Create your branch (name given in your task) and commit there in
  sensible steps; push with `git push -u origin BRANCH` (retry on network
  errors). Never push to Development, never to the `learnos` remote.
- Every commit message ends with exactly:
  Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>
  Claude-Session: https://claude.ai/code/session_018eyp4grYcto7Sp8RXXZQvp
  No model names anywhere else.
- Each fix: verify the claim against the code first (verdict: true / true
  but harmless / already fixed / wrong). Fix the true ones properly, with a
  test (KTEST, host test, or test program mode) that FAILS without the fix:
  prove it by reverting the fix once and seeing the test fail (a mutation
  check), then restore. Anything you decide not to fix, or that needs the
  owner (a design choice, an MSR outside the allowed list, the Legion),
  stays open in PLAN.md with the reason - never a stub or TODO in code.
- Update PLAN.md in your commits: mark each row/sub-item fixed with the
  test's name, keep the rest open. Docs change with the code.
- Tests: `flock /tmp/kovalen-qemu.lock make test-one KTEST=a,b,c TEST_SMP=4`
  and again with TEST_SMP=1 (KTEST is a comma-separated substring filter,
  at most 159 characters). The QEMU lock is shared by several agents:
  ALWAYS take it, one QEMU at a time, and batch your tests to keep runs few.
  `make host-tests` for host code. Build is `make`. The machine has 4 CPUs
  shared by 4 agents: don't run make -j beyond the default.
- Known flakes, not yours: su_in_a_terminal_window... on 4 CPUs alone,
  mm_stress (K450), random_system_calls_leave_the_kernel_standing (K823).
  `[FAILED] Wi-Fi` log lines are expected fault injection.
- Rules: no `rm -rf` (use find -delete), no foreground sleep, don't grep the
  whole tree, never write to NVMe media, never weaken a gate or permission
  check, MSR writes only to those CLAUDE.md lists, no Linux ABI, no GPL.
  Don't touch /home/user/Kovalen (another session's tree) - only your
  worktree.
- Keep the code style of the file you edit; every new file starts with what
  it does and why; tricky lines get comments.

Report at the end, briefly: per item - verdict, fix, test name, mutation
result; what stays open and why; the exact test counts (4 and 1 CPU); the
branch and last commit.

Audit 18 specifics:
- PLAN.md: add one debt row per finding you handle, in your K-number range
  (given in your task), in the style of the K1601-K1706 rows (audit 17):
  "Audit 18 X, Mn: <what>" with the verdict and, when fixed, "fixed (wip/
  audit18-x): <how>; test <name>". Lows from your report that you don't
  fix: one row each, open, in the same range (short). Don't edit the
  CLAUDE.md status or docs/audit/*; the lead does that at merge.
- The app's own `--selftest` / window scene tests (see the app's
  selftest.c and the KTESTs that run it, e.g. grep the app name in
  src/proc/*_test.c) are the usual place for tests; a KTEST runs them in QEMU.
- The AI rule (docs/AI.md 3.1): anything destructive is KUI_PERSON_ONLY or
  asks the person; refusals name the rule.
