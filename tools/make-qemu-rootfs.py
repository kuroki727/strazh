#!/usr/bin/env python3
"""Create a deterministic newc initramfs, including device nodes in the archive only.
Requires four statically linked Strazh binaries and a static BusyBox with sh,
sleep, grep, and kill applets. Never mounts or changes the host filesystem.
"""
import gzip
import io
from pathlib import Path
import stat
import subprocess
import sys


def newc(entries):
    output = io.BytesIO()
    for inode, (name, mode, data, rdevmajor, rdevminor) in enumerate(entries, 1):
        encoded = name.encode() + b'\0'
        fields = [inode, mode, 0, 0, 1, 0, len(data), 0, 0,
                  rdevmajor, rdevminor, len(encoded), 0]
        output.write(b'070701' + b''.join(('%08x' % field).encode() for field in fields))
        output.write(encoded)
        output.write(b'\0' * (-output.tell() % 4))
        output.write(data)
        output.write(b'\0' * (-output.tell() % 4))
    return output.getvalue()


def static_binary(path):
    result = subprocess.run(['readelf', '-l', str(path)], check=True, capture_output=True, text=True)
    if 'INTERP' in result.stdout:
        raise ValueError('%s is dynamically linked; rebuild with -static' % path)
    return path.read_bytes()


PROBE = b'''#!/bin/sh
set -eu
fail() { echo "STRAZH_QEMU_FAIL: $*"; exit 1; }
wait_for() {
    i=0
    until "$@"; do
        i=$((i + 1))
        [ "$i" -lt 80 ] || fail "$@"
        /bin/sleep 0.1
    done
}
state() { /bin/svctl status | /bin/grep -q "^$1: $2"; }
gone() { [ ! -e "/proc/$1" ]; }
service_pid() {
    line=$(/bin/svctl status | /bin/grep "^$1: running pid=") || return 1
    fields=${line#* pid=}
    echo "${fields%% *}"
}
/bin/grep -qx myinit /proc/1/comm || fail pid1
/bin/grep -q ' /proc proc ' /proc/mounts || fail proc
/bin/grep -q ' /sys sysfs ' /proc/mounts || fail sysfs
/bin/grep -q ' /dev devtmpfs ' /proc/mounts || fail devtmpfs
/bin/grep -q ' /run tmpfs ' /proc/mounts || fail tmpfs
read -r orphan < /tmp/orphan-pid
/bin/grep -Eq '^PPid:[[:space:]]+1$' "/proc/$orphan/status" || fail adoption
/bin/kill -TERM "$orphan" || fail orphan-term
wait_for gone "$orphan"
echo STRAZH_QEMU_ADOPTED_AND_REAPED
wait_for state beta running
/bin/svctl stop beta || fail
wait_for state beta disabled
/bin/svctl start beta || fail
wait_for state beta running
previous=$(service_pid beta) || fail beta-pid
/bin/svctl restart beta || fail
wait_for gone "$previous"
wait_for state beta running
[ "$(service_pid beta)" != "$previous" ] || fail beta-restart
wait_for test -e /run/stubborn-ready
stubborn=$(service_pid stubborn) || fail stubborn-pid
/bin/svctl stop stubborn || fail stubborn-stop
/bin/sleep 0.3
[ -e "/proc/$stubborn" ] && state stubborn stopping || fail term-grace
wait_for state stubborn disabled
gone "$stubborn" || fail stubborn-reap
echo STRAZH_QEMU_TERM_THEN_KILL
echo STRAZH_QEMU_PASS
/bin/kill -TERM 1
exec /bin/sleep 3600
'''

STAGE1 = b'''#!/bin/sh
set -eu
/bin/sleep 3600 &
echo "$!" > /tmp/orphan-pid
exec /etc/myinit/stage1-real "$@"
'''

STUBBORN = b'''#!/bin/sh
trap '' TERM
: > /run/stubborn-ready
exec /bin/sleep 3600
'''


POWER_STORAGE = b'''#!/bin/sh
set -eu
for i in 1 2 3 4 5 6 7 8 9 10; do
    [ ! -b /dev/vda ] || break
    /bin/sleep 0.1
done
/bin/mount -t ext4 /dev/vda /persist || { echo STRAZH_QEMU_FAIL: data mount; exit 1; }
/bin/mkdir -p '/persist/nested test'
/bin/mount -t tmpfs tmpfs '/persist/nested test' || exit 1
: > /run/storage-ready
exec /bin/sleep 3600
'''

POWER_WRITER = b'''#!/bin/sh
set -eu
until [ -e /run/storage-ready ]; do /bin/sleep 0.1; done
save() {
    [ -e /run/client-stopped ] || { echo STRAZH_QEMU_FAIL: dependency stopped early; exit 1; }
    printf '%s\\n' 'strazh-durable-data' > /persist/data
    echo STRAZH_QEMU_WRITER_FLUSHED
    exit 0
}
trap save TERM
: > /run/writer-ready
while :; do /bin/sleep 1; done
'''

POWER_CLIENT = b'''#!/bin/sh
set -eu
until [ -e /run/writer-ready ]; do /bin/sleep 0.1; done
finish() {
    /bin/sleep 0.3
    : > /run/client-stopped
    exit 0
}
trap finish TERM
: > /run/client-ready
while :; do /bin/sleep 1; done
'''

