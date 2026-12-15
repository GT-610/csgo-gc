# Linux SRCDS: keep Steam reporting without retaining game UDP ports

This optional helper runs **only in the external reporter process**. It closes
inherited IPv4/IPv6 UDP descriptors above 2, then executes the original Valve
reporter with the same arguments (including the unusual `argv[0]`), environment
and working directory. It leaves standard streams, files, pipes, TCP and Unix
sockets alone. No GC rebuild or change to the game process is required.

Use this only if `ss -H -lunp 'sport = :32000'` (replace the port) shows
`steamerrorrepor` holding the game socket after SRCDS exits. It does not fix
the original assertion, a crash, a stuck upload, TCP conflicts or a second
running server. Removing the reporter can move uploads into SRCDS itself.
Keep the original installed while establishing a baseline. Respect the server's
dump privacy policy: the helper does not disable uploads or sanitize dumps.

## Test and install on one stopped server

Requires Linux with `/proc`, a C compiler and, for tests, Python 3 and Bash.
Build on the target host; the helper can be native 64-bit even for 32-bit
SRCDS. From the directory containing these three files:

```sh
python3 -B -m unittest discover -s . -p test_steamerrorreporter.py -v
cc -std=c11 -O2 -Wall -Wextra -Werror steamerrorreporter.c -o reporter-helper
```

First restore a trusted, unmodified Valve reporter if it was deleted. Stop all
instances sharing the same installation. Use a trusted installation directory
and run as its owner. The following Linux commands assume a regular executable
(not a symlink), no previous helper, and a filesystem supporting hard links.
They stage the replacement before switching names; `ln` refuses to overwrite
a previous backup. Change `bin` to the absolute path of the server's bin folder.

```sh
(
    set -eu
    bin='/absolute/path/to/server/bin'
    target="$bin/steamerrorreporter"
    test -f "$target" && test -x "$target" && test ! -L "$target" || exit 1
    stage=$(mktemp "$bin/.reporter.XXXXXXXX")
    install -m 755 ./reporter-helper "$stage"
    ln -T "$target" "$target.real"
    mv -T "$stage" "$target"
)
```

## Verify and roll back

After restarting, check `status` and normal gameplay. On the next naturally
occurring report, verify `Uploading dump (out-of-process)` and the expected
dump path. While that reporter is still running, check `ss` again: only SRCDS
should own its UDP port, and after `quit` the port should be free. The reporter
can still have its own new sockets. If descriptor enumeration fails, the helper
warns and continues to the original reporter without filtering.

To roll back, stop all instances, enter the verified server `bin` directory,
confirm `steamerrorreporter.real` is the original, then run:

```sh
mv -T steamerrorreporter.real steamerrorreporter
```

Roll back **before** Steam updates or file verification. If an update already
replaced the helper, verify the installed files instead of restoring a stale
backup. No part of this example is installed by the project build or release.
