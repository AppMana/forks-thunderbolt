#!/usr/bin/env bash
# Build the thunderbolt-tbfix DKMS source package for Debian/Ubuntu.

set -euo pipefail

usage() {
	cat <<'EOF'
Usage:
  tools/ci/distro-package.sh debian|ubuntu

Outputs thunderbolt-tbfix-dkms_<version>_all.deb into OUT_DIR.

Environment:
  TBFIX_VERSION   Override package version. Defaults to PACKAGE_VERSION in dkms/dkms.conf.
  OUT_DIR         Output directory. Defaults to $PWD/dist.
  WORK_DIR        Scratch directory. Defaults to mktemp.
  TBFIX_LINT      Run lintian if available. Defaults to 0.
  TBFIX_SKIP_DEPS Skip apt dependency install. Defaults to 0.
  TBFIX_SOURCE_SHA      Override recorded source commit.
  TBFIX_SOURCE_DESCRIBE Override recorded source description.
EOF
}

distro="${1:-}"
case "${distro:-}" in
	-h|--help) usage; exit 0 ;;
	debian|ubuntu) ;;
	"") usage >&2; exit 1 ;;
	*) printf 'error: unsupported distro: %s\n' "$distro" >&2; exit 1 ;;
esac

repo_root="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
version="${TBFIX_VERSION:-$(awk -F'"' '/^PACKAGE_VERSION=/ { print $2; exit }' "$repo_root/dkms/dkms.conf")}"
[[ -n "$version" ]] || { printf 'error: could not determine version from dkms/dkms.conf\n' >&2; exit 1; }

out_dir="${OUT_DIR:-$repo_root/dist}"
work_dir="${WORK_DIR:-$(mktemp -d)}"
lint="${TBFIX_LINT:-0}"
skip_deps="${TBFIX_SKIP_DEPS:-0}"
modname="thunderbolt-tbfix"
pkgname="${modname}-dkms"
source_sha="${TBFIX_SOURCE_SHA:-$(git -c safe.directory="$repo_root" \
	-C "$repo_root" rev-parse HEAD 2>/dev/null || printf unknown)}"
source_describe="${TBFIX_SOURCE_DESCRIBE:-$(git -c safe.directory="$repo_root" \
	-C "$repo_root" describe --always --dirty 2>/dev/null || printf unknown)}"

mkdir -p "$out_dir" "$work_dir"

install_deps() {
	[[ "$skip_deps" == "1" ]] && return 0
	export DEBIAN_FRONTEND=noninteractive
	apt-get update -qq
	apt-get install -y -qq --no-install-recommends \
		ca-certificates dpkg-dev fakeroot lintian
}