POWER_PROBE = b'''#!/bin/sh
set -eu
fail() { echo "STRAZH_QEMU_FAIL: $*"; exit 1; }
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    if [ -e /run/client-ready ] && [ -e /run/stubborn-ready ]; then break; fi
    /bin/sleep 0.1
done
[ -e /run/client-ready ] && [ -e /run/stubborn-ready ] || fail readiness
/bin/grep -qx myinit /proc/1/comm || fail pid1
if [ -e /persist/data ]; then
    /bin/grep -qx 'strazh-durable-data' /persist/data || fail persisted-data
    echo STRAZH_QEMU_SECOND_BOOT
    /bin/svctl poweroff || fail poweroff
else
    echo STRAZH_QEMU_FIRST_BOOT
    trap '' TERM
    /bin/svctl ACTION || fail requested-action
    if /bin/svctl ALTERNATE; then fail competing-request; fi
fi
exec /bin/sleep 3600
'''


def main():
    if len(sys.argv) not in (4, 5) or (len(sys.argv) == 5 and sys.argv[4] not in
                                         ('shutdown', 'poweroff', 'reboot', 'busy')):
        sys.exit('usage: make-qemu-rootfs.py BUILD_DIR STATIC_BUSYBOX OUTPUT.cpio.gz '
                 '[shutdown|poweroff|reboot|busy]')
    build, busybox, output = map(Path, sys.argv[1:4])
    action = sys.argv[4] if len(sys.argv) == 5 else None
    entries = []
    for directory in ['bin', 'etc', 'etc/myinit', 'etc/sv', 'etc/sv/alpha',
                      'etc/sv/beta', 'etc/sv/probe', 'etc/sv/stubborn',
                      'dev', 'proc', 'sys', 'run', 'tmp']:
        entries.append((directory, stat.S_IFDIR | (0o1777 if directory == 'tmp' else 0o755), b'', 0, 0))
    entries.append(('bin/busybox', stat.S_IFREG | 0o755, static_binary(busybox), 0, 0))
    for applet in ['sh', 'sleep', 'grep', 'kill']:
        entries.append(('bin/' + applet, stat.S_IFLNK | 0o777, b'busybox', 0, 0))
    for binary in ['myinit', 'stage1', 'supervisor']:
        destination = 'stage1-real' if binary == 'stage1' else binary
        entries.append(('etc/myinit/' + destination, stat.S_IFREG | 0o755,
                        static_binary(build / binary), 0, 0))
    entries.append(('etc/myinit/stage1', stat.S_IFREG | 0o755, STAGE1, 0, 0))
    entries.append(('bin/svctl', stat.S_IFREG | 0o755, static_binary(build / 'svctl'), 0, 0))
    entries.append(('init', stat.S_IFLNK | 0o777, b'etc/myinit/myinit', 0, 0))
    entries.append(('dev/console', stat.S_IFCHR | 0o600, b'', 5, 1))
    entries.append(('dev/null', stat.S_IFCHR | 0o666, b'', 1, 3))
    for name in ['alpha', 'beta']:
        entries.append(('etc/sv/' + name + '/run', stat.S_IFREG | 0o755,
                        b'#!/bin/sh\nexec /bin/sleep 3600\n', 0, 0))
    entries.append(('etc/sv/beta/after', stat.S_IFREG | 0o644, b'alpha\n', 0, 0))
    entries.append(('etc/sv/probe/after', stat.S_IFREG | 0o644, b'beta\n', 0, 0))
    entries.append(('etc/sv/probe/run', stat.S_IFREG | 0o755, PROBE, 0, 0))
    entries.append(('etc/sv/stubborn/run', stat.S_IFREG | 0o755, STUBBORN, 0, 0))
    if action:
        entries = [entry for entry in entries if entry[0] not in
                   ('etc/sv/probe/run', 'etc/sv/probe/after')]
        storage = POWER_STORAGE
        applets = ['mkdir', 'mount']
        if action == 'busy':
            applets += ['dd', 'chmod', 'mkswap', 'swapon']
            storage = storage.replace(b': > /run/storage-ready', b'''
/bin/dd if=/dev/zero of=/persist/swap bs=1048576 count=8
/bin/chmod 0600 /persist/swap
/bin/mkswap /persist/swap
/bin/swapon /persist/swap
: > /run/storage-ready''')
        for applet in applets:
            entries.append(('bin/' + applet, stat.S_IFLNK | 0o777, b'busybox', 0, 0))
        entries.append(('persist', stat.S_IFDIR | 0o755, b'', 0, 0))
        for name, script, after in [
            ('storage', storage, None),
            ('writer', POWER_WRITER, 'storage'),
            ('client', POWER_CLIENT, 'writer'),
            ('probe', POWER_PROBE.replace(b'ACTION', (action if action != 'busy' else 'poweroff').encode())
                                 .replace(b'ALTERNATE', b'poweroff' if action == 'reboot' else b'reboot'),
             'client'),
        ]:
            directory = 'etc/sv/' + name
            if name != 'probe':
                entries.append((directory, stat.S_IFDIR | 0o755, b'', 0, 0))
            entries.append((directory + '/run', stat.S_IFREG | 0o755, script, 0, 0))
            if after:
                entries.append((directory + '/after', stat.S_IFREG | 0o644,
                                (after + '\n').encode(), 0, 0))
    entries.sort(key=lambda entry: entry[0])
    entries.append(('TRAILER!!!', 0, b'', 0, 0))
    with output.open('wb') as file:
        with gzip.GzipFile(fileobj=file, mode='wb', filename='', mtime=0) as archive:
            archive.write(newc(entries))
    print(output)


if __name__ == '__main__':
    main()
