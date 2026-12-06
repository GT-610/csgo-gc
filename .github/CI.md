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
- it still requires the coordinator tests to pass; they are fast and
  deterministic, so a failure there is a real defect, and they run against the
  commit being published rather than the dispatched ref's tip,
- it skips only a manual cancellation (`!cancelled()`),
- it never creates a release with no assets: the release is created as a draft
  and only made public once every asset is attached, so a failed upload leaves
  an invisible draft that a re-run finishes,
- a release whose title lists fewer platforms than expected is a signal, not a
  bug.

The invisible-draft guarantee applies to the **first** publication of a
release. A backfill into a release that is already public reuses it, so the
release stays visible while the upload runs: a failed upload leaves it public
and unchanged, and a successful zip upload followed by a failed checksum upload
leaves the checksum file describing the previous asset set until a re-run
rewrites it. Both recover by re-running, which uploads only what is missing.

Two cases need a person rather than a re-run:

- If the commit's workflow files differ from `main` and the `build-<sha7>` tag
  does not exist yet, `GITHUB_TOKEN` cannot create it. Publishing a draft is
  also an update to the release, and that endpoint carries the same `workflows`
  requirement applied to the draft's resolved target — so a stranded draft on
  such a commit needs a privileged credential too, even after the tag exists.
  With the tag present, an ordinary asset upload needs nothing special. See
  [Publishing a platform that failed](#publishing-a-platform-that-failed).
- An asset is kept only when GitHub reports it as `uploaded` and non-empty. A
  file that never finished uploading is deleted and uploaded again, so the
  checksum never describes a half-written upload. This says nothing about the
  archive's contents: a build that produces a corrupt zip still uploads
  completely, and the checksum then matches that corrupt file. If the
  incomplete asset belongs to a platform this run did not rebuild, there is
  nothing to replace it with, so the step stops and asks for that leg to be
  re-run. A rebuild is *not* treated as evidence that the published file is
  wrong: a dispatch legitimately produces different bytes, and replacing a
  published asset would invalidate the hash someone already downloaded.

Deleting a broken asset before re-uploading it has a visible consequence on a
release that is already public: if the replacement upload then fails, the
release is public without that asset until a re-run. The same window applies to
`sha256sums.txt`, which `--clobber` replaces by deleting the old file first, so
a failed checksum upload leaves no checksum file rather than a stale one. Both
recover by re-running, which uploads whatever is missing and rewrites the
checksum file from the release's actual contents.

Verify downloads against `sha256sums.txt`, which covers every asset in the
release. It is generated after the uploads, from the assets the release
actually holds, so a zip added by a backfill is covered and a hash is never
recorded for a zip that is not published. An asset whose hash could not be
determined is listed as `UNKNOWN` instead of being left out.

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

One case needs care: creating a tag whose commit changes `.github/workflows`
relative to the default branch requires the `workflows` permission, and
`GITHUB_TOKEN` can never hold it. Note that this applies to *creating* the ref,
not to attaching assets to a tag that already exists.

This matters more than it first appears. Any commit that merged a change to
`.github/workflows` can no longer have its tag created by CI, and since the
workflow changes again whenever this job changes, that covers every commit
before the most recent workflow change. The publish job checks for this before
attempting the create and fails with the reason rather than an opaque 403.

It can also hit an ordinary push: if `main` advances with a workflow change while
an earlier commit's run is still building, that run's publish finds its own
workflows differing from `main` by the time it runs. The runs are deliberately
not cancelled (see [Concurrency](#concurrency)), so this is the price of keeping
every push's release. The tag route below recovers it.

A re-run does **not** get around it: GitHub re-runs a job with the commit and the
workflow file the run was created with, so the same guard fails again. What to do
for such a commit:

1. **Create the tag once, by hand**, with a credential that can write to
   `.github/workflows`:

   ```sh
   git tag build-<sha7> <full sha> && git push origin build-<sha7>
   ```

   Then re-run the publish job. Only *creating* a ref is restricted; with the tag
   already present the job creates no ref, so it creates the release and uploads
   the assets as usual. This is the only route that needs a privileged
   credential, and it is needed once per such commit.

   A stranded draft is different, and a hand-made tag does **not** rescue it.
   Publishing a draft is an update to the release, and the update endpoint
   carries the same `workflows` requirement as creating one, applied to the
   draft's resolved target. So a draft left behind on such a commit has to be
   published with a credential that holds that permission.

   Publishing a draft attaches nothing and regenerates nothing, so the checks
   have to be done by hand first. List the assets and check each ZIP's `size`
   and `state`:

   ```sh
   gh release view build-<sha7> --repo GT-610/csgo-gc --json isDraft,assets
   ```

   Every ZIP that is *present* must be `uploaded` and non-zero; replace
   anything else rather than publishing around it, because a zero-byte ZIP
   satisfies "the asset exists" but is unusable. A platform that never built is
   a different matter: a release is allowed to ship only the platforms that
   succeeded, so a missing ZIP does not block publication, only a broken one
   does.

   ```sh
   gh release delete-asset build-<sha7> <broken.zip> --repo GT-610/csgo-gc --yes
   gh release upload build-<sha7> <path/to/that.zip> --repo GT-610/csgo-gc
   ```

   Then regenerate the checksum file from what the release actually holds, and
   only then publish. Download into a fresh directory, or an unrelated ZIP left
   there would be hashed and listed without being in the release:

   ```sh
   set -e
   rel="$(mktemp -d)"
   gh release download build-<sha7> --repo GT-610/csgo-gc --dir "$rel"
   (cd "$rel" && sha256sum *.zip) > "$rel/sha256sums.txt"
   gh release upload build-<sha7> "$rel/sha256sums.txt" --repo GT-610/csgo-gc --clobber
   gh release edit build-<sha7> --repo GT-610/csgo-gc --draft=false --latest=false
   ```

   `set -e` matters: without it a failed download or `sha256sum` would carry on
   and upload an empty or partial checksum file, then publish the draft.

   Skipping the checksum step would publish new ZIPs with no coverage in
   `sha256sums.txt`, or with none at all. `--latest=false` matters for the same
   reason the workflow passes it: publishing applies `make_latest` by default,
   so an older draft would otherwise take the Latest badge.

   Re-running the publish job is preferable when it is available *and the
   guard permits it*: it does all of the above from the release's real
   contents, including the checksum file. The guard refuses when this commit's
   workflow files differ from `main`, which is exactly the case this section is
   about — so for such a commit the manual procedure above is the only route,
   not a fallback.

   Once the draft is published the tag exists, and later re-runs of that commit
   are ordinary asset additions.

2. **Or publish from a commit whose workflow files match `main`.** This is the
   normal case: a push to `main` tags its own head, and the head's workflows
   always match by definition.

A tag is only reused when it points at the commit being published. `build-<sha7>`
is short enough that a hand-made tag or a second commit sharing the prefix could
already own the name; in that case the publish job stops rather than attaching
this build's assets to the other commit's release. Delete or rename the
conflicting tag and re-run the job.

The two automated routes differ in cost, not in result: the re-run reuses the
artifacts the earlier attempt already produced, while the dispatch rebuilds
everything for that commit.

## Concurrency

Two separate groups, for two different reasons:

| Where | Group | Effect |
| --- | --- | --- |
| workflow | `build-<ref>` for pull requests, `build-<run_id>` for main | PR runs cancel their superseded selves; main pushes never replace each other |
| `publish` | `publish-<commit>` | two runs publishing the same release serialise |

The workflow-level group keys `main` by run id rather than by ref on purpose.
With a shared group and `cancel-in-progress: false`, only one *pending* run is
retained, so when A is running and B is pending, a third push C replaces B and
that commit never publishes.

A shared group with `queue: max` would retain up to 100 pending runs and would
fix that, but it cannot be combined with `cancel-in-progress: true`, which the
pull-request runs need: a superseded PR build should be cancelled, not queued.
Keying by run id needs neither, and it has no queue limit to overflow.

The publish group is keyed by commit because that is what selects the release:
a re-run and a dispatch of the same commit must not read and rewrite
`sha256sums.txt` at the same time.

## Which release is "Latest"

Only the current head of `main` may claim the `Latest` badge, and it does so
only after its own build publishes. Creation passes `--latest=false`, because a
newly created release would otherwise claim the badge on its own and the guarded
promotion could not undo it; a backfill of an older commit therefore never takes
it, so `/releases/latest` always points at the newest commit on `main`.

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
