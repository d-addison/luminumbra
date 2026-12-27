"""Reserve an assignment across launch, publication and journal recording."""

import shlex
import subprocess
from uuid import uuid4

from . import brief
from .common import exclusive, require


def run(journal, command):
    argv = shlex.split(command)
    require(argv and "{brief}" in command and "{receipt}" in command,
            "command must contain {brief} and {receipt}")
    with exclusive(journal.work, journal.item, "runner"):
        journal = journal.refresh()
        while True:
            journal = journal.prepare()
            name = brief.write(journal)
            if not name or journal.open or journal.task()["role"] == "owner":
                return journal
            task = journal.task()
            receipt = f"{journal.game.receipts}/{journal.item}/{task['input_hash']}.json"
            dest = journal.root / receipt
            try:
                journal.submission(receipt)
            except (OSError, ValueError, KeyError, TypeError, IndexError, AttributeError):
                dest.parent.mkdir(parents=True, exist_ok=True)
                staged = dest.with_suffix(f".{uuid4().hex}.tmp")
                output = staged.relative_to(journal.root).as_posix()
                args = [arg.format(brief=name, receipt=output, item=journal.item,
                                   role=task["role"], step=task["step"], part=task["part"] or "")
                        for arg in argv]
                try:
                    subprocess.run(args, cwd=journal.root, check=True)
                    with exclusive(journal.work, journal.item):
                        current = journal.refresh()
                        require(not current.outdated and current.events == journal.events,
                                "inputs changed while the command ran")
                        current.submission(output)
                        staged.replace(dest)
                finally:
                    staged.unlink(missing_ok=True)
            journal = journal.record(receipt)
