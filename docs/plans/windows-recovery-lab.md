# Windows recovery lab runbook

How to show that saved data survives a power cut on Windows, for #2556 (Windows rows of #508).
The code is in the tree; the evidence is not. Nothing here has run against a Windows guest yet.

The result covers the recorded virtual machine and its virtual storage stack only. It does not
certify physical power loss, a physical disk or its write cache.

## How it works

| Part | Runs on | File |
|---|---|---|
| Host test, writes requests and verdicts | Linux host | `test/persistence/native_recovery_controller_test.cpp` |
| Lab controller, drives the guest | Linux host | `tools/qualify/windows_guest_controller.py` |
| Guest, runs the save and holds at the cut | Windows guest | `test/persistence/native_recovery_guest.cpp` |
| Offline reader | anywhere | `tools/qualify/native_lab.py` |

The cells are the Linux ones: `RecoveryQualification.<case>.<mechanism>`, six cases by three
mechanisms, once per guest toolchain (`windows-msvc`, `windows-ucrt64`). Each cell has two runs:

1. **Red control.** The guest stops at the case's cut, then durably removes the journal and its
   receipts, as if the commit point had been acknowledged too early. After the interruption the
   inspection must refuse the volume with `retired-before-retry`. Otherwise nothing is recorded.
2. **Real run.** The host writes a request only after it has checked the red control again from
   the copied images. The controller answers with the five receipts. The host derives the verdict
   from the copied trace and images.

A reset counts only if the guest comes back in a new boot, on the same volume, and Windows has
logged a new Kernel-Power event 41 (it went down without a shutdown).

## What the owner must provide

- A decision to run the lab, and a time window in which the VM host may be used.
- A VM host whose hypervisor can cut a guest's power from the command line, without asking the
  guest to shut down. Never a workstation, a shared machine or an ordinary CI runner.
- A licensed Windows image. Obtaining it and accepting its licence is the owner's step.
- Two disposable guests, or one that is used for one toolchain after the other. Each has:
  - an account with administrator rights (the guest keeps a boot marker in `HKLM`);
  - a separate, persistent NTFS test volume, for example `T:`, that survives the reset;
  - a work directory on another drive, for example `C:\lab\work`;
  - automatic start of the remote command channel (such as OpenSSH) after a boot.
- A guest that is reachable again well within **45 seconds** of the power cut. The host allows
  50 seconds per phase, and that limit is not to be raised for a slow guest.
- The storage description for `storage_fingerprint`: hypervisor and version, disk image format,
  controller type and host cache mode. Host caching must not acknowledge flushes it did not do.
- The owner's names for `guest_id` and `controller_id`.

## Prepare

1. Build the guest from the candidate commit with each toolchain, in Release, with
   `-DLUMINUMBRA_RECOVERY_LAB=ON`, target `native_recovery_guest`. Copy it into the guest with
   the runtime DLLs it needs.
2. On the Linux host, build `native_recovery_controller_test` from the same commit with
   `-DLUMINUMBRA_RECOVERY_LAB=ON`.
3. In the guest, create the volume and work directories, then read the guest's identity:
   `native_recovery_guest.exe --identify --volume T:\lab`. It must print the expected toolchain
   and a volume that starts with `ntfs:`.
4. Create the plan: `native_batch.py plan` with the `lab` family set to
   `{"lane": "<Linux host lane>", "guest_lane": "windows-msvc"}`, and a second plan for
   `windows-ucrt64`.
5. Write one binding per plan. All values are strings; both directories are absolute paths on the
   host. Copy the executable digest and volume from step 3.

```json
{
  "schema": "luminumbra.recovery_lab_binding.v1",
  "class": "lab",
  "plan_digest": "<64 hex digits>",
  "lane": "windows-msvc",
  "candidate": "<40 hex digits>",
  "exchange": "/lab/msvc/exchange",
  "red_control": "/lab/msvc/red-control",
  "guest_id": "<owner's name for the guest>",
  "guest_executable_sha256": "<from --identify>",
  "volume_id": "ntfs:<32 hex digits, from --identify>",
  "storage_fingerprint": "<storage description>",
  "controller_id": "<owner's name for the controller>"
}
```

6. Write the controller config. Each `transport` entry is an argument list run without a shell on
   the host; the example uses OpenSSH and libvirt. Each may take at most 20 seconds.

```json
{
  "schema": "luminumbra.windows_guest_lab.v1",
  "disposable": true,
  "binding": "/lab/msvc/binding.json",
  "guest": {
    "executable": "C:\\lab\\native_recovery_guest.exe",
    "volume": "T:\\lab",
    "work": "C:\\lab\\work"
  },
  "transport": {
    "exec": ["ssh", "-o", "ConnectTimeout=3", "lab-guest", "{args}"],
    "fetch": ["scp", "-q", "-r", "lab-guest:{source}", "{destination}"],
    "terminate": ["ssh", "lab-guest", "taskkill", "/F", "/PID", "{pid}"],
    "reset": ["virsh", "reset", "lab-guest"],
    "events": ["ssh", "lab-guest", "wevtutil", "qe", "System", "/f:xml", "/q:*[System[(EventID=41)]]"]
  }
}
```

   `reset` must cut the power of exactly this guest. The controller checks the guest's toolchain,
   executable and volume right before it, but cannot see which machine the command names.
   Guest paths may not contain spaces.

## Run

Repeat for each toolchain. Start with a single reset cell and check it before running the rest.

1. Record the red controls:
   `python3 tools/qualify/windows_guest_controller.py --config msvc.json red-control`
2. Start the controller and leave it running:
   `python3 tools/qualify/windows_guest_controller.py --config msvc.json serve`
3. In another terminal run the host cells in the same order. Each cell is four CTests:

```sh
export LUMINUMBRA_RECOVERY_LAB_BINDING=/lab/msvc/binding.json
ctest --test-dir build/lab -j1 --output-on-failure -R '^RecoveryQualification\.'
```

4. Keep the whole exchange, the red controls, the binding, the config, the guest binaries'
   digests and the CTest log.

Add `--cell matching_restore.abrupt_vm_reset` (repeatable) to run chosen cells. An existing cell
or red control is refused, not overwritten: to repeat one, use new `exchange` and `red_control`
directories, so that every attempt is kept.

## Reading a refusal

| Reason | Meaning |
|---|---|
| `red-control-missing`, `red-control-not-red` | No usable red control for this cell; run step 1 for it. |
| `wrong-guest-toolchain`, `wrong-guest-lane` | Evidence of one toolchain offered for the other. |
| `volume-not-ntfs` | The binding does not name an NTFS volume. |
| `unexpected-shutdown-unproven` | Windows logged no new event 41: the reset was not a power cut. |
| `reset-same-boot` | The guest never restarted. |
| `phase-timeout:<phase>` | That phase took longer than 50 seconds. |
| `retired-before-retry` in a real run | The journal was gone before recovery: a real durability failure. |
