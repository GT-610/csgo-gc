# CI tests

Checks for `.github/workflows/build.yml` that can run without touching GitHub.

The workflow's publish logic is ordinary shell, so it can be exercised locally:
`validate_workflow.py` parses the workflow, asserts the invariants the release
design depends on, and extracts every `run:` script into `scripts/` (ignored by
git). `test_publish.sh` then runs those extracted scripts against a stub `gh`
that keeps release state on disk, covering:

| Scenario | What it pins down |
| --- | --- |
| all three platforms build | one release, three assets, checksums, `Latest` claimed |
| macOS cancelled | the other platforms still publish |
| backfill macOS | the same release gains the asset, checksums and metadata follow |
| every leg failed | no empty release is created |
| old commit backfilled | the `Latest` badge does not move backwards |
| platform re-run | nothing duplicated or overwritten |
| unmerged commit dispatched | refused |
| merged ancestor dispatched | accepted |

## Running

```sh
python validate_workflow.py     # structural checks, also extracts scripts/
bash test_publish.sh            # runs the scenarios, validates first
```

Both need PyYAML (`pip install pyyaml`). `test_publish.sh` looks for an
interpreter that has it and honours `PYTHON=<path>` when several Pythons are
installed. On Windows, use a bash that can see the checkout, for example MSYS2:

```sh
C:/msys64/usr/bin/bash.exe -lc 'export PATH=/usr/local/bin:/usr/bin:/bin; bash test_publish.sh'
```

These run by hand; CI does not invoke them. They exist because the publish job
cannot be unit tested any other way short of pushing to `main`.
