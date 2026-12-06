"""Structural checks for .github/workflows/build.yml.

Parses the workflow, asserts the properties the release design depends on, and
extracts every `run:` script into ci-tests/scripts/ so the shell can be checked
independently of GitHub. `test_publish.sh` runs those same extracted scripts
against a stub `gh`, which is why this file also does the extraction.

Usage:  python validate_workflow.py
"""

import re
import sys
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parent.parent
WORKFLOW = ROOT / ".github" / "workflows" / "build.yml"

failures = []


def check(condition, message):
    if condition:
        print(f"  ok    {message}")
    else:
        print(f"  FAIL  {message}")
        failures.append(message)


doc = yaml.safe_load(WORKFLOW.read_text(encoding="utf-8"))

# The `on:` key is parsed as the boolean True by YAML 1.1 loaders, so accept
# either spelling rather than depending on the loader's version.
triggers = doc.get("on", doc.get(True))
jobs = doc["jobs"]
build = jobs["build"]
publish = jobs["publish"]

print("triggers")
check(set(triggers) >= {"push", "pull_request", "workflow_dispatch"},
      "push, pull_request and workflow_dispatch are all declared")
check("sha" in triggers["workflow_dispatch"]["inputs"],
      "workflow_dispatch accepts a sha input for backfilling")

print("concurrency")
conc = doc["concurrency"]
# A shared group would let a third push replace the pending second one, because
# GitHub keeps only one pending run per group. Giving each push its own group
# is what actually stops a merged commit from losing its release.
check("github.run_id" in conc["group"],
      "each main push gets its own group, so no pending run is replaced")
check("github.ref" in conc["group"],
      "pull request runs still group by ref")
check("github.event_name == 'pull_request'" in str(conc["cancel-in-progress"]),
      "only pull requests cancel in progress, so a main push never drops a release")
pub_conc = publish.get("concurrency") or {}
check("publish-" in str(pub_conc.get("group", "")),
      "publish is serialised separately")
check("inputs.sha" in str(pub_conc.get("group", ""))
      or "github.sha" in str(pub_conc.get("group", "")),
      "publish groups by the published commit, so runs for one release serialise")
check(pub_conc.get("cancel-in-progress") is False,
      "a publish run is never cancelled by a later one")

print("build matrix")
check(build["strategy"]["fail-fast"] is False,
      "fail-fast is false, so one platform cannot cancel the others")
check("matrix.timeout" in str(build["timeout-minutes"]),
      "build jobs have a bounded timeout instead of the 360 minute default")
matrix = build["strategy"]["matrix"]
rows = {row["os"]: row for row in matrix["include"]}
check(set(rows) == set(matrix["os"]),
      "every matrix os has an include row")
check(all("timeout" in rows[os] for os in matrix["os"]),
      "every include row sets a timeout")
check(rows["ubuntu-24.04"]["platform"] == "ubuntu-22.04",
      "linux platform keeps its glibc-stable artifact name")
check(rows["ubuntu-24.04"]["container_digest"] in rows["ubuntu-24.04"]["container_image"],
      "the linux container image is still digest-pinned")

print("build steps")
checkout = next(s for s in build["steps"] if s.get("uses") == "actions/checkout@v4")
check("inputs.sha" in checkout["with"]["ref"],
      "checkout honours the backfill sha")
# The coordinator tests gate publishing, so they have to run against the commit
# that gets published. On workflow_dispatch github.sha is the dispatched ref's
# tip, not the `sha` input, so an unpinned checkout would test a different tree.
coord = jobs["gcmm-coordinator-tests"]
coord_checkout = next(s for s in coord["steps"]
                      if s.get("uses") == "actions/checkout@v4")
check("inputs.sha" in coord_checkout["with"]["ref"],
      "the coordinator tests run against the commit being published")
upload = next(s for s in build["steps"] if s.get("uses") == "actions/upload-artifact@v4")
check(upload["with"]["overwrite"] is True,
      "artifact upload overwrites, so a re-run replaces its own stale zip")
check(upload["with"]["if-no-files-found"] == "error",
      "a leg that produced no zip fails instead of shipping nothing")

print("publish gate")
gate = str(publish["if"])
check("always()" in gate,
      "publish runs even when a build leg failed")
check("cancelled()" in gate,
      "publish does not run on a cancelled run")
check("pull_request" in gate,
      "publish never runs for pull requests")
check(publish["needs"] == ["build", "gcmm-coordinator-tests"],
      "publish still depends on the coordinator tests for ordering")
check(publish["permissions"].get("contents") == "write",
      "publish may write releases")
check(publish["permissions"].get("actions") == "read",
      "publish may list this run's artifacts and jobs")
check("timeout-minutes" in publish, "publish has a timeout")

scripts = []
for job_name, job in jobs.items():
    for step in job.get("steps", []):
        if "run" not in step:
            continue
        # GitHub's default shell is bash on Linux and macOS and pwsh on
        # Windows; steps that override it say so explicitly.
        shell = step.get("shell", "bash")
        scripts.append((job_name, step.get("name", "<unnamed>"), shell, step["run"]))

