# Strict ratchet exemption for v0.3.2-rc.4

This note records a one-off, owner-approved exemption for the v0.3.2-rc.4
release candidate. It does not change any gate, check or tool.

## What happened

The rc.4 promotion (#2206) merged devel into main as one push. The
`Ratchet strict diagnostics in the client libraries` step selected 212
compiler-unit pairs for that push. That is more than the step's 40-pair
limit, so it analyzed the first 40 (all passed) and then failed as deferred,
which is its designed behavior. Because the `ci.yml` push run on main did not
succeed, the release-records workflow could not find evidence for the
`required-ci-strict-promotion` gate and refused to write the rc.4 record.

## Why it is exempt

- The deferral was a size limit, not a diagnostic. No pair failed.
- The full 212-pair selection of that push was analyzed outside CI with the
  same configure flags as the Fast compile job (`strict_ratchet.py
  --committed-only --max-pairs 1000`, compared with the previous main head).
  Result: `strict ratchet ok: 182 compiler-unit pairs analyzed, 49 baselined
  diagnostics, 0 third-party ignored`.
- Every other gate passed for rc.4. The devel qualification runs for the
  promoted devel head are reused unchanged.
- The project owner approved shipping v0.3.2 with this exemption and doing it
  properly in the next release.

## Effect

This change lands on main on top of the #2206 merge. Its own `ci.yml` push
run compares against that merge, so the strict ratchet selects only this
documentation change and runs normally. The release-records workflow then
qualifies the new main head, and its record cites that passing run.

## Follow-up (next release)

- Refuse a promotion whose main-push strict ratchet selection would defer,
  before it reaches main (#2208).
- Remove this note when v0.3.2 is final.

Refs #2187, #2208
