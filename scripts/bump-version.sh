#!/usr/bin/env bash
# Atomically bump PACKAGE_VERSION in lockstep across dkms/dkms.conf and
# dkms/frame/dkms.conf (and optionally usb4-rdma-provider). Pushing the bumped
# commit to pub/tbfix-v7.0 triggers the Tekton release-thunderbolt-stack
# pipeline on appmana-cluster-03, which tags v<version>, waits for GitHub
# Actions to build/DKMS-verify/publish the GitHub Release, and commits the new
# tag to AppMana/apt so https://appmana.github.io/apt indexes it automatically.

set -euo pipefail

usage() {
	cat <<'EOF'
Usage:
  scripts/bump-version.sh <version> [--provider <provider-version>]

Examples:
  scripts/bump-version.sh 3.35
  scripts/bump-version.sh 3.35 --provider 0.2.74
EOF
}

new_ver="${1:-}"
case "$new_ver" in
	""|-h|--help) usage; [[ -n "$new_ver" ]] && exit 0 || exit 1 ;;
esac
shift

provider_ver=""
while [[ $# -gt 0 ]]; do
	case "$1" in
		--provider)
			provider_ver="${2:-}"
			[[ -n "$provider_ver" ]] || { echo "error: --provider requires a version" >&2; exit 1; }
			shift 2
			;;
		*)
			printf 'error: unknown argument: %s\n' "$1" >&2
			exit 1
			;;
	esac
done

new_ver="${new_ver#v}"
[[ "$new_ver" =~ ^[0-9]+\.[0-9]+(\.[0-9]+)?$ ]] || {
	printf 'error: "%s" is not a valid <major>.<minor>[.<patch>] version\n' "$new_ver" >&2
	exit 1
}

repo_root="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cur_ver="$(awk -F'"' '/^PACKAGE_VERSION=/ { print $2; exit }' "$repo_root/dkms/dkms.conf")"

if git -C "$repo_root" rev-parse -q --verify "refs/tags/v${new_ver}" >/dev/null 2>&1; then
	printf 'error: tag v%s already exists\n' "$new_ver" >&2
	exit 1
fi

highest_tag="$(
	{
		printf '%s\n' "$cur_ver"
		git -C "$repo_root" tag -l 'v[0-9]*' | sed 's/^v//' | grep -E '^[0-9]+\.[0-9]+(\.[0-9]+)?$' || true
	} | sort -V | tail -n 1
)"

if [[ "$new_ver" == "$highest_tag" ]] || [[ "$(printf '%s\n%s\n' "$highest_tag" "$new_ver" | sort -V | tail -n 1)" != "$new_ver" ]]; then
	printf 'error: new version %s must be strictly greater than current highest version %s\n' "$new_ver" "$highest_tag" >&2
	exit 1
fi

sed -i "s/^PACKAGE_VERSION=.*/PACKAGE_VERSION=\"${new_ver}\"/" \
	"$repo_root/dkms/dkms.conf" \
	"$repo_root/dkms/frame/dkms.conf"

if [[ -n "$provider_ver" ]]; then
	provider_ver="${provider_ver#v}"
	[[ "$provider_ver" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || {
		printf 'error: provider version "%s" must be <major>.<minor>.<patch>\n' "$provider_ver" >&2
		exit 1
	}
	printf '%s\n' "$provider_ver" > "$repo_root/drivers/thunderbolt_frame/packaging/version"
fi

"$repo_root/tools/ci/check-version-sync.sh"
printf 'Bumped Thunderbolt stack PACKAGE_VERSION: %s -> %s\n' "$cur_ver" "$new_ver"
if [[ -n "$provider_ver" ]]; then
	printf 'Bumped usb4-rdma-provider version: %s\n' "$provider_ver"
fi
