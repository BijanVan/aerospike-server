#!/usr/bin/env bash
#
# Regression checks for build/version and build/gen_version.
# Run from the repo root: bash build/version_test.sh

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$REPO_ROOT"

failures=0

check() {
    local label="$1"
    shift
    if "$@"; then
        echo "OK   $label"
    else
        echo "FAIL $label"
        failures=$((failures + 1))
    fi
}

check_not_v_prefixed() {
    local label="$1"
    local out="$2"
    if [[ "$out" != v* ]]; then
        echo "OK   $label"
    else
        echo "FAIL $label"
        failures=$((failures + 1))
    fi
}

# build/version -v  → bare version (w.x.y.z on master/hotfix; describe on dev)
# build/version     → full version (w.x.y.z-n on master/hotfix; describe on dev)
# build/version -r  → build number only

bare="$(bash build/version -v)"
full="$(bash build/version)"
bnum="$(bash build/version -r)"

check_not_v_prefixed "version -v output is not v-prefixed" "$bare"
check_not_v_prefixed "version (default) output is not v-prefixed" "$full"
echo "     version -v  = $bare"
echo "     version     = $full"
echo "     version -r  = $bnum"

build_id="$(bash build/gen_version 2>/dev/null |
    grep 'aerospike_build_id' |
    sed -n 's/.*"\([^"]*\)".*/\1/p')"
check "gen_version build_id matches build/version -v (bare)" test "$build_id" = "$bare"
echo "     build_id=$build_id"

branch="$(git branch --show-current)"
if [[ -z "$branch" ]]; then
    remote_branches="$(git branch -r --contains HEAD | grep -v HEAD |
        sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//' -e 's/^[^/]*\///' || true)"
    branch="$(grep -E '^(master$|hotfix/)' <<<"$remote_branches" | head -1 || true)"
    if [[ -z "$branch" ]]; then
        branch="$(head -1 <<<"$remote_branches")"
    fi
fi

if [[ "$branch" == master || "$branch" =~ ^hotfix/ ]]; then
    check "master/hotfix: -v has no describe suffix" test "$bare" = "${bare%%-*}"
    # `[[` is a bash keyword, not a command, so it cannot be invoked through the
    # check helper's `"$@"`. Use a real command (grep) with the same semantics.
    check "master/hotfix: -r is a positive integer" grep -qE '^[0-9]+$' <<<"$bnum"
    check "master/hotfix: default equals -v plus -r" test "$full" = "${bare}-${bnum}"
else
    check "dev branch: -v includes describe suffix" \
        grep -qE '^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z._-]+)?-[0-9]+-g[0-9a-f]+$' <<<"$bare"
    check "dev branch: default matches -v" test "$full" = "$bare"
    check "dev branch: -r is 1" test "$bnum" = "1"
fi

# Forced release-line path.
#
# The ambient-branch checks above only exercise the master/hotfix invariant when
# CI happens to run on such a ref. On a pull_request the checkout is a detached
# merge ref, so `git branch --show-current` is empty, the remote-branch fallback
# finds nothing, and the dev-branch path runs — where -v and default already
# match, making the core "compiled build_id stays bare while JFrog uses the full
# w.x.y.z-n" invariant untested. Force the release-line classification (via the
# AEROSPIKE_VERSION_FORCE_BRANCH test hook in build/version) so the invariant is
# checked from any checkout, using the real bare x.y.z.w tag reachable from HEAD
# (present in CI: fetch-depth 0 + fetch-tags).
export AEROSPIKE_VERSION_FORCE_BRANCH=master
rbare="$(bash build/version -v)"
rfull="$(bash build/version)"
rbnum="$(bash build/version -r)"
rbuild_id="$(bash build/gen_version 2>/dev/null |
    grep 'aerospike_build_id' |
    sed -n 's/.*"\([^"]*\)".*/\1/p')"
unset AEROSPIKE_VERSION_FORCE_BRANCH

check_not_v_prefixed "forced-release: -v output is not v-prefixed" "$rbare"
check "forced-release: -v has no describe suffix" test "$rbare" = "${rbare%%-*}"
check "forced-release: -r is a positive integer" grep -qE '^[0-9]+$' <<<"$rbnum"
check "forced-release: default equals -v plus -r" test "$rfull" = "${rbare}-${rbnum}"
# The regression this test exists to catch: gen_version must embed the bare -v
# version, not the full default. On the release-line path -v != default, so a
# revert of gen_version to default mode fails here (it passes silently on dev).
check "forced-release: gen_version build_id matches -v (bare)" test "$rbuild_id" = "$rbare"
echo "     forced version -v  = $rbare"
echo "     forced version     = $rfull"
echo "     forced version -r  = $rbnum"

# Isolated synthetic git-repo checks for v-tag fallback and detached-HEAD branch resolution.
tmp_root="$(mktemp -d)"
trap 'rm -rf "$tmp_root"' EXIT

