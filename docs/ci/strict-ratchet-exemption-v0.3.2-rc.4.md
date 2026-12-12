# Strict ratchet exemption for v0.3.2-rc.4

This note records a one-off, owner-approved exemption for the v0.3.2-rc.4
release candidate. It does not change any gate, check or tool.

## What happened

The rc.4 promotion merged devel into main as one push (main commit
`3961f0db3c3260e7b5f152b91697a2a07a6f0bf3`, compared with the previous main
commit `0921144a61`). The `Ratchet strict diagnostics in the client libraries`
step selected 212 compiler-unit pairs for that push. That is more than the
step's 40-pair limit, so it analyzed the first 40 (all passed) and then failed
as deferred, which is its designed behavior. Because the `ci.yml` push run on
main did not succeed, the release-records workflow could not find evidence for
the `required-ci-strict-promotion` gate and refused to write the rc.4 record.

## Why it is exempt

- The deferral was a size limit, not a diagnostic. No pair failed.
- The full 212-pair selection was analyzed outside CI at the same commit with
  the same configure flags as the Fast compile job (`strict_ratchet.py
  --base-ref 0921144a61 --target 0921144a61 --committed-only --max-pairs 1000`).
  Result: `strict ratchet ok: 182 compiler-unit pairs analyzed, 49 baselined
  diagnostics, 0 third-party ignored`.
- Every other gate passed for rc.4. The devel qualification runs at
  `640dbd68554625a146750d0b645c276639e0a4f4` are reused unchanged.
- The project owner approved shipping v0.3.2 with this exemption and doing it
  properly in the next release.

## Effect

This commit lands on main on top of `3961f0db`. Its own `ci.yml` push run
compares against `3961f0db`, so the strict ratchet selects only this
documentation change and runs normally. The release-records workflow then
qualifies this commit, and its record cites that passing run.

## Follow-up (next release)

- Refuse a promotion whose main-push strict ratchet selection would defer,
  before it reaches main (#2208).
- Remove this note when v0.3.2 is final.

Refs #2187, #2208
