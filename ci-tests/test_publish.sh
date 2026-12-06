#!/usr/bin/env bash
# Executes the publish job's steps against a stub `gh`.
#
# The point is to exercise the real scripts extracted from build.yml
# (ci-tests/scripts/1[234]-publish-*.sh) rather than a paraphrase of them, so
# that the create-once/add-only/latest rules, the checksum merge and the
# metadata rewrite after a backfill are tested as they will actually run.
#
# The stub keeps release state on disk and answers the handful of gh calls the
# steps make. It cannot evaluate jq, so canned outputs are selected by which jq
# expression the caller asked for.
#
# Usage:  bash test_publish.sh
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SCRIPTS="$HERE/scripts"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# The scripts under test are extracted from build.yml by the structural
# validator, so the scenarios always run the workflow's current text rather
# than a stale copy. Regenerate them every time; the validator is also the
# structural check, so a failure there aborts before the scenarios run.
#
# The interpreter that runs the validator needs PyYAML. Several Pythons are
# usually present on Windows (MSYS2 has its own under /usr/bin), and most of
# them lack it, so pick the first one that can actually import yaml instead of
# assuming `python` is the right one.
pick_python() {
  local candidate
  for candidate in "${PYTHON:-}" python3 python; do
    [ -n "$candidate" ] || continue
    if "$candidate" -c 'import yaml' >/dev/null 2>&1; then
      printf '%s' "$candidate"
      return 0
    fi
  done
  return 1
}

if ! PY="$(pick_python)"; then
  echo "no Python with PyYAML found; install it (pip install pyyaml) or set" >&2
  echo "PYTHON to an interpreter that has it" >&2
  exit 1
fi
"$PY" "$HERE/validate_workflow.py" || {
  echo "structural validation failed; see the output above" >&2
  exit 1
}

failures=0
pass() { printf '  ok    %s\n' "$1"; }
fail() { printf '  FAIL  %s\n' "$1"; failures=$((failures + 1)); }
eq() { if [ "$2" = "$3" ]; then pass "$1"; else fail "$1 (want [$3], got [$2])"; fi; }
file_yes() { if [ -f "$2" ]; then pass "$1"; else fail "$1 (missing $2)"; fi; }
file_no() { if [ -f "$2" ]; then fail "$1 (unexpected $2)"; else pass "$1"; fi; }

# --------------------------------------------------------------- stub gh ----
mkdir -p "$WORK/bin"
cat > "$WORK/bin/gh" <<'STUB'
#!/usr/bin/env bash
set -uo pipefail
export STUB_LOG_STATE="${STUB_STATE}"
printf '%s\n' "$*" >> "${STUB_STATE}/calls"

jq_arg() {
  local prev="" a
  for a in "$@"; do
    if [ "$prev" = "--jq" ]; then printf '%s' "$a"; return; fi
    prev="$a"
  done
}

