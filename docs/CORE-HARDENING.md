# Strazh core hardening

## Audit

Baseline commit `7608470` contains four executables. PID 1 runs stage1 and
supervises the service manager. The manager already provides a Linux subreaper,
service sessions, an exec-error pipe, bounded control I/O, deterministic
topological ordering and rejection of missing or cyclic dependencies. The
existing suites covered these mechanisms and passed at baseline, including
32 named-socket integration cases and the original diskless QEMU smoke test.

| Finding | Change |
| --- | --- |
| Both event loops polled every 50 ms. PID 1 also polled once a second after shutdown. | Wait for signal, socket and exec events with the nearest active deadline. Reap-only mode uses `sigwaitinfo`. Polling remains during bounded shutdown to discover newly adopted live processes. |
| Reaping a terminating leader immediately killed descendants, cutting short their TERM grace. A stuck group could receive KILL on every loop indefinitely. | Preserve the group's TERM deadline after leader exit. Escalate once and allow a bounded reap interval. Deliver shutdown TERM in reverse topological order under a shared grace period. |
| Group signalling used the old numeric ID after reaping the leader. A sustained high rate of child exits could monopolize the reap path. | Kill an unexpected exit's group before releasing the leader PID via `waitid(WNOWAIT)` and `waitpid`. For delayed signalling after leader exit, require a matching adopted group member. Limit the number of children reaped per turn and continue promptly after reaching the limit. |
| Exponential backoff capped the retry frequency while allowing a permanent restart loop. Services had no critical failure policy. | Latch a failed service after five consecutive failures. The optional `critical` marker makes budget exhaustion trigger bounded shutdown and a supervisor error. |
| Pending service exec had no deadline. The `after` size/type checks and read used different path lookups. | Apply a 30-second setup/exec deadline, leave dependents blocked while exec is pending, and enforce the dependency-file size bound on the descriptor being read. |

The four-executable layout, command syntax and runtime dependencies are
preserved. The `failed` status and the retry budget are intentional changes to
service behavior. Dependencies gate new starts on successful exec. Applications
manage their own readiness and running dependents continue after prerequisite
loss.

## Validation

- GCC 16.2.1 Release with strict warnings, all four CTest entries passed.
- Clang 23.1.5 Debug with strict warnings, ASan including LeakSanitizer and
  UBSan with halt-on-error, all four CTest entries passed.
- Both runs required named Unix sockets and each integration run executed 35
  cases. New regressions cover budget exhaustion and explicit recovery,
  critical failure propagation, and a group member completing its TERM cleanup
  after its leader exits. The core suite also exercises an expired exec pipe
  with a real child and verifies that an oversized dependency file is rejected.
- clang-format 18.1.8, whitespace and script checks passed. The four release
  gate tests passed. Installation to a temporary `DESTDIR` produced the
  expected LFS staging layout under `/etc/myinit` and `/bin`.
- QEMU 11.1.3 with TCG, 256 MiB and Linux 7.3.5-arch1-1 booted static Strazh as
  PID 1. The guest verified all four mount types, PID 1 orphan adoption and
  reaping, stop/start/restart with a new PID, TERM grace and SIGKILL for a
  stubborn service, and successful TERM shutdown of PID 1 into reap-only
  mode. The VM had no disks, network or host shares.
- A second QEMU boot used a temporary initramfs with a marked service whose
  run script exits with status 7, and a probe that sleeps instead of requesting
  shutdown. The serial log confirmed five launches, a critical failure,
  TERM for the probe, and PID 1 staying alive in reap-only mode after the
  supervisor exited with an error.

QEMU input SHA-256:

| Input | SHA-256 |
| --- | --- |
| Linux bzImage | `17e17e6d713b9c3ab492bb3088c7da485b866098077fee04e8ab30b17d375d68` |
| Debian BusyBox 1.35.0 static | `3d9f2889d6782537624a4e1a10e68a2ddd53e0ee8bac02676f27308f42ec6bf6` |
| Extended smoke initramfs | `c9d2c610b5c3c73bc23bc9a4ddc532e9226093eb33493f36e236e4e8a25ab2ad` |
| Critical-failure initramfs | `7b87e49afbe2c56655b68774bc8c6f1bcc7480a21f2a3bee70cce2b3e7e31d73` |

## Idle resource use

Both builds used GCC Release with identical flags, on the same host, in
`myinit --test` with eight identical services running `sleep`. After readiness
converged, both trees ran concurrently with no control requests for three
30-second windows. Counters came from `/proc/PID/stat` and `status`, and memory
from `smaps_rollup`. The table covers the controlling processes only.
CPU accounting resolution was 100 ticks per second.

| Process | Voluntary context switches per 30 s | CPU ticks per 30 s | RSS, KiB | PSS, KiB |
| --- | ---: | ---: | ---: | ---: |
| myinit, before → after | 598 → 0 | 1 → 0 | 3844 → 3828 | 285–289 → 285–288 |
| supervisor, before → after | 598 → 0 | 1–2 → 0 | 4436 → 4432 | 435–464 → 386–476 |

The PSS ranges overlap. These windows characterize steady idle behavior.
Startup latency and sustained control traffic performance were outside the
measurement.

## Remaining limits

The verified environments were a temporary host-mode fixture and a diskless
Linux VM. Full LFS disk boot, physical machines and filesystem teardown still
need validation. Real PID 1 remains in reap-only mode after shutdown or a fatal
runtime failure. Poweroff, reboot and emergency recovery are outside this
implementation.

Supervision assumes foreground services whose descendants stay in the service
group. Escaped sessions, uninterruptible kernel tasks and a blocked inherited
diagnostic stream can exceed userspace cleanup guarantees. The old group-existence
probe still uses a numeric PGID and can conservatively report a cleanup failure
if the identifier is reused. Application-level readiness and cgroup containment
remain outside the service model.