stage_source() {
	local stage="$1"
	local contaminant
	install -d -m 0755 "$stage"
	install -m 0644 "$repo_root/dkms/dkms.conf" "$stage/dkms.conf"
	# TBFIX_VERSION is part of the public interface of this script. Keep the
	# DKMS identity in sync with the Debian package metadata when it is used;
	# otherwise dpkg installs /usr/src/thunderbolt-tbfix-$version while DKMS
	# looks for the PACKAGE_VERSION copied verbatim from the source tree.
	sed -i "s/^PACKAGE_VERSION=.*/PACKAGE_VERSION=\"$version\"/" \
		"$stage/dkms.conf"
	install -m 0644 "$repo_root/dkms/Makefile" "$stage/Makefile"
	# Build-time header shim (self-contained <linux/thunderbolt.h>) lives at the
	# package top and must be executable in the staged /usr/src tree.
	install -m 0755 "$repo_root/dkms/tbfix-gen-thunderbolt-header.sh" \
		"$stage/tbfix-gen-thunderbolt-header.sh"
	# Preserve the real drivers/ tree so net's in-tree include of the one
	# canonical ../../thunderbolt/thunderbolt_negotiation.h resolves as in-tree.
	install -d -m 0755 "$stage/drivers/net" "$stage/drivers/infiniband/sw"
	for source in thunderbolt net/thunderbolt infiniband/sw/rxe; do
		case "$source" in
			thunderbolt) destination="$stage/drivers" ;;
			net/thunderbolt) destination="$stage/drivers/net" ;;
			infiniband/sw/rxe) destination="$stage/drivers/infiniband/sw" ;;
		esac
		tar -C "$repo_root/drivers/$source" \
			--exclude='*.o' --exclude='*.ko' --exclude='*.mod' \
			--exclude='*.mod.c' --exclude='*.cmd' \
			--exclude='Module.symvers' --exclude='modules.order' \
			--exclude='.tmp_*' --exclude='.tbfix-gen-include' \
			-cf - . | tar -C "$destination" -xf - \
				--one-top-level="$(basename "$source")"
	done
	contaminant="$(find "$stage" -type f \( \
		-name '*.o' -o -name '*.ko' -o -name '*.mod' -o \
		-name '*.mod.c' -o -name '*.cmd' -o \
		-name 'Module.symvers' -o -name 'modules.order' \
		\) -print -quit)"
	[[ -z "$contaminant" ]] || {
		printf 'error: build artefact escaped DKMS source filter: %s\n' \
			"$contaminant" >&2
		exit 1
	}
	{
		printf '# Auto-generated package source metadata\n'
		printf 'fork-sha=%s\n' "$source_sha"
		printf 'fork-describe=%s\n' "$source_describe"
		printf 'packaged-at=%s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
	} > "$stage/.tbfix-source"
	# Worktrees may be group-writable.  A binary package must not preserve
	# developer umask/checkout permissions in /usr/src.
	chmod -R a+rX,u+w,go-w "$stage"
}

substitute() {
	sed "s/@VERSION@/${version}/g" "$1" > "$2"
}

build_deb() {
	local stage="$work_dir/deb"
	rm -rf "$stage"
	install -d -m 0755 "$stage/DEBIAN"
	stage_source "$stage/usr/src/${modname}-${version}"

	# initramfs-tools hook: adds thunderbolt/thunderbolt_net BY NAME so the
	# updates/dkms builds land in the initramfs (the MODULES=most net section
	# path-copies the stock kernel/drivers/net tree with no name resolution;
	# without this hook the initramfs's own modules.dep resolves to the stock
	# thunderbolt_net and every boot logs the -22 flood). Package-owned path
	# per policy: /usr/share/initramfs-tools/hooks (not /etc, which belongs to
	# the local admin).
	install -D -m 0755 "$repo_root/packaging/initramfs-tools/thunderbolt-tbfix" \
		"$stage/usr/share/initramfs-tools/hooks/thunderbolt-tbfix"
	install -D -m 0755 "$repo_root/scripts/tb-loopback.sh" \
		"$stage/usr/bin/tb-loopback"

	substitute "$repo_root/packaging/debian/control" "$stage/DEBIAN/control"
	substitute "$repo_root/packaging/debian/postinst" "$stage/DEBIAN/postinst"
	substitute "$repo_root/packaging/debian/prerm" "$stage/DEBIAN/prerm"
	substitute "$repo_root/packaging/debian/postrm" "$stage/DEBIAN/postrm"
	chmod 0755 "$stage/DEBIAN/postinst" "$stage/DEBIAN/prerm" "$stage/DEBIAN/postrm"

	local deb="$out_dir/${pkgname}_${version}_all.deb"
	dpkg-deb --root-owner-group --build "$stage" "$deb" >/dev/null
	(
		cd "$out_dir"
		sha256sum "$(basename "$deb")" > "$(basename "$deb").sha256"
	)
	printf '==> Built %s\n' "$deb"

	if [[ "$lint" == "1" ]] && command -v lintian >/dev/null 2>&1; then
		lintian --no-tag-display-limit \
			--suppress-tags no-changelog,no-manual-page,no-copyright-file,extended-description-is-probably-too-short,initial-upload-closes-no-bugs,debian-changelog-file-missing \
			"$deb" || true
	fi
}

install_deps
build_deb