init_test_repo() {
    local dir="$1"
    git init -q -b master "$dir"
    git -C "$dir" config user.email "test@example.com"
    git -C "$dir" config user.name "Test"
    printf 'a\n' >"$dir/file"
    git -C "$dir" add file
    git -C "$dir" commit -q -m "initial"
}

# 1. Fork tagged only with v8.1.2.5-wasm.1 (no bare tag) on detached HEAD
#    with an alphabetically-earlier remote branch also containing HEAD, and
#    an older v8.1.2.5-start tag that must not inflate -r.
vonly_origin="$tmp_root/vonly-origin"
vonly_clone="$tmp_root/vonly-clone"
init_test_repo "$vonly_origin"
git -C "$vonly_origin" tag "v8.1.2.5-start"
printf 'a2\n' >"$vonly_origin/file"
git -C "$vonly_origin" commit -q -am "wasm-1"
git -C "$vonly_origin" tag "v8.1.2.5-wasm.1"
git -C "$vonly_origin" branch "aaa-earlier-branch"
git clone -q "$vonly_origin" "$vonly_clone"
git -C "$vonly_clone" checkout -q --detach "v8.1.2.5-wasm.1"

vonly_v="$(cd "$vonly_clone" && bash "$REPO_ROOT/build/version" -v)"
vonly_r="$(cd "$vonly_clone" && bash "$REPO_ROOT/build/version" -r)"
vonly_full="$(cd "$vonly_clone" && bash "$REPO_ROOT/build/version")"
vonly_id="$(cd "$vonly_clone" && bash "$REPO_ROOT/build/gen_version" 2>/dev/null |
    grep 'aerospike_build_id' | sed -n 's/.*"\([^"]*\)".*/\1/p')"
check "v-only tag on detached HEAD resolves numeric -v" test "$vonly_v" = "8.1.2.5"
check "v-only tag on detached HEAD resolves -r=1 (ignores v-start)" test "$vonly_r" = "1"
check "v-only tag on detached HEAD resolves full=8.1.2.5-1" test "$vonly_full" = "8.1.2.5-1"
check "v-only tag gen_version build_id=8.1.2.5" test "$vonly_id" = "8.1.2.5"

# 1b. Successive v-only suffix release v8.1.2.5-wasm.2 one commit after wasm.1 -> -r=3 (1 commit + 2 series tags).
printf 'b\n' >"$vonly_origin/file"
git -C "$vonly_origin" commit -q -am "second"
git -C "$vonly_origin" tag "v8.1.2.5-wasm.2"
vonly2_v="$(cd "$vonly_origin" && bash "$REPO_ROOT/build/version" -v)"
vonly2_r="$(cd "$vonly_origin" && bash "$REPO_ROOT/build/version" -r)"
check "successive v-only release keeps numeric -v" test "$vonly2_v" = "8.1.2.5"
check "successive v-only release resolves -r=3 (max_commits+tag_count)" test "$vonly2_r" = "3"

# 1b2. Multiple v-tags on the same commit (annotated wasm.1 + lightweight wasm.2) -> -r=2 (0 commits + 2 tags).
same_commit_repo="$tmp_root/same-commit"
init_test_repo "$same_commit_repo"
git -C "$same_commit_repo" tag -a -m "wasm 1" "v8.1.2.5-wasm.1"
git -C "$same_commit_repo" tag "v8.1.2.5-wasm.2"
sc_v="$(cd "$same_commit_repo" && bash "$REPO_ROOT/build/version" -v)"
sc_r="$(cd "$same_commit_repo" && bash "$REPO_ROOT/build/version" -r)"
check "same-commit annotated+lightweight v-tags keep numeric -v" test "$sc_v" = "8.1.2.5"
check "same-commit annotated+lightweight v-tags increment -r (tag_count=2)" test "$sc_r" = "2"

# 1b3. Suffixed prerelease v8.1.2.5-rc.1 -> plain v8.1.2.5 -> v8.1.2.5-wasm.1 -> strictly increasing.
rc_to_final_repo="$tmp_root/rc-to-final"
init_test_repo "$rc_to_final_repo"
git -C "$rc_to_final_repo" tag "v8.1.2.5-rc.1"
rc_r="$(cd "$rc_to_final_repo" && bash "$REPO_ROOT/build/version" -r)"
printf 'final\n' >"$rc_to_final_repo/file"
git -C "$rc_to_final_repo" commit -q -am "final"
git -C "$rc_to_final_repo" tag "v8.1.2.5"
final_v="$(cd "$rc_to_final_repo" && bash "$REPO_ROOT/build/version" -v)"
final_r="$(cd "$rc_to_final_repo" && bash "$REPO_ROOT/build/version" -r)"
printf 'wasm\n' >"$rc_to_final_repo/file"
git -C "$rc_to_final_repo" commit -q -am "wasm"
git -C "$rc_to_final_repo" tag "v8.1.2.5-wasm.1"
wasm_after_r="$(cd "$rc_to_final_repo" && bash "$REPO_ROOT/build/version" -r)"
check "v8.1.2.5 after v8.1.2.5-rc.1 keeps numeric -v" test "$final_v" = "8.1.2.5"
check "rc.1 -> v8.1.2.5 -> wasm.1 increases -r strictly (1 -> 3 -> 5)" \
    test "$rc_r" = "1" -a "$final_r" = "3" -a "$wasm_after_r" = "5"

