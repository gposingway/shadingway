# v0.22 autonomous session log

> Running diary of the overnight session that implements ADR 0001 —
> Progressive Training Lifecycle. Each entry timestamped, includes what
> was decided and *why*. The plan is a hypothesis; this log captures
> where reality bent it.

## Session start

**Goal:** ship v0.22 (all four phases of ADR 0001) by morning. Branch:
`v0.22-training-lifecycle`. Push commits as I go. User available
for clarification via game (HTTP API on running v0.21 build); not
available for design questions.

**User explicit guidance**: "assume that the plan is naive and
incomplete. we'll discover things - some will block, some will reveal
some insight on the architecture that we got wrong. I'm totally fine
with breaking and rebuilding."

**Translation**: don't be precious. The four-phase ordering is a
suggestion, not a constraint. Refactor existing code aggressively if
the new architecture demands it. Throw out my own work if a better
shape emerges.

---

## Entry 1 — provisional seed_loader.h sketched

Wrote `ffxiv/seed_loader.h` describing the runtime INI-loader interface.
Source resolution order: shadingway-seed-hashes.ini → REST INI →
embedded. Marked as **provisional** — willing to throw out if the
unified-trained-set work in Phase 3 reveals the seed loader should
have a different shape (e.g., maybe the seed shouldn't live in a
separate file at all; maybe it's a section of `shadingway-trained.json`
with provenance flag indicating it came from REST INI).

Going to push forward with the current shape and revisit if Phase 3
contradicts it.

---
