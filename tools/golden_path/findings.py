"""A finding has its own history, even if the work which raised it is superseded."""

from .common import digest, fields, identifier, local, note, read, require, sha
from .evidence import artifact


def opened(root, task, receipt, source, pinned=None):
    rows = receipt.get("findings", [])
    require(isinstance(rows, list), "expected findings list")
    for row in rows:
        fields(row, "id what proof proposed_change affects")
        require(row["affects"] in {"look", "split", "target"}
                and (row["affects"] != "target" or task["part"]), "name the affected design")
        # Replaying an opened finding keeps the proof as first seen; a later change to the
        # file is judged by the journal, which can reopen the finding.
        proof = (pinned or {}).get(row["proof"]) or artifact(
            root, "proof", row["proof"], "application/octet-stream")
        yield dict(event="finding", id=identifier(row["id"]), state="open",
                   from_step=task["step"], part=task["part"], what=note(row["what"]),
                   reporter=receipt["actor"],
                   proposed_change=note(row["proposed_change"]), affects=row["affects"],
                   evidence=[proof], source=digest(source))


def decision(root, finding, name, *, verify_proof=False):
    if verify_proof:
        for ref in finding["evidence"]:
            require(sha(local(root, ref["path"])) == ref["sha256"],
                    "finding proof changed, reopen before deciding")
    proof = artifact(root, "decision", name, "application/json")
    data = read(local(root, name))
    fields(data, "finding_hash actor role state reason when")
    require(data["finding_hash"] == digest(finding), "wrong finding")
    require(data["actor"] != finding["reporter"], "self decision")
    require(data["role"] in {"owner", "independent"} and
            data["state"] in {"accepted", "rejected", "owner"}, "invalid decision")
    if data["state"] == "owner" or (
        data["state"] == "accepted" and finding["affects"] in {"look", "target"}
    ):
        require(data["role"] == "owner", "the owner must decide a change to an agreed look")
    return dict(event="decision", id=finding["id"], state=data["state"],
                reason=note(data["reason"]), decided_by=identifier(data["actor"]),
                role=data["role"], when=note(data["when"]), evidence=proof)
