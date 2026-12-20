#!/usr/bin/env bash
# Unit test for scripts/tb-loopback.sh against a sandboxed root + sysfs tree.

set -euo pipefail

repo_root="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
tool="$repo_root/scripts/tb-loopback.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

export TB_LOOPBACK_ROOT="$tmp"
export TB_LOOPBACK_NO_MODPROBE=1

mkdir -p \
	"$tmp/etc/modprobe.d" \
	"$tmp/sys/module/thunderbolt/parameters" \
	"$tmp/sys/module/thunderbolt_frame/parameters"

printf '\n' > "$tmp/sys/module/thunderbolt/parameters/loop_routes"
chmod 0644 "$tmp/sys/module/thunderbolt/parameters/loop_routes"
printf '2000\n' > "$tmp/sys/module/thunderbolt_frame/parameters/data_ring_throttle_ns"
chmod 0644 "$tmp/sys/module/thunderbolt_frame/parameters/data_ring_throttle_ns"

# Seed legacy hardcoded modprobe files to verify cleanup.
printf 'options thunderbolt loop_routes=1,3\n' > "$tmp/etc/modprobe.d/thunderbolt-tbloop.conf"
printf 'blacklist thunderbolt_net\n' > "$tmp/etc/modprobe.d/blacklist-tbnet-tbloop.conf"

# 1. Default status is disabled and flags legacy files.
out="$(bash "$tool" status)"
grep -Fq 'configured_enabled: 0' <<< "$out"
grep -Fq 'thunderbolt-tbloop.conf' <<< "$out"

# 2. Reject malformed route specifications.
if bash "$tool" on --routes 1 >/dev/null 2>&1; then
	echo "FAIL: odd route list should fail" >&2
	exit 1
fi
if bash "$tool" on --routes 1,1 >/dev/null 2>&1; then
	echo "FAIL: self-paired route should fail" >&2
	exit 1
fi
if bash "$tool" on --routes 0,3 >/dev/null 2>&1; then
	echo "FAIL: route 0 should fail" >&2
	exit 1
fi

# 3. Enable writes config + modprobe drop-in (using thunderbolt_frame), cleans legacy files, and updates sysfs.
bash "$tool" on --routes 1,3 --throttle-ns 0 >/dev/null
[[ ! -e "$tmp/etc/modprobe.d/thunderbolt-tbloop.conf" ]]
[[ ! -e "$tmp/etc/modprobe.d/blacklist-tbnet-tbloop.conf" ]]
[[ -f "$tmp/etc/modprobe.d/tb-loopback.conf" ]]
grep -Fqx 'options thunderbolt loop_routes=1,3' "$tmp/etc/modprobe.d/tb-loopback.conf"
grep -Fqx 'options thunderbolt_frame data_ring_throttle_ns=0' "$tmp/etc/modprobe.d/tb-loopback.conf"
grep -Fqx 'blacklist thunderbolt_net' "$tmp/etc/modprobe.d/tb-loopback.conf"
[[ "$(tr -d '\n' < "$tmp/sys/module/thunderbolt/parameters/loop_routes")" == "1,3" ]]
[[ "$(tr -d '\n' < "$tmp/sys/module/thunderbolt_frame/parameters/data_ring_throttle_ns")" == "0" ]]

# 4. Disable removes modprobe drop-in and clears live sysfs loop_routes.
bash "$tool" off >/dev/null
[[ ! -e "$tmp/etc/modprobe.d/tb-loopback.conf" ]]
[[ "$(tr -d '\n' < "$tmp/sys/module/thunderbolt/parameters/loop_routes")" == "off" ]]
out="$(bash "$tool" status)"
grep -Fq 'configured_enabled: 0' <<< "$out"
grep -Fq 'legacy_modprobe_files: none' <<< "$out"

printf 'tb-loopback tooling tests: PASS\n'