# 1c. Plain v8.1.2.5 (no suffix) resolves -r=0, and non-numeric/start tags are ignored.
plain_v_repo="$tmp_root/plain-v"
init_test_repo "$plain_v_repo"
git -C "$plain_v_repo" tag "8.1.2.5-start"
git -C "$plain_v_repo" tag "8abc.1.2.3"
git -C "$plain_v_repo" tag "v8.1.2.5"
plain_v="$(cd "$plain_v_repo" && bash "$REPO_ROOT/build/version" -v)"
plain_r="$(cd "$plain_v_repo" && bash "$REPO_ROOT/build/version" -r)"
check "plain v-tag ignores -start and non-numeric tags (-v)" test "$plain_v" = "8.1.2.5"
check "plain v-tag resolves -r=0" test "$plain_r" = "0"

# 1d. Newer malformed glob match (8abc.1.2.3) must not shadow older valid bare tag (8.1.2.5).
shadow_repo="$tmp_root/shadow"
init_test_repo "$shadow_repo"
git -C "$shadow_repo" tag "8.1.2.5"
printf 'b\n' >"$shadow_repo/file"
git -C "$shadow_repo" commit -q -am "second"
git -C "$shadow_repo" tag "8abc.1.2.3"
shadow_v="$(cd "$shadow_repo" && bash "$REPO_ROOT/build/version" -v)"
shadow_r="$(cd "$shadow_repo" && bash "$REPO_ROOT/build/version" -r)"
check "malformed newer tag does not shadow valid bare tag (-v)" test "$shadow_v" = "8.1.2.5"
check "malformed newer tag does not shadow valid bare tag (-r=1)" test "$shadow_r" = "1"

# 1e. Detached HEAD reachable only from origin/master-feature (not exact master) is a dev branch.
mf_origin="$tmp_root/mf-origin"
mf_clone="$tmp_root/mf-clone"
init_test_repo "$mf_origin"
git -C "$mf_origin" tag "8.1.2.5"
git -C "$mf_origin" checkout -q -b "master-feature"
printf 'c\n' >"$mf_origin/file"
git -C "$mf_origin" commit -q -am "feature"
git clone -q "$mf_origin" "$mf_clone"
git -C "$mf_clone" checkout -q --detach "origin/master-feature"
mf_v="$(cd "$mf_clone" && bash "$REPO_ROOT/build/version" -v)"
mf_r="$(cd "$mf_clone" && bash "$REPO_ROOT/build/version" -r)"
check "detached master-feature is classified as dev (-v has describe suffix)" \
    grep -qE '^8\.1\.2\.5-1-g[0-9a-f]+$' <<<"$mf_v"
check "detached master-feature is classified as dev (-r=1)" test "$mf_r" = "1"

# 2. Both bare 8.1.2.5 and v8.1.2.5-wasm.1 exist -> bare tag wins.
both_repo="$tmp_root/both"
init_test_repo "$both_repo"
git -C "$both_repo" tag "8.1.2.5"
printf 'b\n' >"$both_repo/file"
git -C "$both_repo" commit -q -am "second"
git -C "$both_repo" tag "v8.1.2.5-wasm.1"
both_v="$(cd "$both_repo" && bash "$REPO_ROOT/build/version" -v)"
both_r="$(cd "$both_repo" && bash "$REPO_ROOT/build/version" -r)"
check "bare tag takes precedence over v-tag (-v)" test "$both_v" = "8.1.2.5"
check "bare tag takes precedence over v-tag (-r=1)" test "$both_r" = "1"

# 3. Dev branch with only v8.1.2.5-wasm.1 -> strips leading v, keeps numeric prefix.
git -C "$vonly_clone" checkout -q -b feature-test
dev_v="$(cd "$vonly_clone" && bash "$REPO_ROOT/build/version" -v)"
check_not_v_prefixed "dev branch v-only fallback strips leading v" "$dev_v"
check "dev branch v-only fallback starts with numeric X.Y.Z.W" grep -qE '^8\.1\.2\.5-wasm\.1-0-g[0-9a-f]+$' <<<"$dev_v"

if [[ $failures -eq 0 ]]; then
    echo "All checks passed."
    exit 0
fi

echo "$failures check(s) failed."
exit 1
