#!/usr/bin/env python3
"""Read-only Linux host checks shared with the one-shot admission supervisor."""

from contextlib import contextmanager
from dataclasses import dataclass
import os
from pathlib import Path
import stat
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import self_hosted_admission as admission  # noqa: E402
from self_hosted_admission import require  # noqa: E402


@dataclass(frozen=True)
class Policy:
    source_uid: int
    source_gid: int
    worker_uid: int
    worker_gid: int
    command: tuple[str, ...]
    home: str
    state: str
    cgroup: str
    LUM_SELF_HOSTED: str
    max_seconds: int


@contextmanager
def directory(path):
    descriptor = admission.open_protected(path, directory=True)
    try:
        yield descriptor
    finally:
        os.close(descriptor)


def read_file(path, limit):
    with os.fdopen(admission.open_protected(path), "rb") as stream:
        size = os.fstat(stream.fileno()).st_size
        require(0 < size <= limit, "invalid host file size")
        data = stream.read(limit + 1)
        require(len(data) == size, "incomplete host file")
        return data


def load_policy(path):
    require(sys.platform == "linux", "Linux required")
    raw = admission.parse_json(read_file(path, admission.MAX_JSON))
    require(type(raw) is dict and set(raw) == set(Policy.__annotations__), "invalid policy fields")
    require(type(raw["command"]) is list, "invalid command")
    raw["command"] = tuple(raw["command"])
    policy = Policy(**raw)
    admission.validate_command(policy.command)
    for item in (policy.home, policy.state, policy.cgroup, policy.LUM_SELF_HOSTED):
        admission.absolute_path(item)
    for number in (policy.source_uid, policy.source_gid, policy.worker_uid, policy.worker_gid):
        require(admission.positive_integer(number) and number < 2**31, "invalid account")
    require(policy.source_uid != policy.worker_uid and policy.source_gid != policy.worker_gid,
            "source and worker must be separate")
    require(admission.positive_integer(policy.max_seconds) and policy.max_seconds <= 3600, "invalid lifetime")
    return policy


def switch(policy):
    data = read_file(policy.LUM_SELF_HOSTED, 6).removesuffix(b"\n").lower()
    require(data in (b"true", b"false"), "invalid switch")
    return data == b"true"


def check_accounts(policy):
    import grp
    import pwd

    worker = pwd.getpwuid(policy.worker_uid)
    source = pwd.getpwuid(policy.source_uid)
    require(source.pw_gid == policy.source_gid and worker.pw_gid == policy.worker_gid,
            "wrong primary group")
    require(worker.pw_dir == policy.home and worker.pw_shell in
            ("/usr/sbin/nologin", "/sbin/nologin", "/usr/bin/false", "/bin/false"), "login or home mismatch")
    require(set(os.getgrouplist(worker.pw_name, worker.pw_gid)) == {worker.pw_gid}, "supplementary groups")
    group = grp.getgrgid(worker.pw_gid)
    require(group.gr_name == worker.pw_name and not set(group.gr_mem) - {worker.pw_name}
            and group.gr_name not in {"root", "sudo", "wheel", "adm", "docker", "lxd", "disk", "shadow"},
            "private worker group required")
    for account in pwd.getpwall():
        if account.pw_name != source.pw_name:
            require(account.pw_uid != source.pw_uid, "shared service bridge identity")
        if account.pw_name != worker.pw_name:
            require(account.pw_uid != worker.pw_uid and account.pw_gid != worker.pw_gid
                    and account.pw_dir != worker.pw_dir, "shared worker account, group or home")


def check_home(policy):
    # Even unknown credential formats and dotfiles fail. Never open any entry.
    with directory(policy.home) as home, os.scandir(home) as entries:
        require(next(entries, None) is None, "nonempty worker home")


def check_worker(policy):
    descriptor = admission.open_worker(policy.command[0])
    try:
        info = os.fstat(descriptor)
        execute = stat.S_IXGRP if info.st_gid == policy.worker_gid else stat.S_IXOTH
        require(info.st_mode & execute and not os.fstatvfs(descriptor).f_flag & os.ST_NOEXEC,
                "adapter unavailable to worker")
    finally:
        os.close(descriptor)


def check_state(policy):
    with directory(policy.state) as state:
        require(stat.S_IMODE(os.fstat(state).st_mode) == 0o700 and os.access(".", os.W_OK, dir_fd=state),
                "private writable replay directory required")
        require(not os.fstatvfs(state).f_flag & os.ST_RDONLY, "read-only replay directory")


def check_cgroup_mount(descriptor):
    # Match the opened directory's device, not a path prefix or lookalike files.
    device = os.fstat(descriptor).st_dev
    identity = f"{os.major(device)}:{os.minor(device)}"
    with open("/proc/self/mountinfo", encoding="utf-8", errors="surrogateescape") as mounts:
        require(any(line.split()[2] == identity and " - cgroup2 " in line for line in mounts),
                "cgroup v2 required")


def check_empty(cgroup):
    descriptor = os.open("cgroup.events", os.O_RDONLY | os.O_NOFOLLOW, dir_fd=cgroup)
    with os.fdopen(descriptor, "rb") as events:
        lines = events.read(4097)
        require(len(lines) <= 4096 and b"populated 0" in lines.splitlines()
                and b"frozen 0" in lines.splitlines(), "busy or frozen cgroup")


def check_leaf(cgroup):
    check_cgroup_mount(cgroup)
    with os.scandir(cgroup) as entries:
        require(not any(entry.is_dir(follow_symlinks=False) for entry in entries), "dedicated leaf required")
    check_empty(cgroup)
    descriptor = os.open("cgroup.type", os.O_RDONLY | os.O_NOFOLLOW, dir_fd=cgroup)
    with os.fdopen(descriptor, "rb") as kind:
        require(kind.read(32) == b"domain\n", "domain cgroup required")
    for name in ("cgroup.procs", "cgroup.kill"):
        info = os.stat(name, dir_fd=cgroup, follow_symlinks=False)
        require(stat.S_ISREG(info.st_mode) and info.st_uid == 0 and not info.st_mode & 0o022
                and os.access(name, os.W_OK, dir_fd=cgroup), "unavailable cgroup control")


def check_containment(policy):
    with directory(policy.cgroup) as cgroup:
        check_leaf(cgroup)


def qualify(path):
    checks = (
        ("dedicated non-login worker and separate source", check_accounts),
        ("empty protected home without shared credentials", check_home),
        ("protected ELF adapter", check_worker),
        ("private replay directory", check_state),
        ("empty writable cgroup v2 leaf and kill control", check_containment),
        ("readable LUM_SELF_HOSTED", switch),
    )
    try:
        policy = load_policy(path)
    except (ValueError, OSError, KeyError):
        policy = None
    print("PASS host policy" if policy else "FAIL host policy")
    success = policy is not None
    for label, check in checks:
        try:
            require(policy is not None, "unavailable policy")
            result = check(policy)
        except (ValueError, OSError, KeyError):
            print("FAIL", label)
            success = False
        else:
            detail = (" (on)" if result else " (off)") if check is switch else ""
            print("PASS", label + detail)
    return 0 if success else 1


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("Usage: qualify_self_hosted.py ABSOLUTE_POLICY_PATH")
    raise SystemExit(qualify(sys.argv[1]))
