"""A command adapter. No approval authority or review policy lives here."""

import shlex
import subprocess
from uuid import uuid4

from . import brief
from .common import exclusive, require
from .record import Journal


def run(journal, command):
    argv = shlex.split(command)
    require(argv and "{brief}" in command and "{receipt}" in command,
            "command must contain {brief} and {receipt}")
    while True:
        journal = journal.prepare()
        name = brief.write(journal)
        if not name or journal.open or journal.task()["role"] == "owner":
            return journal
        task = journal.task()
        receipt = f"docs/evidence/golden-path/{journal.item}/{task['input_hash']}.json"
        dest = journal.root / receipt
        if not dest.exists():
            dest.parent.mkdir(parents=True, exist_ok=True)
            staged = dest.with_suffix(f".{uuid4().hex}.tmp")
            output = staged.relative_to(journal.root).as_posix()
            args = [arg.format(brief=name, receipt=output,
                               item=journal.item, role=task["role"], step=task["step"],
                               part=task["part"] or "") for arg in argv]
            subprocess.run(args, cwd=journal.root, check=True)
            with exclusive(journal.root, journal.item):
                current = Journal(journal.root, journal.item)
                require(not current.outdated and current.events == journal.events,
                        "inputs changed while the command ran")
                current.submission(output)
                require(not dest.exists(), "another runner already saved this receipt")
                staged.replace(dest)
        journal = journal.record(receipt)
