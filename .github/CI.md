# Continuous builds

Every commit merged to `main` is published as its own GitHub Release, tagged
`build-<sha7>` (for example `build-ca75964`). Releases are append-only: a tag is
created once and assets are added to it, never deleted or replaced.

## Why releases are not gated on all platforms

The build matrix covers three platforms, and the macOS leg is the least
reliable one. The hosted macOS pool reports capacity pressure, and when it
cannot schedule the job it is cancelled with:

```text
The job was not acquired by Runner of type hosted even after multiple attempts
```

That failure has nothing to do with the commit, so gating publishing on all
three legs meant one busy pool withheld the Windows and Linux builds too. The
publish job therefore ships whatever succeeded:

- it runs even when a build leg failed (`always()`),
- it skips only a manual cancellation (`!cancelled()`),
- it never creates a release with no assets,
- a release whose title lists fewer platforms than expected is a signal, not a
  bug.

Verify downloads against `sha256sums.txt`, which covers every asset in the
release.

## Publishing a platform that failed

Both routes publish into the same `build-<sha7>` release; neither rewrites an
asset that is already there.

### Preferred: re-run only that job

On the original workflow run, use "Re-run failed jobs" (or the re-run button on
the single job's page). GitHub re-runs the failed job and the jobs that depend
on it, which means `publish` runs again, sees the other platforms' artifacts
from the earlier attempt, and adds only the newly built one.

GitHub allows this for **30 days** after the first run, and a run can be re-run
at most 50 times. Past that window, or if the run's artifacts have expired, use
the dispatch route.

### Fallback: dispatch the workflow

Run the `Build` workflow manually (`workflow_dispatch`) with the `sha` input set
to the commit. This rebuilds all three platforms for that commit and publishes
the ones that succeed into the same release.

The commit must already be on `main`; the publish job refuses anything else, so
a dispatch from a feature branch cannot publish an unreviewed build. Leaving
`sha` empty builds whatever ref was selected, which is only useful for a branch
you intend to publish, and the same `main` check still applies.

The two routes differ in cost, not in result: the re-run reuses the artifacts
the earlier attempt already produced, while the dispatch rebuilds everything
for that commit.

## Which release is "Latest"

Only the current head of `main` may claim the `Latest` badge, and it does so
only after its own build publishes. A backfill of an older commit never takes
the badge, so `/releases/latest` always points at the newest commit on `main`
rather than at whichever build happened to finish last.

If the newest release is missing your platform, look one or two entries further
down the release list for the most recent build that includes it, or backfill
it as described above.

## Permissions and immutability

Publishing needs the following permissions, which the `publish` job grants
itself:

| Permission | Used for |
| --- | --- |
| `contents: write` | creating the release and uploading assets |
| `actions: read` | listing this run's artifacts and job conclusions |

The workflow never deletes a release or a tag. If a bad build is published, fix
it forward with a new commit; do not edit the published assets, because someone
may already have downloaded and hashed them.

This is why GitHub's repository-level *Immutable Releases* setting is left off:
it makes tags and assets permanently unmodifiable, which would also block
adding a platform to an existing release and refreshing `sha256sums.txt`.
Immutability here comes from the workflow's own rules (one tag per commit,
assets added but never replaced) rather than from the platform enforcing it.

## Migrating from the `continuous` release

Earlier builds published to a single `continuous` tag that was deleted and
recreated on every push. That tag is no longer updated; delete it once the new
series exists:

```sh
gh release delete continuous --repo GT-610/csgo-gc --cleanup-tag --yes
```

Releases are named by commit, so a report that says `build-ca75964` identifies
the exact tree even after the branch has moved on.
