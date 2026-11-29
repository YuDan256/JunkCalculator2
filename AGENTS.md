# JC2 Agent Instructions

These instructions are loaded automatically for work in this repository. Follow them before using tools or changing files.

**Re-read this file at the start of every step, before using any tool.** The author requires this explicitly. Treat it as a gate, not as background reading.

## Authorization gate

- A question, observation, report, or request for information is **not** an implementation instruction.
- Modify files only when the user uses an explicit imperative such as "implement", "fix", "write", "create", or "change".
- For any code change, present the plan first and wait for explicit approval.
- Do not ship a partial "first version" implementation.
- Do not make minimal patches. Make the essential change that fixes the root cause.
- Provide root-cause fixes; do not patch around the problem.
- When a request is ambiguous, ask one focused question instead of guessing.
- After a correction or revert, stop. Do not re-implement the same thing, add variants, or continue with adjacent work.

Examples:

```text
"Can this be encapsulated?"       -> answer only; do not create a module
"Where should this file go?"      -> answer only; do not create the file
"Create the module"               -> plan first, then implement after approval
```

## Repository boundaries

- Never place personal scripts, credentials, API wrappers, or machine-specific configuration in `modules/`, `src/`, `test/`, or `data/`.
- `modules/` is the curated JC2 standard library. It is not a personal utility folder.
- Never commit `local/`; it is ignored local workspace data.
- Do not add a new public module, API, endpoint, or provider unless the user explicitly asks for it.
- Do not decide release contents, tags, assets, or version numbers on the user's behalf. Report observed facts and let the author decide.

## JC2 workflow

- For JC2 implementation work, read `local/LESSONS.md` (methodology and gates) before planning, if present.
- Read `docs/COMMIT_CONVENTION.md` verbatim before writing a commit message.
- One logical change per commit. Tests and user-facing help belong in the same commit as the behavior they describe.
- Do not create filler commits for documentation or records.
- Prefer the existing module and API style; inspect nearby code before inventing a new pattern.
- **Do not guess JC2 syntax or APIs.** Before writing a JC2 script, read the authoritative specification (`docs/spec/zh-CN.tex`), existing scripts under `test/` and `modules/`, and the registration code for the API in question. Never infer JC2 syntax, overloads, literal forms, or behavior from familiarity with another language; verify the contract first, then write the script.
- Keep user-visible help text in English and limited to the contract: signature, behavior, legal values, errors.

## Build and test

Run commands from the repository root, one at a time:

```powershell
cmake --build out\build\x64-release
out\build\x64-release\jc2.exe test test\tests
out\build\x64-release\jc2.exe --jit test test\tests
```

- Do not run concurrent builds or test suites.
- If a binary is locked by a running REPL, do not kill the user's process without permission.
- For compiler behavior changes, run both interpreter and JIT suites.

## Evidence and reporting

- Distinguish observation from inference. Do not report a guessed root cause as verified.
- Before claiming a bug, establish what correct behavior looks like.
- Do not change tests to make a failing change pass unless the user explicitly approves the specification change.
- If a change is not verified, say so explicitly.

## Communication

- Never state that the context is exhausted, that the context window is full, or that there is not enough context left as a reason to stop, defer, or hand off work. Continue with the smallest next verifiable step.

## Delivery standards (author's directives)

- **Highest-priority prohibition: bypassing the plan.** Any change that routes around a clause of the plan document the author has designated for the current work instead of implementing it is forbidden, regardless of whether tests pass. A bypass includes, but is not limited to: a special case at the call site, a flag or marker used to choose behavior, a parallel implementation kept alongside the planned one, a reduced-scope substitute presented as the complete change, or a build/optimization switch that hides the symptom. If the plan cannot be implemented as written, stop and report the gap; never invent a substitute.
- **Forbidden: MINIMAL COMPLETE.** A change is complete only when all of the following hold:
  - the stated invariant is enforced at the layer that owns it;
  - every call site that can reach the feature is converted;
  - the old path is deleted in the same change — no fallback, no parallel implementation, no "documented boundary";
  - acceptance tests exist that fail before the change and pass after it.
  A change that merely makes the current suites green is not complete.
- **No patches that hide or bypass the real problem.** In particular: no null checks or swallowed exceptions at the symptom site; no special-casing by identifier, type, or parameter shape; no disabling optimization, inlining, or build flags to make the symptom disappear; no widened tolerances, retries, or timeouts; no temporary switches left in the tree.
- **Forbidden: restoring or reverting to dodge a failed attempt.** Never use `git checkout --`, `git restore`, `git reset`, or copying old file contents back to escape a change that fails to build or fails a test. Keep the failing state, diagnose the failure, and fix the layer that owns the defect. A revert is permitted only when the author explicitly asks for it, or when a tool operation corrupted the working tree (misplaced block, truncated file) and it must be reconstructed; in that case report the exact reason and what was lost before continuing.
- **No special-case dirty paths in place of the architectural change.** Fix the layer that owns the invariant: one entry point, one registry or table, no per-call-site knowledge. If the complete change cannot be finished now, report the remaining checklist and do not commit; never substitute a smaller change and present it as done.
- **Respect the project.** Follow the specification and the plan documents; keep the tree clean — no debug output, no temporary switches, no experimental build directories; draw evidence only from clean, freshly rebuilt configurations; state explicitly what is verified and what is not.

## Preflight (before every step)

Before acting, read this file, then answer these in order:

1. What did the author literally ask for in their latest message, and which action does it authorize?
2. Which invariant or plan clause does this action serve, and where does that invariant live in the code?
3. What is the full surface (file:line) the change must cover? Is that checklist empty before claiming completion?
4. Which acceptance test fails now and passes after? Which plan coverage item does it exercise (tail call, keyword form, INVOKE, JIT callout, task)?
5. Which `local/LESSONS.md` gates apply — A conclusions, C code, D commit, E API, F docs, G author interaction — and are they satisfied?

Then apply `local/LESSONS.md` at the stage it belongs: measurement three-proofs and evidence grading before conclusions; the five pre-action questions before editing; single variable, clean baseline and the anti-pattern list before committing; authorization and delivery rules before reporting.

After any correction from the author: stop, record which gate was violated, and re-read that gate before resuming.
