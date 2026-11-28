# System shutdown and power control

`svctl shutdown` and `svctl poweroff` request poweroff. `svctl reboot`
requests a restart. These use the existing authenticated control socket.
The supervisor forwards one action on a private Unix socketpair inherited
from PID 1. The supervisor protects the descriptor with CLOEXEC before
starting services. It rejects further power requests and service mutations
after queueing the action. PID 1 latches the first action it accepts. The
CLI acknowledges queueing. The console reports the eventual result.

A direct TERM or INT to PID 1 stops services and leaves PID 1 in reap-only
mode. A spontaneous supervisor failure also takes the reap-only path.
Host mode and standalone supervision have no system power channel.

## Shutdown phases

1. The supervisor waits for dependent groups to exit before stopping their
   prerequisites. A group receives TERM, up to five seconds of grace and
   one second for reaping after KILL. At 19 seconds the supervisor sends TERM
   in reverse topological order to remaining groups. This gives the last
   groups a shared five-second grace period within a 25-second overall cap.
2. PID 1 gives the supervisor up to 30 seconds. After the supervisor leaves,
   PID 1 signals and reaps any adopted children within the remaining
   deadline. The ordinary adoption grace is up to eight seconds with a
   further second after KILL. A child cleanup error stops the power path.
3. A worker in the same mount namespace makes propagation private, syncs
   filesystems and snapshots `/proc/self/mountinfo`. It checks visible mount
   IDs with `statx`. A mount is unmounted only after its children and only
   when the visible mount at that path has the expected ID. Teardown uses
   ordinary unmount, with no lazy detach or force. The worker syncs and
   remounts a persistent root read-only. In-memory early boot roots stay
   mounted.
4. PID 1 waits up to 30 seconds for this worker using a signal descriptor.
   It invokes the kernel power operation after a successful worker exit.

Sync, unmount, remount and child cleanup failures prevent the power syscall.
The console reports the failure and PID 1 remains alive to reap children.
Some mounts may already have been removed. A timed-out worker can remain in
uninterruptible kernel sleep. Swap files or other kernel references can pin
mounts. Storage stack teardown, swap deactivation and recovery console
remain outside this implementation.

## Validation

GCC 16.2.1 Release and Clang 23.1.5 Debug with ASan, LeakSanitizer and UBSan
passed all four CTest entries each, including 37 named-socket integration
cases. The two new integration scenarios cover host rejection of power
commands and dependent-before-prerequisite teardown.

The QEMU checks ran with QEMU 11.1.3 TCG, Linux 7.3.5-arch1-1, 256 MiB
and static BusyBox 1.35 on an isolated VM with disposable disks. The
original diskless smoke also passed. See [QEMU fixtures](QEMU.md).

| VM fixture | Observed result |
| --- | --- |
| shutdown and poweroff | Kernel poweroff in both runs, nested mount removed before its parent, competing action rejected, TERM-ignoring service killed, payload and ext4 verified offline |
| reboot | Kernel logged restart, second boot read the same data, then powered off. Offline payload and ext4 checks passed |
| active swap file | Unmount failed with EBUSY, PID 1 entered reap-only mode and the guest remained running |
| ext4 root disk plus separate ext4 data disk | Booted directly from the root disk with a writable root. Poweroff succeeded, both images passed e2fsck and the data image retained the payload |

The disk-root run packed the poweroff fixture files into a disposable
64 MiB ext4 root image and created initial console nodes within the image.
The storage service used `/dev/vdb` for its data mount. The kernel command
line selected `root=/dev/vda rootwait rw init=/etc/myinit/myinit`.
This covers a small disk-backed root rather than a full LFS installation.

## Idle cost

Both GCC Release builds ran concurrently on one host in `myinit --test`
with eight `sleep` services and no control traffic after convergence. Each
of three 30-second windows used process counters and `smaps_rollup`.
CPU accounting resolution was 100 ticks per second. Baseline `bd4c4ee`
already included [the event-loop optimization](CORE-HARDENING.md).

| Process | Voluntary switches per 30 s | CPU ticks per 30 s | RSS, KiB | PSS, KiB |
| --- | ---: | ---: | ---: | ---: |
| myinit, before → after | 0 → 0 | 0 → 0 | 3852 → 3876 | 288–293 → 312–317 |
| supervisor, before → after | 0 → 0 | 0 → 0 | 4344 → 4452 | 445–475 → 388–480 |