case "$*" in
  api*git/ref/heads/main*)
    printf '%s\n' "${STUB_HEAD}"
    ;;
  api*commits/build-*)
    # Resolve the tag name to the commit it points at. This is what the publish
    # step compares against, so the stub must answer for annotated tags too:
    # a ref lookup alone would hand back a tag object instead of a commit.
    api_args="$*"
    tag="${api_args##*/commits/}"
    tag="${tag%% *}"
    if [ -f "${STUB_STATE}/tags/${tag}" ]; then
      # A hand-made tag records its own target, which may be an older commit
      # than main's head. Returning STUB_HEAD here would make the publisher
      # reject a matching manual tag for a backfill.
      cat "${STUB_STATE}/tags/${tag}"
    elif [ -d "${STUB_STATE}/releases/${tag}" ] \
         && [ "$(cat "${STUB_STATE}/releases/${tag}/state" 2>/dev/null)" != "draft" ]; then
      # GitHub creates the tag when a release is *published*, not when a draft is
      # created, so a draft must answer as an absent ref. Treating the draft's
      # directory as an existing tag would skip the case where a stranded draft
      # has to be finished without a tag.
      if [ -n "${STUB_TAG_SHA:-}" ]; then
        printf '%s\n' "$STUB_TAG_SHA"
      elif [ -f "${STUB_STATE}/releases/${tag}/tag-sha" ]; then
        cat "${STUB_STATE}/releases/${tag}/tag-sha"
      else
        printf '%s\n' "$STUB_HEAD"
      fi
    elif [ -n "${STUB_TAG_ERROR:-}" ]; then
      # A lookup that fails for a reason other than "no such name": the step
      # must stop rather than treat this as an absent tag.
      echo "$STUB_TAG_ERROR" >&2
      exit 1
    elif [ -n "${STUB_TAG_EMPTY:-}" ]; then
      # A zero exit with no usable answer. Treating that as an absent tag would
      # skip the target comparison, so the step must stop.
      exit 0
    else
      # Confirmed absent. The real API answers an absent ref with HTTP 422 and
      # this message, which is the only thing the step accepts as absence.
      echo "gh: No commit found for SHA: $tag (HTTP 422)" >&2
      exit 1
    fi
    ;;
  api*compare/main...*)
    printf '%s\n' "${STUB_COMPARE:-behind}"
    ;;
  api*compare/*...main*)
    # Length of the changed-workflow list the publish step checks before it
    # tries to create a tag. `gh api --paginate --jq` prints one count per
    # page, so a multi-page response yields several lines; STUB_WF_PAGES
    # models that, and the step must sum them rather than compare the whole
    # blob against "0".
    if [ -n "${STUB_WF_PAGES:-}" ]; then
      printf '%s\n' "$STUB_WF_PAGES"
    else
      printf '%s\n' "${STUB_WF_CHANGED:-0}"
    fi
    ;;
  api*actions/runs/*/artifacts*)
    printf '%s\n' "${STUB_ARTIFACTS}"
    ;;
  api*actions/runs/*/jobs*)
    expr="$(jq_arg "$@")"
    case "$expr" in
      *startswith*) printf '%s\n' "${STUB_JOBS_BUILD}" ;;
      *)            printf '%s\n' "${STUB_JOBS_ALL}" ;;
    esac
    ;;
  run\ download*)
    dest="" prev=""
    for a in "$@"; do
      if [ "$prev" = "--dir" ]; then dest="$a"; fi
      prev="$a"
    done
    # Mirror Actions: one directory per artifact name, zips inside.
    for name in $STUB_DL_NAMES; do
      if [ -d "${STUB_PAYLOAD}/$name" ]; then
        mkdir -p "$dest/$name"
        cp "${STUB_PAYLOAD}/$name"/*.zip "$dest/$name/"
      fi
    done
    ;;
  "release view"*)
    tag="$3"
    if [ -d "${STUB_STATE}/releases/${tag}" ]; then
      if [[ "$*" == *"--json isDraft"* ]]; then
        # A draft has no git tag yet, so the publish step asks this before it
        # asks about the tag. The target comes with it: a draft is published
        # into the commit it was created at, so the step compares them.
        st="$(cat "${STUB_STATE}/releases/${tag}/state" 2>/dev/null)"
        tgt="$(cat "${STUB_STATE}/releases/${tag}/tag-sha" 2>/dev/null)"
        if [ "$st" = "draft" ]; then
          printf '{"isDraft":true,"targetCommitish":"%s"}\n' "${tgt:-$STUB_HEAD}"
        else
          printf '{"isDraft":false,"targetCommitish":"%s"}\n' "${tgt:-$STUB_HEAD}"
        fi
        exit 0
      fi
      if [[ "$*" == *"--json assets"* ]]; then
        # Fault injection: the listing itself fails, which is a different
        # situation from an empty asset list. The publish step must treat the
        # two differently, so both are modelled here. It is scoped to the
        # checksum-stage call (the one filtering on .zip) so the test reaches
        # the guard it is about instead of failing at an earlier listing.
        if [ -n "${STUB_VIEW_FAIL:-}" ] && [[ "$*" == *'endswith(".zip")'* ]]; then
          exit 1
        fi
        # Same fault, but for the earlier listing that answers "does this release
        # already have a checksum file?".
        if [ -n "${STUB_VIEW_FAIL_SUM:-}" ] && [[ "$*" == *'select(. == "sha256sums.txt")'* ]]; then
          exit 1
        fi
        # Honour the jq filter the caller passed: the real gh returns only what
        # the expression selects, so a stub that always lists everything would
        # hide a filter mistake (and does hide one here: sha256sums.txt is an
        # asset too, but not a build artifact).
        case "$*" in
          *'endswith(".zip")'*)
            if [ -n "${STUB_VIEW_EMPTY:-}" ]; then
              :
            else
              ls -1 "${STUB_STATE}/releases/${tag}/assets" 2>/dev/null | grep '\.zip$'
            fi
            ;;
          *'select(. == "sha256sums.txt")'*)
            # `| length` of the filtered list.
            if [ -f "${STUB_STATE}/releases/${tag}/assets/sha256sums.txt" ]; then
              echo 1
            else
              echo 0
            fi
            ;;
          *'.state'*|*'\(.size)'*)
            # The completeness check needs name, size and state per asset.
            # Sizes are the real on-disk sizes so a truncated asset shows up as
            # a mismatch, which is what the step must catch.
            d="${STUB_STATE}/releases/${tag}/assets"
            if [ -d "$d" ]; then
              for a in "$d"/*; do
                [ -f "$a" ] || continue
                printf '%s %s %s\n' "$(basename "$a")" "$(wc -c < "$a" | tr -d ' ')" uploaded
              done
            fi
            ;;
          *)
            ls -1 "${STUB_STATE}/releases/${tag}/assets" 2>/dev/null
            ;;
        esac
      else
        echo "found"
      fi
      exit 0
    fi
    # Fault injection: the metadata lookup fails for a reason other than "no
    # such release". That answer decides whether the release gets published at
    # all, so the step must stop rather than silently leave a draft invisible.
    if [ -n "${STUB_VIEW_ERROR:-}" ]; then
      echo "$STUB_VIEW_ERROR" >&2
      exit 1
    fi
    echo "release not found" >&2
    exit 1
    ;;
  "release download"*)
    # $1$2 are "release" "download", so the tag is $3, as with release view.
    tag="$3"
    dest="" pattern="" prev=""
    for a in "$@"; do
      case "$prev" in
        --dir) dest="$a" ;;
        --pattern) pattern="$a" ;;
      esac
      prev="$a"
    done
    : "${dest:?stub gh: release download needs --dir}"
    # Fault injection: the asset is listed but the download fails, which is a
    # different situation from the file not existing at all.
    if [ -n "${STUB_DL_FAIL:-}" ]; then exit 1; fi
    if [ -n "${STUB_DL_FAIL_ZIP:-}" ] && [ "$pattern" != "sha256sums.txt" ]; then
      exit 1
    fi
    src="${STUB_STATE}/releases/${tag}/assets"
    if [ -f "${src}/${pattern}" ]; then
      mkdir -p "$dest"
      cp "${src}/${pattern}" "$dest/"
      exit 0
    fi
    exit 1
    ;;
  "release create"*)
    tag="$3"
    mkdir -p "${STUB_STATE}/releases/${tag}/assets"
    # Record the flags so tests can assert the notes are generated and the
    # sponsor text is prepended in the same call.
    printf '%s\n' "$*" > "${STUB_STATE}/releases/${tag}/create-call"
    # Mirror the API: a new release becomes Latest unless --latest=false is
    # given. Modelling this is the point of scenarios 5 and 9, because the
    # guarded promotion at the end cannot undo a badge claimed here.
    case "$*" in
      *--latest=false*) ;;
      *) printf '%s\n' "$tag" > "${STUB_STATE}/latest" ;;
    esac
    # A draft is not visible until it is published, so model that too: the
    # tests assert a release only becomes public once its assets are attached.
    case "$*" in
      *--draft*) printf 'draft\n' > "${STUB_STATE}/releases/${tag}/state" ;;
      *)         printf 'published\n' > "${STUB_STATE}/releases/${tag}/state" ;;
    esac
    # A release records the commit its tag points at, which is `--target`, not
    # main's head: a backfill of an older commit must resolve to that commit on
    # the next attempt, or the tag-target check would reject it wrongly.
    target="$STUB_HEAD"
    prev=""
    for a in "$@"; do
      if [ "$prev" = "--target" ]; then target="$a"; fi
      prev="$a"
    done
    printf '%s\n' "$target" > "${STUB_STATE}/releases/${tag}/tag-sha"
    ;;
  "release upload"*)
    tag="$3"; shift 3
    # Fault injection: the upload fails, which must leave the release a draft.
    if [ -n "${STUB_UPLOAD_FAIL:-}" ]; then exit 1; fi
    mkdir -p "${STUB_STATE}/releases/${tag}/assets"
    prev=""
    for a in "$@"; do
      case "$prev" in
        --repo) prev="$a"; continue ;;
      esac
      case "$a" in
        --clobber|--repo) ;;
        *) [ -f "$a" ] && cp "$a" "${STUB_STATE}/releases/${tag}/assets/$(basename "$a")" ;;
      esac
      prev="$a"
    done
    ;;
  "release delete-asset"*)
    tag="$3"; shift 3
    for a in "$@"; do
      case "$a" in
        --repo|--yes) ;;
        *) rm -f "${STUB_STATE}/releases/${tag}/assets/$a" ;;
      esac
    done
    ;;
  "release edit"*)
    tag="$3"
    # Capture the notes body and title so tests can assert the metadata matches
    # the assets after a backfill.
    prev=""
    for a in "$@"; do
      case "$prev" in
        --notes-file) [ -f "$a" ] && cp "$a" "${STUB_STATE}/releases/${tag}/notes.md" ;;
        --title) printf '%s\n' "$a" > "${STUB_STATE}/releases/${tag}/title" ;;
      esac
      prev="$a"
    done
    # `--latest` marks it; `--latest=false` must NOT, and the two share a prefix,
    # so match the positive form explicitly.
    case "$*" in
      *"--latest=false"*) ;;
      *"--latest"*) printf '%s\n' "$tag" > "${STUB_STATE}/latest" ;;
    esac
    # `--draft=false` is the publish action for a draft created earlier.
    #
    # Publishing a draft is what makes it a release, and the API then applies its
    # default for `make_latest`, which is true. Modelling that is the point of
    # scenario 17e: without an explicit --latest=false an older backfill takes
    # the badge merely by being published, and the later head-only promotion
    # cannot undo it.
    case "$*" in
      *--draft=false*)
        mkdir -p "${STUB_STATE}/releases/${tag}"
        # Snapshot what is attached at the moment of publication. Checking only
        # the final state would accept an early `--draft=false`, because the
        # later uploads would still land; the transition is what matters.
        ls -1 "${STUB_STATE}/releases/${tag}/assets" 2>/dev/null \
          | sort > "${STUB_STATE}/releases/${tag}/published-with"
        printf 'published\n' > "${STUB_STATE}/releases/${tag}/state"
        case "$*" in
          *"--latest=false"*) ;;
          *) printf '%s\n' "$tag" > "${STUB_STATE}/latest" ;;
        esac
        ;;
    esac
    ;;
  *)
    echo "stub gh: unhandled: $*" >&2
    exit 1
    ;;
esac
STUB
chmod +x "$WORK/bin/gh"

# ---------------------------------------------------------- scaffolding ----
# Actions lays artifacts out as one directory per artifact, each holding the
# uploaded files. Mirror that so `find artifacts -name '*.zip'` behaves.
make_payload() {
  local dir="$1"; shift
  rm -rf "$dir"; mkdir -p "$dir"
  for platform in "$@"; do
    mkdir -p "$dir/artifact-$platform"
    printf 'payload %s\n' "$platform" > "$dir/artifact-$platform/csgo_gc-$platform.zip"
  done
}

# Substitute the GitHub expressions the runner would have rendered. Keeping the
# scripts byte-identical apart from these makes the test cover the real code.
render() {
  local file="$1" sha="$2" short="$3" requested="$4"
  sed -e "s|\${{ github.sha }}|$sha|g" \
      -e "s|\${{ github.run_id }}|${RUN_ID}|g" \
      -e "s|\${{ github.server_url }}|https://github.com|g" \
      -e "s|\${{ inputs.sha }}|$requested|g" \
      -e "s|\${{ secrets.GITHUB_TOKEN }}|dummy|g" \
      -e "s|\${{ github.repository }}|owner/repo|g" \
      -e "s|\${{ steps.target.outputs.sha }}|$sha|g" \
      -e "s|\${{ steps.target.outputs.short }}|$short|g" \
      "$file"
}

# Run the three publish steps in order the way the job does.
#   run_publish <built_sha> <head_sha> <payload_dir> <artifact_names> <jobs_build> [keep_state] [compare_status] [wf_changed]
# Pass keep_state=keep to reuse the release state from a previous call, which
# is how a re-run or backfill sees what an earlier attempt already published.
# compare_status is what the compare API reports for the built commit, and
# wf_changed is how many workflow files differ between it and main.
run_publish() {
  run_publish_env "$@"
}

# Same, but with an extra environment assignment applied for the run, for fault
# injection (e.g. STUB_DL_FAIL=1 to make the checksum download fail).
run_publish_env() {
  local built="$1" head="$2" payload="$3" names="$4" jobs_build="$5"
  local keep="${6:-fresh}" compare="${7:-behind}" wf="${8:-0}"

  rm -rf "$WORK/ws"
  mkdir -p "$WORK/ws"
  if [ "$keep" != "keep" ]; then
    rm -rf "$WORK/state"
  fi
  mkdir -p "$WORK/state"

  export STUB_STATE="$WORK/state"
  export STUB_HEAD="$head"
  export STUB_COMPARE="$compare"
  export STUB_WF_CHANGED="$wf"
  export STUB_ARTIFACTS="$names"
  export STUB_DL_NAMES="$names"
  export STUB_PAYLOAD="$payload"
  export STUB_JOBS_BUILD="$jobs_build"
  export STUB_JOBS_ALL="$jobs_build"
  export PATH="$WORK/bin:$PATH"
  export GITHUB_STEP_SUMMARY="$WORK/state/summary"
  export GITHUB_SERVER_URL="https://github.com"
  # The publish job checks out `.github` (sparse), so give the simulated
  # workspace the same file the workflow reads for the sponsor block.
  mkdir -p "$WORK/ws/.github"
  cp "$(dirname "$SCRIPTS")/../.github/sponsor.txt" "$WORK/ws/.github/sponsor.txt"
  export GITHUB_WORKSPACE="$WORK/ws"
  export GH_TOKEN=dummy REPO=owner/repo RUN_ID=42
  export GITHUB_OUTPUT="$WORK/state/output"
  export REQUESTED=""
  export GITHUB_SHA="$built"
  : > "$GITHUB_OUTPUT"

  local short="${built:0:7}"

  ( cd "$WORK/ws" && render "$SCRIPTS/12-publish-resolve-the-published-commit.sh" "$built" "$short" "" | bash ) || return 1
  short="$(sed -n 's/^short=//p' "$GITHUB_OUTPUT")"
  built="$(sed -n 's/^sha=//p' "$GITHUB_OUTPUT")"
  # Steps 13 and 14 read the resolved values from env, so set them the way the
  # job's env: block does rather than substituting them into the script text.
  export SHA="$built" SHORT="$short"
  ( cd "$WORK/ws" && render "$SCRIPTS/13-publish-download-artifacts-of-this-run.sh" "$built" "$short" "" | bash ) || return 1
  ( cd "$WORK/ws" && render "$SCRIPTS/14-publish-publish-release-for-this-commit.sh" "$built" "$short" "" | bash ) || return 1
}

SHA_A=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
SHA_B=bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
# The tag uses the 7-character abbreviation, matching the workflow.
TAG_A=build-aaaaaaa
TAG_B=build-bbbbbbb
ASSETS() { echo "$WORK/state/releases/$1/assets"; }

# --------------------------------------------------------------- scenario ---
echo "scenario 1: all three platforms build"
make_payload "$WORK/p1" ubuntu-22.04 macos-15 windows-latest
run_publish "$SHA_A" "$SHA_A" "$WORK/p1" "artifact-ubuntu-22.04 artifact-macos-15 artifact-windows-latest" \
  $'build (ubuntu-24.04, Release)\tsuccess\nbuild (macos-15, Release)\tsuccess\nbuild (windows-latest, Release)\tsuccess'
eq "publish exits 0" "$?" "0"
eq "three zips published" "$(ls -1 "$(ASSETS $TAG_A)"/*.zip 2>/dev/null | wc -l | tr -d ' ')" "3"
file_yes "checksum file published" "$(ASSETS $TAG_A)/sha256sums.txt"
eq "checksum lists three assets" "$(wc -l < "$(ASSETS $TAG_A)/sha256sums.txt" | tr -d ' ')" "3"
eq "head commit claims latest" "$(cat "$WORK/state/latest" 2>/dev/null)" "$TAG_A"
eq "no release deleted" "$(grep -c 'release delete' "$WORK/state/calls" || true)" "0"
eq "tag is commit-derived" "$(ls -1 "$WORK/state/releases")" "$TAG_A"
# The release body is one create call: generated notes plus the sponsor block.
create_call="$(cat "$WORK/state/releases/$TAG_A/create-call" 2>/dev/null)"
case "$create_call" in
  *--generate-notes*) pass "notes are generated on create" ;;
  *) fail "notes are generated on create" ;;
esac
case "$create_call" in
  *--notes*) pass "sponsor block is passed with the generated notes" ;;
  *) fail "sponsor block is passed with the generated notes" ;;
esac

echo
echo "scenario 2: macOS cancelled, Windows and Linux built"
make_payload "$WORK/p2" ubuntu-22.04 windows-latest
run_publish "$SHA_B" "$SHA_B" "$WORK/p2" "artifact-ubuntu-22.04 artifact-windows-latest" \
  $'build (ubuntu-24.04, Release)\tsuccess\nbuild (macos-15, Release)\tcancelled\nbuild (windows-latest, Release)\tsuccess'
eq "publish exits 0 despite a cancelled leg" "$?" "0"
eq "two zips published" "$(ls -1 "$(ASSETS $TAG_B)"/*.zip 2>/dev/null | wc -l | tr -d ' ')" "2"
file_no "no macOS asset" "$(ASSETS $TAG_B)/csgo_gc-macos-15.zip"
eq "the successful commit still claims latest" "$(cat "$WORK/state/latest" 2>/dev/null)" "$TAG_B"

echo
echo "scenario 3: backfill macOS into the same release"
# Re-run only the macOS leg of the same run. Actions keeps the artifacts of the
# attempts that were not re-run, so the listing still has all three, and the
# release already holds the two from the first pass (kept via keep).
make_payload "$WORK/p3" ubuntu-22.04 macos-15 windows-latest
run_publish "$SHA_B" "$SHA_B" "$WORK/p3" "artifact-ubuntu-22.04 artifact-macos-15 artifact-windows-latest" \
  $'build (ubuntu-24.04, Release)\tsuccess\nbuild (macos-15, Release)\tsuccess\nbuild (windows-latest, Release)\tsuccess' keep
eq "backfill exits 0" "$?" "0"
eq "still exactly one release" "$(ls -1 "$WORK/state/releases" | wc -l | tr -d ' ')" "1"
file_yes "macOS added to the existing release" "$(ASSETS $TAG_B)/csgo_gc-macos-15.zip"
# The checksum file must cover every published zip, and only those: an asset
# added by the backfill has to appear, and a hash must never be recorded for a
# zip that is not in the release.
sums="$(ASSETS $TAG_B)/sha256sums.txt"
eq "checksum covers the macOS asset added by the backfill" \
  "$(grep -c 'csgo_gc-macos-15\.zip$' "$sums")" "1"
eq "no UNKNOWN hash remains" "$(grep -c '^UNKNOWN' "$sums" || true)" "0"
# Compare the actual filename sets, keeping duplicates on both sides. Comparing
# counts alone would accept "ubuntu twice, windows missing" for three zips.
# `sort` without -u keeps duplicates, so a doubled entry still fails.
eq "the checksum file names exactly the published zips" \
  "$(ls -1 "$(ASSETS $TAG_B)"/*.zip | xargs -n1 basename | sort | tr '\n' ' ')" \
  "$(awk '{print $2}' "$sums" | grep '\.zip$' | sort | tr '\n' ' ')"
file_yes "existing ubuntu asset untouched" "$(ASSETS $TAG_B)/csgo_gc-ubuntu-22.04.zip"
# A re-run adds only the asset. The release text stays as it was written when
# the tag was created, so the notes are not regenerated on top of it.
file_no "notes not rewritten by a backfill" "$WORK/state/releases/$TAG_B/notes.md"

echo
echo "scenario 4: every leg failed"
rm -rf "$WORK/p4"; mkdir -p "$WORK/p4"
run_publish "$SHA_A" "$SHA_A" "$WORK/p4" "" \
  $'build (ubuntu-24.04, Release)\tfailure\nbuild (macos-15, Release)\tcancelled\nbuild (windows-latest, Release)\tfailure'
eq "publish exits 0 with nothing to do" "$?" "0"
eq "no release created" "$(ls -1 "$WORK/state/releases" 2>/dev/null | wc -l | tr -d ' ')" "0"

echo
echo "scenario 5: backfilling an older commit must not steal latest"
make_payload "$WORK/p5" macos-15
run_publish "$SHA_A" "$SHA_B" "$WORK/p5" "artifact-macos-15" \
  $'build (macos-15, Release)\tsuccess'
eq "backfill of an older commit exits 0" "$?" "0"
eq "release created for the older commit" "$(ls -1 "$WORK/state/releases")" "$TAG_A"
# Creating a release claims Latest by default, so the assertion is that the
# badge is still unset, not merely that no promotion happened.
file_no "older backfill did not take the Latest badge" "$WORK/state/latest"
case "$(cat "$WORK/state/releases/$TAG_A/create-call" 2>/dev/null)" in
  *--latest=false*) pass "creation declined Latest explicitly" ;;
  *) fail "creation declined Latest explicitly" ;;
esac

echo
echo "scenario 6: re-running a platform must not duplicate or overwrite"
# Same commit, same run: the release and all its assets already exist.
rm -rf "$WORK/state"; mkdir -p "$WORK/state"
make_payload "$WORK/p6" ubuntu-22.04 windows-latest
run_publish "$SHA_B" "$SHA_B" "$WORK/p6" "artifact-ubuntu-22.04 artifact-windows-latest" \
  $'build (ubuntu-24.04, Release)\tsuccess\nbuild (macos-15, Release)\tcancelled\nbuild (windows-latest, Release)\tsuccess'
r1=$?
# The first pass creates the release as a draft and publishes it once.
patches_after_first="$(grep -c 'release edit.*--draft=false' "$WORK/state/calls" || true)"
make_payload "$WORK/p6b" windows-latest
run_publish "$SHA_B" "$SHA_B" "$WORK/p6b" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep
eq "second pass exits 0" "$((r1 + $?))" "0"
eq "still one release" "$(ls -1 "$WORK/state/releases" | wc -l | tr -d ' ')" "1"
eq "still two assets plus checksums" "$(ls -1 "$(ASSETS $TAG_B)" | wc -l | tr -d ' ')" "3"
# The re-run must not send another publish PATCH: that endpoint applies the
# workflows permission to the release's target, so a no-op PATCH would turn a
# healthy re-run into a failure on a workflow-changing commit.
eq "the re-run sent no publish PATCH" \
  "$(grep -c 'release edit.*--draft=false' "$WORK/state/calls" || true)" \
  "$patches_after_first"
# The release holds ubuntu + windows at this point; re-running windows must not
# add or drop an entry, so the file still lists both zips.
eq "checksum file still lists two" "$(grep -c '\.zip$' "$(ASSETS $TAG_B)/sha256sums.txt")" "2"
eq "no UNKNOWN hash was introduced" \
  "$(grep -c '^UNKNOWN' "$(ASSETS $TAG_B)/sha256sums.txt" || true)" "0"

echo
echo "scenario 7: a commit that is not on main is refused"
make_payload "$WORK/p7" windows-latest
run_publish "$SHA_A" "$SHA_A" "$WORK/p7" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' fresh diverged
eq "unmerged commit exits non-zero" "$([ "$?" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
eq "no release created for an unmerged commit" \
  "$(ls -1 "$WORK/state/releases" 2>/dev/null | wc -l | tr -d ' ')" "0"

echo
echo "scenario 8: a merged ancestor of main is accepted"
make_payload "$WORK/p8" windows-latest
run_publish "$SHA_A" "$SHA_B" "$WORK/p8" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' fresh behind
eq "ancestor of main exits 0" "$?" "0"
eq "release created for the ancestor" "$(ls -1 "$WORK/state/releases")" "$TAG_A"

echo
echo "scenario 9: a commit whose workflows differ from main is refused"
# Creating a ref that changes .github/workflows needs the `workflows`
# permission, which GITHUB_TOKEN cannot hold, so this must fail early with a
# readable reason rather than as an opaque 403 mid-upload.
make_payload "$WORK/p9" windows-latest
run_publish "$SHA_A" "$SHA_B" "$WORK/p9" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' fresh behind 2
eq "workflow-changing commit exits non-zero" \
  "$([ "$?" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
eq "no release created for a workflow-changing commit" \
  "$(ls -1 "$WORK/state/releases" 2>/dev/null | wc -l | tr -d ' ')" "0"

echo
echo "scenario 10: a rebuilt platform must not overwrite the published hash"
# A dispatch rebuilds every platform, and its zip need not be byte-identical to
# the one already published. The published zip is retained, so the checksum
# entry has to keep describing that retained file, not the rebuild.
make_payload "$WORK/p10a" windows-latest
run_publish "$SHA_B" "$SHA_B" "$WORK/p10a" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' fresh identical
eq "first build publishes" "$?" "0"
original_hash="$(awk '{print $1}' "$(ASSETS $TAG_B)/sha256sums.txt" | head -n 1)"

make_payload "$WORK/p10b" windows-latest
# Same file name, different content, so a rebuild produces a different hash.
printf 'rebuilt-differently\n' >> "$WORK/p10b/artifact-windows-latest/csgo_gc-windows-latest.zip"
rebuilt_hash="$(sha256sum "$WORK/p10b/artifact-windows-latest/csgo_gc-windows-latest.zip" | cut -d' ' -f1)"
if [ "$original_hash" = "$rebuilt_hash" ]; then
  fail "the rebuilt zip differs from the published one (test setup)"
fi
run_publish "$SHA_B" "$SHA_B" "$WORK/p10b" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep identical
eq "rebuild exits 0" "$?" "0"
eq "published asset was retained" \
  "$(sha256sum "$(ASSETS $TAG_B)/csgo_gc-windows-latest.zip" | cut -d' ' -f1)" "$original_hash"
eq "checksum still matches the retained asset" \
  "$(awk '{print $1}' "$(ASSETS $TAG_B)/sha256sums.txt" | head -n 1)" "$original_hash"

echo
echo "scenario 11: a failed checksum download must not discard prior entries"
# Publishing would otherwise rewrite sha256sums.txt with only this attempt's
# platform, dropping the other entries while their zips stay published.
make_payload "$WORK/p11" windows-latest
export STUB_DL_FAIL=1
run_publish "$SHA_B" "$SHA_B" "$WORK/p11" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep identical
rc=$?
unset STUB_DL_FAIL
eq "publish refuses when the existing checksum file cannot be fetched" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
eq "the existing checksum file was left alone" \
  "$(wc -l < "$(ASSETS $TAG_B)/sha256sums.txt" | tr -d ' ')" "1"

echo
echo "scenario 12: an existing tag needs no workflows permission"
# Re-running the publish of a tag that a previous run already created must not
# hit the workflow-diff guard: adding assets to an existing ref creates no new
# ref, so the missing `workflows` permission is irrelevant. This is the route
# CI.md documents for publishing a platform that failed on an older commit.
make_payload "$WORK/p12" windows-latest
run_publish "$SHA_B" "$SHA_B" "$WORK/p12" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep behind 2
eq "a re-run of an existing tag exits 0 even when workflows differ" "$?" "0"
eq "no second release was created" "$(ls -1 "$WORK/state/releases" | wc -l | tr -d ' ')" "1"

echo
echo "scenario 13: a failed asset listing must not overwrite the checksums"
# `gh release view --json assets` failing is not the same as an empty asset
# list. Treating it as empty would write a sha256sums.txt that describes none
# of the published zips and clobber the good one.
make_payload "$WORK/p13" windows-latest
export STUB_VIEW_FAIL=1
out13="$(run_publish "$SHA_B" "$SHA_B" "$WORK/p13" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep identical)"
rc=$?
unset STUB_VIEW_FAIL
eq "publish refuses when the asset list cannot be fetched" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
# Assert on the message, not just the exit code: without this the scenario
# would also pass if the step died at some earlier, unrelated command.
case "$out13" in
  *"Could not list the assets of $TAG_B"*) pass "the refusal names the failed listing" ;;
  *) fail "the refusal names the failed listing (got: $out13)" ;;
esac
eq "the previous checksum file survived" \
  "$(wc -l < "$(ASSETS $TAG_B)/sha256sums.txt" | tr -d ' ')" "1"

echo
echo "scenario 14: an empty asset list must not produce an empty checksum file"
# A release that reports no zip assets cannot be right after an upload, so the
# step must stop rather than publish a sha256sums.txt with no entries at all.
make_payload "$WORK/p14" windows-latest
export STUB_VIEW_EMPTY=1
out14="$(run_publish "$SHA_B" "$SHA_B" "$WORK/p14" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep identical)"
rc=$?
unset STUB_VIEW_EMPTY
eq "publish refuses when the release reports no zip assets" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
case "$out14" in
  *"reports no zip assets"*) pass "the refusal names the empty asset list" ;;
  *) fail "the refusal names the empty asset list (got: $out14)" ;;
esac
eq "the previous checksum file survived" \
  "$(wc -l < "$(ASSETS $TAG_B)/sha256sums.txt" | tr -d ' ')" "1"

echo
echo "scenario 15: a failed checksum-presence listing stops with a reason"
# The first listing answers "does this release already publish a checksum
# file?". If it fails, `set -e` would abort the step silently, so the step has
# to say what it could not find out.
make_payload "$WORK/p15" windows-latest
export STUB_VIEW_FAIL_SUM=1
out15="$(run_publish "$SHA_B" "$SHA_B" "$WORK/p15" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep identical)"
rc=$?
unset STUB_VIEW_FAIL_SUM
eq "publish refuses when the checksum presence cannot be determined" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
case "$out15" in
  *"without knowing whether one is already published"*) pass "the refusal names the failed listing" ;;
  *) fail "the refusal names the failed listing (got: $out15)" ;;
esac
eq "the previous checksum file survived" \
  "$(wc -l < "$(ASSETS $TAG_B)/sha256sums.txt" | tr -d ' ')" "1"

echo
echo "scenario 16: a tag that points at another commit is refused"
# build-<sha7> is short enough that a hand-made tag (CI.md asks for one by name)
# or a second commit sharing the prefix could already own the name. Attaching
# this build's assets to that release would publish them under the wrong commit,
# so the step must compare the tag's target, not merely its existence.
make_payload "$WORK/p16" windows-latest
export STUB_TAG_SHA=cccccccccccccccccccccccccccccccccccccccc
out16="$(run_publish "$SHA_B" "$SHA_B" "$WORK/p16" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep behind 2)"
rc=$?
unset STUB_TAG_SHA
eq "a tag owned by another commit stops the publish" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
case "$out16" in
  *"already exists but points at ccccccccccc"*) pass "the refusal names the tag's real target" ;;
  *) fail "the refusal names the tag's real target (got: $out16)" ;;
esac
eq "no asset was added to the other commit's release" \
  "$(ls -1 "$(ASSETS $TAG_B)"/*.zip | wc -l | tr -d ' ')" "1"

echo
echo "scenario 17: a hand-made tag unblocks a workflow-changing commit"
# The documented recovery route: creating a ref that changes .github/workflows
# needs a privileged credential, but attaching assets to a tag that already
# exists creates no ref. So a tag with no release yet must let the job finish,
# creating the release itself.
make_payload "$WORK/p17" windows-latest
run_publish "$SHA_A" "$SHA_A" "$WORK/p17" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' fresh behind 2
eq "without the tag the guard still refuses" \
  "$([ "$?" -ne 0 ] && echo nonzero || echo zero)" "nonzero"

mkdir -p "$WORK/state/tags"
printf '%s\n' "$SHA_A" > "$WORK/state/tags/$TAG_A"
make_payload "$WORK/p17b" windows-latest
run_publish "$SHA_A" "$SHA_A" "$WORK/p17b" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep behind 2
eq "with the tag present the publish completes" "$?" "0"
eq "the release was created for that tag" "$(ls -1 "$WORK/state/releases")" "$TAG_A"
file_yes "the asset was published" "$(ASSETS $TAG_A)/csgo_gc-windows-latest.zip"
file_yes "the checksum file was published" "$(ASSETS $TAG_A)/sha256sums.txt"
# A release must not be visible before its assets are attached.
eq "the release is public only after its assets" \
  "$(cat "$WORK/state/releases/$TAG_A/state")" "published"
eq "it was created as a draft" \
  "$(grep -c -- '--draft' "$WORK/state/releases/$TAG_A/create-call")" "1"
# Assert what was attached at the transition, not just the final state: moving
# `--draft=false` earlier would still leave every asset present at the end.
# This scenario builds one platform, so that zip plus the checksum file is the
# whole expected set.
eq "every asset was attached before the release went public" \
  "$(cat "$WORK/state/releases/$TAG_A/published-with")" \
  "$(printf '%s\n' csgo_gc-windows-latest.zip sha256sums.txt | sort)"

echo
echo "scenario 17b: a failed upload leaves the release invisible"
# If the first upload fails, the release must still be a draft: an empty public
# release contradicts what CI.md promises, and a re-run is what recovers it.
make_payload "$WORK/p17c" windows-latest
export STUB_UPLOAD_FAIL=1
run_publish "$SHA_B" "$SHA_B" "$WORK/p17c" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' fresh behind 0
rc=$?
unset STUB_UPLOAD_FAIL
eq "a failed upload fails the step" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
eq "the release is left as a draft" \
  "$(cat "$WORK/state/releases/$TAG_B/state")" "draft"

echo
echo "scenario 17c: a re-run finds the draft and publishes it"
# The recovery path has to see the draft, add only the missing asset and then
# publish it, or the draft would stay invisible forever.
make_payload "$WORK/p17d" windows-latest
run_publish "$SHA_B" "$SHA_B" "$WORK/p17d" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep behind 0
eq "the re-run exits 0" "$?" "0"
eq "the draft became public" \
  "$(cat "$WORK/state/releases/$TAG_B/state")" "published"
eq "still exactly one release" \
  "$(ls -1 "$WORK/state/releases" | wc -l | tr -d ' ')" "1"
file_yes "the asset is attached" "$(ASSETS $TAG_B)/csgo_gc-windows-latest.zip"

echo
echo "scenario 17d: a stranded draft is finished when its workflows match main"
# A draft has no git tag until it is published. If the first upload failed, the
# draft is stranded with no ref; the next run must find it, add what is missing
# and publish it. Finishing a draft creates no ref, so the *tag* question does
# not block it. (The workflows permission still applies to the publish PATCH,
# which is scenario 17h.)
rm -rf "$WORK/state"; mkdir -p "$WORK/state/releases/$TAG_A/assets"
printf 'draft\n' > "$WORK/state/releases/$TAG_A/state"
printf '%s\n' "$SHA_A" > "$WORK/state/releases/$TAG_A/tag-sha"
printf 'leftover\n' > "$WORK/state/releases/$TAG_A/assets/csgo_gc-macos-15.zip"
make_payload "$WORK/p17e" ubuntu-22.04
run_publish "$SHA_A" "$SHA_A" "$WORK/p17e" "artifact-ubuntu-22.04" \
  $'build (ubuntu-22.04, Release)\tsuccess' keep behind 0
eq "finishing a stranded draft exits 0" "$?" "0"
eq "the draft became public" \
  "$(cat "$WORK/state/releases/$TAG_A/state")" "published"
file_yes "the missing platform was added" \
  "$(ASSETS $TAG_A)/csgo_gc-ubuntu-22.04.zip"
file_yes "the previously uploaded asset was kept" \
  "$(ASSETS $TAG_A)/csgo_gc-macos-15.zip"

echo
echo "scenario 17h: a draft with workflow drift cannot be published by CI"
# Publishing a draft resolves its target commit, and the update-release endpoint
# applies the same workflows permission as creating a tag. GITHUB_TOKEN can
# never hold it, so this must fail with a readable reason rather than a bare 403.
rm -rf "$WORK/state"; mkdir -p "$WORK/state/releases/$TAG_A/assets"
printf 'draft\n' > "$WORK/state/releases/$TAG_A/state"
printf '%s\n' "$SHA_A" > "$WORK/state/releases/$TAG_A/tag-sha"
make_payload "$WORK/p17i" windows-latest
out17h="$(run_publish "$SHA_A" "$SHA_A" "$WORK/p17i" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep behind 2)"
rc=$?
eq "a draft with workflow drift is refused" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
case "$out17h" in
  *"Cannot publish the draft"*) pass "the refusal names the draft" ;;
  *) fail "the refusal names the draft (got: $out17h)" ;;
esac
eq "the draft was left unpublished" \
  "$(cat "$WORK/state/releases/$TAG_A/state")" "draft"

echo
echo "scenario 17i: a draft targeting another commit is refused"
# build-<sha7> is an abbreviation, so a draft can belong to a different commit
# that shares the prefix. Publishing it creates the tag at *that* commit, so
# attaching this build's assets would publish them under the wrong one.
rm -rf "$WORK/state"; mkdir -p "$WORK/state/releases/$TAG_A/assets"
printf 'draft\n' > "$WORK/state/releases/$TAG_A/state"
printf '%s\n' "$SHA_B" > "$WORK/state/releases/$TAG_A/tag-sha"
make_payload "$WORK/p17j" windows-latest
out17i="$(run_publish "$SHA_A" "$SHA_A" "$WORK/p17j" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep behind 0)"
rc=$?
eq "a draft for another commit is refused" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
case "$out17i" in
  *"targets $SHA_B, not $SHA_A"*) pass "the refusal names both commits" ;;
  *) fail "the refusal names both commits (got: $out17i)" ;;
esac
eq "nothing was attached to the other commit's draft" \
  "$(ls -1 "$(ASSETS $TAG_A)"/*.zip 2>/dev/null | wc -l | tr -d ' ')" "0"

echo
echo "scenario 17e: publishing a backfill must not take the Latest badge"
# Publishing a draft applies the API default make_latest=true, so an older
# commit would take the badge by being published, and the head-only promotion
# could not undo it.
rm -rf "$WORK/state"; mkdir -p "$WORK/state/releases/$TAG_A/assets"
printf 'draft\n' > "$WORK/state/releases/$TAG_A/state"
printf '%s\n' "$SHA_A" > "$WORK/state/releases/$TAG_A/tag-sha"
make_payload "$WORK/p17f" windows-latest
run_publish "$SHA_A" "$SHA_B" "$WORK/p17f" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep behind 0
eq "the older backfill publishes" "$?" "0"
eq "it became public" "$(cat "$WORK/state/releases/$TAG_A/state")" "published"
file_no "an older backfill did not take the Latest badge" "$WORK/state/latest"

echo
echo "scenario 17g: an empty retained asset is replaced, not trusted"
# A failed upload can leave an empty asset under the right name. Skipping it
# would publish a checksum for a broken file, so it must be replaced.
rm -rf "$WORK/state"; mkdir -p "$WORK/state/releases/$TAG_A/assets"
printf 'published\n' > "$WORK/state/releases/$TAG_A/state"
printf '%s\n' "$SHA_A" > "$WORK/state/releases/$TAG_A/tag-sha"
: > "$WORK/state/releases/$TAG_A/assets/csgo_gc-windows-latest.zip"
make_payload "$WORK/p17h" windows-latest
run_publish "$SHA_A" "$SHA_A" "$WORK/p17h" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep behind 0
eq "the run with a broken asset exits 0" "$?" "0"
eq "the empty asset was replaced with the real one" \
  "$(sha256sum "$(ASSETS $TAG_A)/csgo_gc-windows-latest.zip" | cut -d' ' -f1)" \
  "$(sha256sum "$WORK/p17h/artifact-windows-latest/csgo_gc-windows-latest.zip" | cut -d' ' -f1)"

echo
echo "scenario 17j: an incomplete asset this run did not rebuild blocks publishing"
# A failed upload can leave an empty Linux zip. A later dispatch that only
# rebuilds Windows has no replacement for it, but the checksum loop would still
# include it and publish a release with an unusable asset.
rm -rf "$WORK/state"; mkdir -p "$WORK/state/releases/$TAG_A/assets"
printf 'published\n' > "$WORK/state/releases/$TAG_A/state"
printf '%s\n' "$SHA_A" > "$WORK/state/releases/$TAG_A/tag-sha"
printf 'real\n' > "$WORK/state/releases/$TAG_A/assets/csgo_gc-windows-latest.zip"
: > "$WORK/state/releases/$TAG_A/assets/csgo_gc-ubuntu-22.04.zip"
printf '%s  %s\n' "$(sha256sum "$WORK/state/releases/$TAG_A/assets/csgo_gc-windows-latest.zip" | cut -d' ' -f1)" csgo_gc-windows-latest.zip \
  > "$WORK/state/releases/$TAG_A/assets/sha256sums.txt"
make_payload "$WORK/p17k" windows-latest
out17j="$(run_publish "$SHA_A" "$SHA_A" "$WORK/p17k" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep behind 0)"
rc=$?
eq "an unrebuildable incomplete asset stops the publish" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
case "$out17j" in
  *"csgo_gc-ubuntu-22.04.zip is incomplete"*) pass "the refusal names the broken asset" ;;
  *) fail "the refusal names the broken asset (got: $out17j)" ;;
esac

echo
echo "scenario 18: an UNKNOWN entry is filled in from the published file"
# A retained asset with no usable hash must not stay UNKNOWN forever, and must
# not be given this run's rebuild hash either: the published file is the only
# thing a downloader can verify against, so that is what gets hashed.
make_payload "$WORK/p18" ubuntu-22.04 windows-latest
run_publish "$SHA_B" "$SHA_B" "$WORK/p18" "artifact-ubuntu-22.04 artifact-windows-latest" \
  $'build (ubuntu-22.04, Release)\tsuccess\nbuild (windows-latest, Release)\tsuccess' \
  fresh identical
eq "two-platform build publishes" "$?" "0"
# Model the gap: the retained zip is published, but its hash was never recorded.
published_ubuntu="$(sha256sum "$(ASSETS $TAG_B)/csgo_gc-ubuntu-22.04.zip" | cut -d' ' -f1)"
sed -i 's|^[0-9a-f]\{64\}  csgo_gc-ubuntu-22.04.zip$|UNKNOWN  csgo_gc-ubuntu-22.04.zip|' \
  "$(ASSETS $TAG_B)/sha256sums.txt"
eq "the setup produced an UNKNOWN entry" \
  "$(grep -c '^UNKNOWN' "$(ASSETS $TAG_B)/sha256sums.txt")" "1"

# A rebuild of the same name with different content: its hash must NOT be used.
make_payload "$WORK/p18b" ubuntu-22.04
printf 'different-bytes\n' >> "$WORK/p18b/artifact-ubuntu-22.04/csgo_gc-ubuntu-22.04.zip"
rebuilt_ubuntu="$(sha256sum "$WORK/p18b/artifact-ubuntu-22.04/csgo_gc-ubuntu-22.04.zip" | cut -d' ' -f1)"
if [ "$rebuilt_ubuntu" = "$published_ubuntu" ]; then
  fail "the rebuilt zip differs from the published one (test setup)"
fi
run_publish "$SHA_B" "$SHA_B" "$WORK/p18b" "artifact-ubuntu-22.04" \
  $'build (ubuntu-22.04, Release)\tsuccess' keep identical
eq "the fill-in run exits 0" "$?" "0"
eq "no UNKNOWN entry remains" \
  "$(grep -c '^UNKNOWN' "$(ASSETS $TAG_B)/sha256sums.txt" || true)" "0"
eq "the filled-in hash is the published file's" \
  "$(awk '$2 == "csgo_gc-ubuntu-22.04.zip" {print $1}' "$(ASSETS $TAG_B)/sha256sums.txt")" \
  "$published_ubuntu"
eq "the retained zip was not replaced by the rebuild" \
  "$(sha256sum "$(ASSETS $TAG_B)/csgo_gc-ubuntu-22.04.zip" | cut -d' ' -f1)" "$published_ubuntu"

echo
echo "scenario 19: an undownloadable retained asset stays UNKNOWN"
# If the published file cannot be fetched, there is still no answer to record,
# and marking the gap is the honest outcome.
make_payload "$WORK/p19" windows-latest
sed -i 's|^[0-9a-f]\{64\}  csgo_gc-windows-latest.zip$|UNKNOWN  csgo_gc-windows-latest.zip|' \
  "$(ASSETS $TAG_B)/sha256sums.txt"
export STUB_DL_FAIL_ZIP=1
run_publish "$SHA_B" "$SHA_B" "$WORK/p19" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep identical
rc=$?
unset STUB_DL_FAIL_ZIP
eq "the run still completes" "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "zero"
eq "the entry stays UNKNOWN rather than being invented" \
  "$(grep -c '^UNKNOWN  csgo_gc-windows-latest.zip$' "$(ASSETS $TAG_B)/sha256sums.txt")" "1"

echo
echo "scenario 20: a failed tag lookup stops instead of assuming absence"
# A transient failure must not be read as "the tag does not exist". If it were,
# the target comparison would be skipped and a mismatching tag that already
# exists would receive this build's assets, since `--target` is ignored when
# the tag exists.
make_payload "$WORK/p20" windows-latest
export STUB_TAG_ERROR="gh: Bad credentials (HTTP 401)"
out20="$(run_publish "$SHA_B" "$SHA_B" "$WORK/p20" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' fresh behind 0)"
rc=$?
unset STUB_TAG_ERROR
eq "an unresolvable tag stops the publish" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
case "$out20" in
  *"Could not determine whether $TAG_B exists"*) pass "the refusal names the failed lookup" ;;
  *) fail "the refusal names the failed lookup (got: $out20)" ;;
esac
eq "nothing was published" \
  "$(ls -1 "$WORK/state/releases" 2>/dev/null | wc -l | tr -d ' ')" "0"

echo
echo "scenario 20b: a lookup that succeeds with no sha stops the publish"
# gh writes warnings to stderr, which the step captures in order to read the
# failure message. A zero exit whose output is not a commit sha therefore has to
# be rejected rather than taken as an answer or as absence.
make_payload "$WORK/p20b" windows-latest
export STUB_TAG_EMPTY=1
out20b="$(run_publish "$SHA_B" "$SHA_B" "$WORK/p20b" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' fresh behind 0)"
rc=$?
unset STUB_TAG_EMPTY
eq "an empty lookup result stops the publish" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
case "$out20b" in
  *"did not yield a commit sha"*) pass "the refusal names the unusable answer" ;;
  *) fail "the refusal names the unusable answer (got: $out20b)" ;;
esac
eq "nothing was published" \
  "$(ls -1 "$WORK/state/releases" 2>/dev/null | wc -l | tr -d ' ')" "0"

echo
echo "scenario 20c: an HTTP 404 does not prove the tag is absent"
# A 404 from the commits endpoint means the repository is missing or not
# visible, which says nothing about the tag. Reading it as absence would skip
# the target comparison, so the step must stop like it does for any other
# failed lookup.
make_payload "$WORK/p20c" windows-latest
export STUB_TAG_ERROR="gh: Not Found (HTTP 404)"
out20c="$(run_publish "$SHA_B" "$SHA_B" "$WORK/p20c" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' fresh behind 0)"
rc=$?
unset STUB_TAG_ERROR
eq "an HTTP 404 stops the publish" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
case "$out20c" in
  *"Could not determine whether $TAG_B exists"*) pass "the refusal names the failed lookup" ;;
  *) fail "the refusal names the failed lookup (got: $out20c)" ;;
esac
eq "nothing was published" \
  "$(ls -1 "$WORK/state/releases" 2>/dev/null | wc -l | tr -d ' ')" "0"

echo
echo "scenario 20d: an unreadable release state stops instead of skipping publication"
# The draft flag decides whether the release is published at all. If the lookup
# fails transiently and that is read as "not a draft", an older commit's draft
# is never published and the job still reports success — the release stays
# invisible with nothing to show for it.
make_payload "$WORK/p20d" windows-latest
export STUB_VIEW_ERROR="gh: Server Error (HTTP 502)"
out20d="$(run_publish "$SHA_B" "$SHA_B" "$WORK/p20d" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' fresh behind 0)"
rc=$?
unset STUB_VIEW_ERROR
eq "an unreadable release state stops the publish" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
case "$out20d" in
  *"without knowing whether it is a draft"*) pass "the refusal names the failed lookup" ;;
  *) fail "the refusal names the failed lookup (got: $out20d)" ;;
esac

echo
echo "scenario 21: a multi-page compare with no workflow changes is accepted"
# `gh api --paginate --jq` prints one count per page, so an eligible backfill
# whose compare spans two pages yields "0\n0". Comparing that whole value
# against "0" would reject it and report "0\n0 path(s)".
make_payload "$WORK/p21" windows-latest
export STUB_WF_PAGES=$'0\n0'
out21="$(run_publish "$SHA_A" "$SHA_A" "$WORK/p21" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' fresh behind 0)"
rc=$?
unset STUB_WF_PAGES
eq "a two-page compare with no workflow changes publishes" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "zero"
eq "the release was created" "$(ls -1 "$WORK/state/releases" 2>/dev/null)" "$TAG_A"
case "$out21" in
  *"path(s)"*) fail "no path count was reported (got: $out21)" ;;
  *) pass "no path count was reported" ;;
esac

echo
echo "scenario 22: a workflow change on a later page is still caught"
# The summation must not lose a nonzero count that appears on the second page.
make_payload "$WORK/p22" windows-latest
export STUB_WF_PAGES=$'0\n1'
out22="$(run_publish "$SHA_A" "$SHA_A" "$WORK/p22" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' fresh behind 0)"
rc=$?
unset STUB_WF_PAGES
eq "a workflow change on page two is refused" \
  "$([ "$rc" -ne 0 ] && echo nonzero || echo zero)" "nonzero"
case "$out22" in
  *"1 path(s)"*) pass "the count is summed across pages" ;;
  *) fail "the count is summed across pages (got: $out22)" ;;
esac
eq "nothing was published" \
  "$(ls -1 "$WORK/state/releases" 2>/dev/null | wc -l | tr -d ' ')" "0"

echo
echo "scenario 23: an older commit's release resolves to its own target"
# The stub records `--target`, so a backfill of an older commit must resolve
# back to that commit. Recording main's head instead would make the tag-target
# check reject a legitimate re-run of an older commit.
make_payload "$WORK/p23" windows-latest
run_publish "$SHA_A" "$SHA_B" "$WORK/p23" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' fresh behind 0
eq "the older commit publishes" "$?" "0"
eq "the release records its own commit, not main's head" \
  "$(cat "$WORK/state/releases/$TAG_A/tag-sha")" "$SHA_A"
make_payload "$WORK/p23b" windows-latest
run_publish "$SHA_A" "$SHA_B" "$WORK/p23b" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep behind 0
eq "re-running that older commit still succeeds" "$?" "0"

echo
if [ "$failures" -gt 0 ]; then
  echo "$failures assertion(s) failed"
  exit 1
fi
echo "all publish scenarios passed"
