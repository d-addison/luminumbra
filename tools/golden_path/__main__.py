"""Start, inspect and advance a golden path from the repository root."""

import argparse
import json
from pathlib import Path
import subprocess
import sys

from . import brief, runner
from .addons import PROFILE, gate
from .common import read, require, save
from .addons.game import ROOT
from .path import freeze
from .record import Journal, start


def main(argv=None, root=ROOT):
    parser = argparse.ArgumentParser(prog="golden_path")
    commands = parser.add_subparsers(dest="action", required=True)
    commands.add_parser("status")
    check = commands.add_parser("check")
    check.add_argument("--parent", action="store_true")
    check.add_argument("--base")
    check.add_argument("--root")
    commands.add_parser("freeze").add_argument("kind")
    commands.add_parser("profile").add_argument("--out")
    for name in ("start", "next", "record", "run", "migrate"):
        command = commands.add_parser(name)
        command.add_argument("item")
        command.add_argument("--base")
        if name == "start":
            command.add_argument("kind")
            command.add_argument("--context")
        if name == "record":
            command.add_argument("receipt")
        if name == "run":
            command.add_argument("--command", required=True)
    args = parser.parse_args(argv)
    try:
        if args.action == "freeze":
            print(freeze(args.kind))
        elif args.action == "profile":
            document = PROFILE.build(root)
            if args.out:
                destination = (root / args.out).resolve()
                require(destination.is_relative_to(root), "write the profile inside this repository")
                save(destination, document)
                print(f"profile  {args.out}  {len(document['entries'])} entries, "
                      f"{len(document['unknown'])} unknown")
            else:
                print(json.dumps(document, indent=2))
        elif args.action == "check":
            target = Path(args.root).resolve() if args.root else root
            ref = args.base or ("HEAD^" if args.parent else None)
            gate.check(target, gate.history(target, ref) if ref else None)
        elif args.action == "status":
            print(f"{'ITEM':18} {'KIND':12} DONE OPEN  NEXT")
            for file in sorted((root / gate.HOME / "records").glob("*.json")):
                journal = Journal(root, file.stem)
                print(f"{file.stem:18} {journal.path['id']:12} {len(journal.done):4} "
                      f"{len(journal.open):4}  {brief.status(journal)}")
        else:
            if args.action == "start":
                reviewed = ()
                if args.context:
                    source = (root / args.context).resolve()
                    require(source.is_relative_to(root), "use context from this repository")
                    reviewed = read(source)
                journal = start(root, args.item, args.kind, base=args.base).prepare(reviewed)
            else:
                journal = Journal(root, args.item, base=args.base)
            if args.action == "record":
                journal = journal.record(args.receipt)
            elif args.action == "migrate":
                journal = journal.migrate()
            elif args.action == "run":
                journal = runner.run(journal, args.command)
            if args.action in ("next", "run"):
                journal = journal.prepare()
                path = brief.write(journal)
                if path:
                    print(f"brief  {path}")
            print(f"{args.item}  {brief.status(journal)}")
            if args.action in ("next", "run") and journal.pending and not journal.open:
                task = journal.task()
                print(task["check"])
                print("deliver  " + ", ".join(
                    f"{role} ({medium})" for role, medium in task["outputs"].items()))
        return 0
    except (OSError, ValueError, KeyError, TypeError, IndexError, AttributeError,
            subprocess.CalledProcessError) as error:
        print(f"golden path: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
