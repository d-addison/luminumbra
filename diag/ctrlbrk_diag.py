"""Diag only (#2141): where does Ctrl+Break go on a GitHub-hosted Windows runner?"""
import ctypes, os, subprocess, sys, tempfile, time
from ctypes import wintypes
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools" / "ci"))
import ci_paths as gate  # noqa: E402

k = ctypes.WinDLL("kernel32", use_last_error=True)
k.GetConsoleWindow.restype = wintypes.HWND
k.GetConsoleProcessList.argtypes = (ctypes.POINTER(wintypes.DWORD), wintypes.DWORD)


def console_state(tag):
    ids = (wintypes.DWORD * 64)()
    n = k.GetConsoleProcessList(ids, 64)
    print(f"[{tag}] GetConsoleCP={k.GetConsoleCP()} window={k.GetConsoleWindow()} "
          f"console_processes={n} err={ctypes.get_last_error()}", flush=True)


CHILD = r'''
import ctypes, pathlib, sys, time
from ctypes import wintypes
k = ctypes.WinDLL("kernel32", use_last_error=True)
seen = pathlib.Path(sys.argv[1] + ".ctrl")
@ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.DWORD)
def on_ctrl(kind):
    seen.write_text(str(kind), encoding="utf-8")
    return False
k.SetConsoleCtrlHandler(on_ctrl, True)
print("child console", k.GetConsoleCP(), flush=True)
try:
    pathlib.Path(sys.argv[1] + ".ready").write_text("ready", encoding="utf-8")
    if sys.argv[2] == "long":
        time.sleep(30)
    else:
        for _ in range(300):
            time.sleep(0.1)
finally:
    print("finally ran", flush=True)
'''


def variant(work, mode):
    script = work / "child.py"
    script.write_text(CHILD, encoding="utf-8")
    base = str(work / mode)
    argv = gate._python_test_argv((str(script), base, mode))
    child = subprocess.Popen(argv, cwd=work, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             **gate._new_group_kwargs())
    deadline = time.monotonic() + 20
    while not Path(base + ".ready").exists() and time.monotonic() < deadline:
        time.sleep(0.05)
    sent = time.monotonic()
    try:
        child.send_signal(gate.signal.CTRL_BREAK_EVENT)
        send = "ok"
    except OSError as error:
        send = f"OSError {error}"
    try:
        child.wait(timeout=10)
    except subprocess.TimeoutExpired:
        child.kill()
        child.wait()
    out = child.stdout.read().decode("utf-8", "replace").replace("\r\n", " | ").replace("\n", " | ")
    ctrl = Path(base + ".ctrl")
    print(f"  mode={mode} send={send} exit={child.returncode} after={time.monotonic() - sent:.1f}s "
          f"ctrl_seen={ctrl.read_text(encoding='utf-8') if ctrl.exists() else 'NO'} out={out}", flush=True)


def run_all(tag):
    console_state(tag)
    with tempfile.TemporaryDirectory() as root:
        for mode in ("long", "short"):
            variant(Path(root), mode)


run_all("as-launched")
owned = not k.GetConsoleCP()
if owned:
    print("allocating console like ci_paths.run_python_tests:", bool(k.AllocConsole()), flush=True)
    run_all("after-AllocConsole")
    k.FreeConsole()
