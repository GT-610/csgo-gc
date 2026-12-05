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
  api*compare/main...*)
    printf '%s\n' "${STUB_COMPARE:-behind}"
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
      if [[ "$*" == *"--json assets"* ]]; then
        ls -1 "${STUB_STATE}/releases/${tag}/assets" 2>/dev/null
      else
        echo "found"
      fi
      exit 0
    fi
    echo "release not found" >&2
    exit 1
    ;;
  "release download"*)
    tag="$3"
    dest="" prev=""
    for a in "$@"; do
      if [ "$prev" = "--dir" ]; then dest="$a"; fi
      prev="$a"
    done
    if [ -f "${STUB_STATE}/releases/${tag}/assets/sha256sums.txt" ]; then
      mkdir -p "$dest"
      cp "${STUB_STATE}/releases/${tag}/assets/sha256sums.txt" "$dest/"
      exit 0
    fi
    exit 1
    ;;
  "release create"*)
    mkdir -p "${STUB_STATE}/releases/$3/assets"
    ;;
  "release upload"*)
    tag="$3"; shift 3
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
    if [[ "$*" == *"--latest"* ]]; then printf '%s\n' "$tag" > "${STUB_STATE}/latest"; fi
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
#   run_publish <built_sha> <head_sha> <payload_dir> <artifact_names> <jobs_build> [keep_state] [compare_status]
# Pass keep_state=keep to reuse the release state from a previous call, which
# is how a re-run or backfill sees what an earlier attempt already published.
# compare_status is what the compare API reports for the built commit.
run_publish() {
  local built="$1" head="$2" payload="$3" names="$4" jobs_build="$5"
  local keep="${6:-fresh}" compare="${7:-behind}"

  rm -rf "$WORK/ws"
  mkdir -p "$WORK/ws"
  if [ "$keep" != "keep" ]; then
    rm -rf "$WORK/state"
  fi
  mkdir -p "$WORK/state"

  export STUB_STATE="$WORK/state"
  export STUB_HEAD="$head"
  export STUB_COMPARE="$compare"
  export STUB_ARTIFACTS="$names"
  export STUB_DL_NAMES="$names"
  export STUB_PAYLOAD="$payload"
  export STUB_JOBS_BUILD="$jobs_build"
  export STUB_JOBS_ALL="$jobs_build"
  export PATH="$WORK/bin:$PATH"
  export GITHUB_STEP_SUMMARY="$WORK/state/summary"
  export GITHUB_SERVER_URL="https://github.com"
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
eq "checksum now covers all three" "$(wc -l < "$(ASSETS $TAG_B)/sha256sums.txt" | tr -d ' ')" "3"
file_yes "existing ubuntu asset untouched" "$(ASSETS $TAG_B)/csgo_gc-ubuntu-22.04.zip"
# The first pass published a body saying macOS was missing. After the backfill
# the metadata must describe all three, or the release lies about its contents.
file_yes "notes rewritten after backfill" "$WORK/state/releases/$TAG_B/notes.md"
# The order within the list follows whatever order the release returns its
# assets in, so compare as a set rather than pinning a particular ordering.
same_set() {
  local got want
  got="$(printf '%s\n' "$2" | tr ',' '\n' | sed 's/^ *//; s/ *$//' | sort | tr '\n' ' ')"
  want="$(printf '%s\n' "$3" | tr ',' '\n' | sed 's/^ *//; s/ *$//' | sort | tr '\n' ' ')"
  if [ "$got" = "$want" ]; then pass "$1"; else fail "$1 (want [$want], got [$got])"; fi
}
title_plats="$(sed -n 's/^Build bbbbbbb — //p' "$WORK/state/releases/$TAG_B/title" 2>/dev/null)"
same_set "title lists all three platforms" "$title_plats" "ubuntu-22.04, macos-15, windows-latest"
body_plats="$(sed -n 's/^\*\*Platforms included:\*\* //p' "$WORK/state/releases/$TAG_B/notes.md" 2>/dev/null)"
same_set "body lists all three platforms" "$body_plats" "ubuntu-22.04, macos-15, windows-latest"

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
file_no "latest not claimed by an old commit" "$WORK/state/latest"

echo
echo "scenario 6: re-running a platform must not duplicate or overwrite"
# Same commit, same run: the release and all its assets already exist.
rm -rf "$WORK/state"; mkdir -p "$WORK/state"
make_payload "$WORK/p6" ubuntu-22.04 windows-latest
run_publish "$SHA_B" "$SHA_B" "$WORK/p6" "artifact-ubuntu-22.04 artifact-windows-latest" \
  $'build (ubuntu-24.04, Release)\tsuccess\nbuild (macos-15, Release)\tcancelled\nbuild (windows-latest, Release)\tsuccess'
r1=$?
make_payload "$WORK/p6b" windows-latest
run_publish "$SHA_B" "$SHA_B" "$WORK/p6b" "artifact-windows-latest" \
  $'build (windows-latest, Release)\tsuccess' keep
eq "second pass exits 0" "$((r1 + $?))" "0"
eq "still one release" "$(ls -1 "$WORK/state/releases" | wc -l | tr -d ' ')" "1"
eq "still two assets plus checksums" "$(ls -1 "$(ASSETS $TAG_B)" | wc -l | tr -d ' ')" "3"
eq "checksum file still lists two" "$(wc -l < "$(ASSETS $TAG_B)/sha256sums.txt" | tr -d ' ')" "2"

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
if [ "$failures" -gt 0 ]; then
  echo "$failures assertion(s) failed"
  exit 1
fi
echo "all publish scenarios passed"
