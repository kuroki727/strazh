#!/usr/bin/env python3
"""Exercise the kernel power calls and disk durability in disposable QEMU guests."""
from pathlib import Path
import signal
import subprocess
import sys
import tempfile


def main():
    if len(sys.argv) != 4 or sys.argv[3] not in ('shutdown', 'poweroff', 'reboot', 'busy'):
        sys.exit('usage: qemu-power.py KERNEL INITRAMFS shutdown|poweroff|reboot|busy')
    kernel, archive, mode = sys.argv[1:]
    with tempfile.TemporaryDirectory(prefix='strazh-vm-disk-') as work:
        disk = Path(work) / 'data.img'
        with disk.open('xb') as file:
            file.truncate(32 * 1024 * 1024)
        subprocess.run(['mkfs.ext4', '-q', str(disk)], check=True)
        qemu = ['qemu-system-x86_64', '-accel', 'tcg', '-m', '256', '-display', 'none',
                '-monitor', 'none', '-serial', 'stdio', '-nic', 'none', '-kernel', kernel,
                '-initrd', archive, '-append', 'rdinit=/etc/myinit/myinit console=ttyS0 panic=-1',
                '-drive', f'file={disk},format=raw,if=virtio,cache=none']
        guest = subprocess.Popen(qemu, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        stayed_alive = False
        try:
            output, _ = guest.communicate(timeout=20 if mode == 'busy' else 90)
        except subprocess.TimeoutExpired:
            guest.send_signal(signal.SIGTERM)
            try:
                output, _ = guest.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                guest.kill()
                output, _ = guest.communicate()
            if mode != 'busy':
                sys.stdout.buffer.write(output)
                sys.exit('VM did not power off within the deadline')
            stayed_alive = True
        sys.stdout.buffer.write(output)
        sys.stdout.buffer.flush()
        output = output.replace(b'\r\n', b'\n')

        if mode == 'busy':
            expected = (b'STRAZH_QEMU_WRITER_FLUSHED', b'/persist: Device or resource busy',
                        b'filesystem shutdown failed: filesystem unmount failed',
                        b'boot/runtime failure; PID 1 remains in reap-only mode')
            if (not stayed_alive or any(marker not in output for marker in expected)
                    or b'requesting poweroff' in output or b'Kernel panic' in output
                    or b'STRAZH_QEMU_FAIL' in output):
                sys.exit('VM did not fail closed on a busy mount')
            print('PASS: busy mount prevented physical poweroff')
            return

        required = [
            b'STRAZH_QEMU_FIRST_BOOT', b'STRAZH_QEMU_WRITER_FLUSHED',
            b'ERR shutdown already requested', b'exited stubborn exit_code=-1 signal=9',
            b'unmounted /persist/nested test', b'unmounted /persist\n',
            b'filesystems clean; requesting poweroff', b'Power down',
        ]
        if mode == 'reboot':
            required += [b'filesystems clean; requesting reboot', b'Restarting system',
                         b'STRAZH_QEMU_SECOND_BOOT']
        if (guest.returncode != 0 or any(marker not in output for marker in required)
                or b'STRAZH_QEMU_FAIL' in output or b'Kernel panic' in output
                or (mode != 'reboot' and b'STRAZH_QEMU_SECOND_BOOT' in output)
                or output.find(b'unmounted /persist/nested test') >
                output.find(b'unmounted /persist\n')):
            sys.exit('VM did not complete the requested power sequence')
        data = subprocess.check_output(['debugfs', '-R', 'cat /data', str(disk)],
                                       stderr=subprocess.DEVNULL)
        if data != b'strazh-durable-data\n':
            sys.exit('Shutdown data missing or incorrect on the detached disk')
        subprocess.run(['e2fsck', '-fn', str(disk)], check=True)
        print(f'PASS: real VM {mode}, dependency ordering, TERM/KILL, clean disk and saved data')


if __name__ == '__main__':
    main()