publish_scripts = "\n".join(s for job, _, _, s in scripts if job == "publish")

# Comments in the workflow explain *why* a flag is not used ("never
# --clobber"), so the negative assertions below must look at executable lines
# only. Trailing comments are stripped too, except inside quotes, which is good
# enough here because none of the asserted patterns appear in a string.
def executable(text):
    lines = []
    for line in text.splitlines():
        stripped = line.lstrip()
        if stripped.startswith("#"):
            continue
        lines.append(line)
    return "\n".join(lines)


publish_code = executable(publish_scripts)

print("publish behaviour")
check('tag="build-$SHORT"' in publish_code,
      "the tag is derived from the commit sha")
check("--target \"$SHA\"" in publish_code,
      "the tag is created at the built commit")
# A build artifact must never be replaced: it is what someone downloaded and
# hashed. The checksum file is derived metadata about the whole release and is
# the single deliberate exception, so assert on which paths carry the flag.
clobber_lines = [
    line for line in publish_code.splitlines()
    if "--clobber" in line and not line.lstrip().startswith("#")
]
check(all("sha256sums.txt" in line for line in clobber_lines),
      "only the checksum file may be replaced, never a build artifact")
check(any("sha256sums.txt" in line for line in clobber_lines),
      "the checksum file is refreshed so it covers backfilled assets")
check("gh release delete " not in publish_code,
      "no release is ever deleted")
# Deleting an individual asset is allowed for exactly one reason: an upload that
# failed can leave an empty asset under a name the step would otherwise skip,
# and publishing a checksum for it would confirm a broken download.
delete_asset = [line for line in publish_code.splitlines()
                if "delete-asset" in line and not line.lstrip().startswith("#")]
check(all('"$asset"' in line for line in delete_asset) and delete_asset,
      "each incomplete asset is deleted in its own call")
# `gh release delete-asset` takes exactly one asset name, so a single call with
# the whole array would fail before deleting anything when several are broken.
check('"${replace[@]}"' not in publish_code.split("delete-asset")[1].split("\n")[0]
      if "delete-asset" in publish_code else True,
      "the delete call is not handed the whole array")
check('got_state" = "uploaded"' in publish_code,
      "a retained asset is kept only when GitHub reports it as uploaded")
# The completeness check must not compare sizes with the local file: a rebuild
# legitimately differs from what is published, so a size check would replace a
# published asset and break its recorded hash.
check('got_size" = "$want"' not in publish_code,
      "a published asset is never replaced just because a rebuild differs")
check('row="' in publish_code,
      "existing assets are matched by exact name")
check("git/ref/heads/main" in publish_code,
      "latest is only claimed when the commit is the head of main")
check("--latest" in publish_code,
      "latest is set explicitly")
check("gh run download" in publish_code,
      "artifacts are fetched with the CLI rather than download-artifact")
check("sha256sums.txt" in publish_code,
      "a checksum file is published")
check("if [ \"$SHA\" = \"$head\" ]" in publish_code,
      "a backfill of an older commit does not steal the latest badge")
check("compare/main..." in publish_code,
      "a dispatch is refused unless the commit is on main")
# The compare status is relative to main, so an ancestor of main reports
# "behind". Accepting only ahead/identical would reject every legitimate
# backfill, which is the bug this assertion exists to catch.
check("behind|identical)" in publish_code,
      "an ancestor of main (status behind) is accepted as merged")
check("is not on main" in publish_code,
      "an unmerged commit is rejected")
# Each publication is a new tag, so the notes are produced in one
# `release create` rather than by editing a release afterwards. gh renders
# --notes above the generated notes, which is the sponsor-then-changelog
# layout, so both flags belong on that single call.
check("--generate-notes" in publish_code,
      "release notes are generated from the commits in this build")
check("--notes " in publish_code or '--notes"' in publish_code,
      "a sponsor block is prepended to the generated notes")
check("notes.md" not in publish_code,
      "the body is not assembled by hand")
check("releases/generate-notes" not in publish_code,
      "the notes API is not called separately")
check("sponsor.txt" in publish_code,
      "the sponsor text is read from the repository, not inlined")
check((ROOT / ".github" / "sponsor.txt").is_file(),
      "the sponsor text file exists")
# A new release defaults to Latest, so an older backfill would take the badge
# just by being created and the guarded promotion could not undo it.
check("--latest=false" in publish_code,
      "creation explicitly declines the Latest badge")
# A release must not be visible before its assets are attached, so it is created
# as a draft and published afterwards. The draft also has to be discoverable by
# a re-run, which `gh release view` is (it falls back to GraphQL for drafts).
check("--draft" in publish_code,
      "the release is created as a draft")
check("--draft=false" in publish_code,
      "the draft is published once its assets are attached")
# Compare positions in the executable text only. Comments mention both flags,
# and `publish_code` keeps comments, so an index() on it can land on a comment
# and compare the wrong things.
code_only = "\n".join(line for line in publish_code.splitlines()
                      if not line.lstrip().startswith("#"))
# Take the real publish call, not the example inside an error message: the
# failure text also contains `gh release edit ... --draft=false`.
publish_edit = next(line for line in code_only.splitlines()
                    if line.strip().startswith("gh release edit")
                    and "--draft=false" in line)
