#!/usr/bin/env bash
# Behavioral tests for Thunderbolt version-bump tooling, lockstep linter, and git hooks.

set -euo pipefail
# Fixture tests exercise synthetic versions (3.34 -> 3.35) and set GITHUB_REF
# explicitly where needed; clear any ambient tag GITHUB_REF from CI runners.
unset GITHUB_REF

REPO_ROOT="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
CHECK_SCRIPT="$REPO_ROOT/tools/ci/check-version-sync.sh"
BUMP_SCRIPT="$REPO_ROOT/scripts/bump-version.sh"
INSTALL_HOOKS="$REPO_ROOT/scripts/install-git-hooks.sh"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

fail() {
	printf 'FAIL: %s\n' "$*" >&2
	exit 1
}

make_fixture() {
	local dir="$1"
	mkdir -p "$dir/dkms/frame" "$dir/drivers/thunderbolt" "$dir/drivers/thunderbolt_frame/packaging" \
		"$dir/tools/ci" "$dir/scripts" "$dir/.githooks"
	git -C "$dir" init -q -b pub/tbfix-v7.0
	git -C "$dir" config user.name "Test"
	git -C "$dir" config user.email "test@example.com"

	cat > "$dir/dkms/dkms.conf" <<'EOF'
PACKAGE_NAME="thunderbolt-tbfix"
PACKAGE_VERSION="3.34"
EOF
	cat > "$dir/dkms/frame/dkms.conf" <<'EOF'
PACKAGE_NAME="thunderbolt-frame"
PACKAGE_VERSION="3.34"
EOF
	printf '0.2.73\n' > "$dir/drivers/thunderbolt_frame/packaging/version"
	printf 'int x = 1;\n' > "$dir/drivers/thunderbolt/icm.c"

	for f in "$CHECK_SCRIPT" "$BUMP_SCRIPT" "$INSTALL_HOOKS"; do
		[[ -x "$f" ]] || fail "missing executable $f"
	done
	cp "$CHECK_SCRIPT" "$dir/tools/ci/check-version-sync.sh"
	cp "$BUMP_SCRIPT" "$dir/scripts/bump-version.sh"
	cp "$INSTALL_HOOKS" "$dir/scripts/install-git-hooks.sh"
	cp "$REPO_ROOT/.githooks/pre-commit" "$dir/.githooks/pre-commit"
	cp "$REPO_ROOT/.githooks/pre-push" "$dir/.githooks/pre-push"
	chmod +x "$dir/tools/ci/check-version-sync.sh" "$dir/scripts/bump-version.sh" \
		"$dir/scripts/install-git-hooks.sh" "$dir/.githooks/pre-commit" "$dir/.githooks/pre-push"

	git -C "$dir" add .
	git -C "$dir" commit -q -m "Release v3.34"
	git -C "$dir" tag v3.34
}

# 1. Required files exist in the real repo, including AGENTS.md.
[[ -f "$REPO_ROOT/AGENTS.md" ]] || fail "AGENTS.md missing at repo root"
make_fixture "$TMP/repo"

# 2. Clean lockstep repo passes check-version-sync.sh.
(cd "$TMP/repo" && ./tools/ci/check-version-sync.sh) >/dev/null

# 3. Mismatched dkms/dkms.conf vs dkms/frame/dkms.conf fails closed.
sed -i 's/PACKAGE_VERSION="3.34"/PACKAGE_VERSION="3.35"/' "$TMP/repo/dkms/dkms.conf"
if (cd "$TMP/repo" && ./tools/ci/check-version-sync.sh) >/dev/null 2>&1; then
	fail "expected mismatched PACKAGE_VERSION to fail"
fi
git -C "$TMP/repo" checkout -- dkms/dkms.conf

# 4. Tag mismatch fails closed in CI.
if (cd "$TMP/repo" && GITHUB_REF="refs/tags/v3.35" ./tools/ci/check-version-sync.sh) >/dev/null 2>&1; then
	fail "expected GITHUB_REF tag mismatch to fail"
fi
(cd "$TMP/repo" && GITHUB_REF="refs/tags/v3.34" ./tools/ci/check-version-sync.sh) >/dev/null

# 5. Git hooks install cleanly, block mismatched dkms.conf commits, and warn (without blocking)
#    when driver source changes while PACKAGE_VERSION is already tagged.
(cd "$TMP/repo" && ./scripts/install-git-hooks.sh) >/dev/null
printf 'int x = 2;\n' > "$TMP/repo/drivers/thunderbolt/icm.c"
git -C "$TMP/repo" add drivers/thunderbolt/icm.c
commit_out="$(git -C "$TMP/repo" commit -m "Modify driver without bumping" 2>&1)"
[[ "$commit_out" == *"WARNING:"* && "$commit_out" == *"scripts/bump-version.sh"* && "$commit_out" == *"AGENTS.md"* ]] || \
	fail "expected pre-commit warning referencing scripts/bump-version.sh and AGENTS.md, got: $commit_out"

# 6. bump-version.sh rejects already-released or older versions, and atomically bumps both dkms.conf files.
if (cd "$TMP/repo" && ./scripts/bump-version.sh 3.34) >/dev/null 2>&1; then
	fail "expected bump-version.sh to reject already-tagged version 3.34"
fi
if (cd "$TMP/repo" && ./scripts/bump-version.sh 3.33) >/dev/null 2>&1; then
	fail "expected bump-version.sh to reject downgrade 3.33"
fi
(cd "$TMP/repo" && ./scripts/bump-version.sh 3.35) >/dev/null
grep -qx 'PACKAGE_VERSION="3.35"' "$TMP/repo/dkms/dkms.conf" || fail "dkms/dkms.conf not bumped"
grep -qx 'PACKAGE_VERSION="3.35"' "$TMP/repo/dkms/frame/dkms.conf" || fail "dkms/frame/dkms.conf not bumped"

git -C "$TMP/repo" add dkms/dkms.conf dkms/frame/dkms.conf
bumped_out="$(git -C "$TMP/repo" commit -m "Bump to 3.35" 2>&1)"
[[ "$bumped_out" != *"WARNING:"* ]] || fail "unexpected warning after bumping version: $bumped_out"

printf 'OK: all Thunderbolt version-tooling tests passed\n'
