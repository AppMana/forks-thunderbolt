#!/usr/bin/env bash
# Enforce lockstep PACKAGE_VERSION across thunderbolt-tbfix and thunderbolt-frame,
# validate v* release tags against PACKAGE_VERSION, and optionally warn when
# driver/packaging changes are committed or pushed while PACKAGE_VERSION still
# points to an already-released v<version> tag.

set -euo pipefail

repo_root="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
warn_unbumped=0
mode="tree"

while [[ $# -gt 0 ]]; do
	case "$1" in
		--warn-unbumped)
			warn_unbumped=1
			shift
			;;
		--staged)
			mode="staged"
			shift
			;;
		*)
			printf 'error: unknown argument: %s\n' "$1" >&2
			exit 2
			;;
	esac
done

read_conf() {
	local path="$1"
	if [[ "$mode" == "staged" ]] && git -C "$repo_root" rev-parse --verify ":$path" >/dev/null 2>&1; then
		git -C "$repo_root" show ":$path"
	else
		cat "$repo_root/$path"
	fi
}

tbfix_ver="$(read_conf dkms/dkms.conf | awk -F'"' '/^PACKAGE_VERSION=/ { print $2; exit }')"
frame_ver="$(read_conf dkms/frame/dkms.conf | awk -F'"' '/^PACKAGE_VERSION=/ { print $2; exit }')"
provider_ver="$(read_conf drivers/thunderbolt_frame/packaging/version | tr -d '[:space:]')"

[[ "$tbfix_ver" =~ ^[0-9]+\.[0-9]+(\.[0-9]+)?$ ]] || {
	printf 'error: dkms/dkms.conf PACKAGE_VERSION="%s" is not <major>.<minor>[.<patch>]\n' "$tbfix_ver" >&2
	exit 1
}
[[ "$frame_ver" =~ ^[0-9]+\.[0-9]+(\.[0-9]+)?$ ]] || {
	printf 'error: dkms/frame/dkms.conf PACKAGE_VERSION="%s" is not <major>.<minor>[.<patch>]\n' "$frame_ver" >&2
	exit 1
}
if [[ "$tbfix_ver" != "$frame_ver" ]]; then
	printf 'error: lockstep version mismatch: dkms/dkms.conf="%s" vs dkms/frame/dkms.conf="%s" (run scripts/bump-version.sh %s)\n' \
		"$tbfix_ver" "$frame_ver" "$tbfix_ver" >&2
	exit 1
fi
[[ "$provider_ver" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || {
	printf 'error: drivers/thunderbolt_frame/packaging/version "%s" is not <major>.<minor>.<patch>\n' "$provider_ver" >&2
	exit 1
}

if [[ "${GITHUB_REF:-}" == refs/tags/v* ]]; then
	tag_ver="${GITHUB_REF#refs/tags/v}"
	if [[ "$tag_ver" != "$tbfix_ver" ]]; then
		printf 'error: tag v%s does not match dkms PACKAGE_VERSION="%s"\n' "$tag_ver" "$tbfix_ver" >&2
		exit 1
	fi
fi

if [[ "$warn_unbumped" == "1" ]] && git -C "$repo_root" rev-parse -q --verify "refs/tags/v${tbfix_ver}" >/dev/null 2>&1; then
	changed=""
	if [[ "$mode" == "staged" ]]; then
		changed="$(git -C "$repo_root" diff --cached --name-only -- drivers dkms packaging || true)"
	else
		changed="$(git -C "$repo_root" diff --name-only "refs/tags/v${tbfix_ver}..HEAD" -- drivers dkms packaging 2>/dev/null || true)"
	fi
	if [[ -n "$changed" ]]; then
		cat >&2 <<EOF
WARNING: driver/packaging sources changed while PACKAGE_VERSION="${tbfix_ver}" is already released (tag v${tbfix_ver}).
WARNING: If this change should build, release, and auto-index to AppMana APT, run:
WARNING:   ./scripts/bump-version.sh <next-version>
WARNING: See AGENTS.md for the automated Tekton + GitHub Actions release pipeline.
EOF
	fi
fi