checksum_upload = next(line for line in code_only.splitlines()
                       if "sha256sums.txt" in line and "--clobber" in line)
check(code_only.index(checksum_upload) < code_only.index(publish_edit),
      "the release is published only after every asset, including the checksum")
# The checksum file must describe the release's real contents, which is only
# knowable after the uploads; hashing only this attempt's files left a
# previously published zip either unlisted or listed with a stale hash.
check(code_only.index("gh release upload")
      < code_only.index(checksum_upload),
      "checksums are computed after the build assets are uploaded")
check("UNKNOWN" in publish_code,
      "an asset with no known hash is marked rather than silently omitted")
# The gate is a job-level `if:`, not part of a run script.
check("needs.gcmm-coordinator-tests.result == 'success'" in gate,
      "a failing coordinator test still blocks publishing")
check("compare/$SHA...main" in publish_code,
      "a commit whose workflows differ from main is rejected before the 403")
# The guard must only apply when the ref still has to be created: adding assets
# to a tag that already exists creates no ref and so needs no `workflows`
# permission, which is the documented route for republishing an older commit.
check("commits/$tag" in publish_code,
      "the tag is resolved to a commit before the workflow-diff guard")
check(publish_code.index("commits/$tag") < publish_code.index("compare/$SHA...main"),
      "the workflow-diff guard is only reached when the tag has to be created")
# Existence is not enough: build-<sha7> is short enough that another commit
# could already own the name, and the assets would then be published under the
# wrong commit.
check('tag_sha" != "$SHA"' in publish_code,
      "an existing tag pointing at another commit is refused")
# A previously recorded UNKNOWN must be resolved again rather than preserved:
# otherwise the gap can never be filled in. The published file is the only thing
# a downloader can verify against, so it is what gets hashed.
check("retained/$name" in publish_code,
      "an unrecorded hash is taken from the published asset, not from a rebuild")
check('UNKNOWN*|"") prior_line=""' in publish_code,
      "a recorded UNKNOWN does not count as a known hash")
# A failed lookup must not be read as an absent tag: that would skip the target
# comparison, and target_commitish is ignored when the tag already exists, so a
# mismatching tag would receive this build's assets.
check("Could not determine whether" in publish_code,
      "only a confirmed not-found answer counts as an absent tag")
check("No commit found for SHA" in publish_code,
      "the absent case matches the API's real 422 message")
# A 404 from the *commits* endpoint means the repository is missing or not
# visible, not that the tag is absent, so it must not be accepted as absence
# there. The release lookup is different: `gh release view` on a release that
# does not exist legitimately reports 404, and that is the "no release yet"
# case. Assert on the tag lookup's own case arm.
tag_lookup = publish_code[publish_code.index('gh api "repos/$REPO/commits/$tag"'):
                          publish_code.index("if [ \"$tag_exists\" = yes ]")]
check("HTTP 404" not in tag_lookup,
      "an HTTP 404 is not accepted as proof that the tag is absent")
check("No commit found for SHA" in tag_lookup,
      "the tag lookup accepts only the API's real 422 absence message")
# `gh api --paginate --jq` prints one count per page, so the pages must be
# summed. `--slurp` is not an alternative: gh rejects it together with `--jq`.
check("awk" in publish_code and "wf_pages" in publish_code,
      "the per-page workflow counts are summed before being compared")
check("--slurp" not in publish_code,
      "no --slurp, which gh rejects in combination with --jq")
# Both asset listings must be checked commands. `mapfile -t x < <(gh ...)` runs
# gh in a subshell, so `set -e` never sees the failure and an empty array is
# indistinguishable from an empty release.
check(publish_code.count("gh release view") >= 5,
      "every asset listing is present")
check("if ! existing_names=" in publish_code and "if ! published_names=" in publish_code,
      "each asset listing is a checked command, not a process substitution")
check("jq -r" not in publish_code,
      "gh applies the jq filter itself, so no separate jq is required")
check("reports no zip assets" in publish_code,
      "an empty asset list stops the step instead of writing an empty file")

print("run scripts")
out = ROOT / "ci-tests" / "scripts"
out.mkdir(parents=True, exist_ok=True)
for old in out.glob("*.sh"):
    old.unlink()
for old in out.glob("*.ps1"):
    old.unlink()
counts = {"ps1": 0, "sh": 0}
for index, (job_name, step_name, shell, script) in enumerate(scripts):
    suffix = "ps1" if shell.startswith("pwsh") or shell.startswith("powershell") else "sh"
    counts[suffix] += 1
    path = out / f"{index:02d}-{job_name}-{re.sub(r'[^a-z0-9]+', '-', step_name.lower())}.{suffix}"
    path.write_text(script, encoding="utf-8", newline="\n")
print(f"  wrote {counts['sh']} bash script(s) and {counts['ps1']} pwsh script(s) "
      f"to {out.relative_to(ROOT)}")

print()
if failures:
    print(f"{len(failures)} check(s) failed")
    sys.exit(1)
print("all checks passed")
