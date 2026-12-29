"""Run with python3 -m unittest discover -s examples/linux on Linux."""

import errno
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import unittest


def ipv6_loopback_usable():
    if not socket.has_ipv6:
        return False
    try:
        with socket.socket(socket.AF_INET6, socket.SOCK_DGRAM) as probe:
            probe.bind(("::1", 0))
    except OSError as exc:
        if exc.errno in (errno.EAFNOSUPPORT, errno.EADDRNOTAVAIL, errno.EPROTONOSUPPORT):
            return False
        raise
    return True


class ReporterTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="server with spaces ")
        self.addCleanup(directory.cleanup)
        self.helper = Path(directory.name) / "steamerrorreporter"
        self.original = self.helper.with_suffix(".real")
        subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-O2",
                        Path(__file__).with_name("steamerrorreporter.c"),
                        "-o", self.helper], check=True)

    def test_missing_or_recursive_original(self):
        for invalid in ("missing", "hardlink"):
            with self.subTest(invalid=invalid):
                if invalid == "hardlink":
                    os.link(self.helper, self.original)
                result = subprocess.run([self.helper], capture_output=True, timeout=3)
                self.assertEqual(result.returncode, 126)
                self.assertIn(b"missing or recursive original", result.stderr)

    def check_udp(self, family, host):
        # Use a native executable to observe argv[0]; a shebang would replace it.
        self.original.symlink_to("/bin/bash")
        with socket.socket(family, socket.SOCK_DGRAM) as udp, \
                socket.socket() as tcp, socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as ipc:
            udp.bind((host, 0))
            address = udp.getsockname()
            script = '''
                test ! -e /proc/self/fd/"$1" || exit 1
                test -S /proc/self/fd/"$2" || exit 2
                test -S /proc/self/fd/"$3" || exit 3
                printf '%s\n' "$0" "$4"
                read -r line
                exit 37
            '''
            fds = (udp.fileno(), tcp.fileno(), ipc.fileno())
            name = '/tmp/dumps/assert with spaces.dmp'
            args = [name, '-c', script, name, *map(str, fds), 'test value']
            with subprocess.Popen(args, executable=self.helper, pass_fds=fds, cwd='/',
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as p:
                try:
                    self.assertEqual(p.stdout.readline().strip(), name)
                    self.assertEqual(p.stdout.readline().strip(), 'test value')
                    self.assertEqual(Path(f'/proc/{p.pid}/cmdline').read_bytes().split(b'\0')[0],
                                     name.encode())
                    udp.settimeout(2)
                    udp.sendto(b'alive', address)
                    self.assertEqual(udp.recv(5), b'alive')
                    udp.close()
                    with socket.socket(family, socket.SOCK_DGRAM) as replacement:
                        replacement.bind(address)
                    self.assertIsNone(p.poll())
                    p.communicate('done\n', timeout=3)
                    self.assertEqual(p.returncode, 37)
                finally:
                    if p.poll() is None:
                        p.kill()

    def test_ipv4(self):
        self.check_udp(socket.AF_INET, '127.0.0.1')

    @unittest.skipUnless(ipv6_loopback_usable(), 'IPv6 loopback unavailable')
    def test_ipv6(self):
        self.check_udp(socket.AF_INET6, '::1')
