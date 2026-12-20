#!/usr/bin/env bash
# Configure or toggle the same-host Thunderbolt RDMA loopback rig
# (docs/tb_same_host.md) without leaving hardcoded overrides in /etc/modprobe.d.
#
# By default the rig is disabled (loop_routes="", thunderbolt_net unblacklisted).
# Enabling writes /etc/default/tb-loopback + /etc/modprobe.d/tb-loopback.conf
# (unless --runtime-only) and updates /sys/module/thunderbolt/parameters/loop_routes
# live when the thunderbolt module supports runtime configuration.

set -euo pipefail

ROOT_PREFIX="${TB_LOOPBACK_ROOT:-}"
SYSFS_ROOT="${TB_LOOPBACK_SYSFS:-${ROOT_PREFIX}/sys}"
CONF_FILE="${TB_LOOPBACK_CONF:-${ROOT_PREFIX}/etc/default/tb-loopback}"
MODPROBE_FILE="${TB_LOOPBACK_MODPROBE:-${ROOT_PREFIX}/etc/modprobe.d/tb-loopback.conf}"
LEGACY_MODPROBE_FILES=(
	"${ROOT_PREFIX}/etc/modprobe.d/thunderbolt-tbloop.conf"
	"${ROOT_PREFIX}/etc/modprobe.d/blacklist-tbnet-tbloop.conf"
)

usage() {
	cat <<'EOF'
Usage:
  tb-loopback status
  tb-loopback on|enable [--routes <hex,hex,...>] [--throttle-ns <ns>] [--keep-tbnet|--suppress-tbnet] [--runtime-only]
  tb-loopback off|disable [--runtime-only]
  tb-loopback apply

Examples:
  sudo tb-loopback status
  sudo tb-loopback on --routes 1,3
  sudo tb-loopback off
EOF
}

validate_routes() {
	local spec="$1"
	[[ -n "$spec" ]] || return 1
	[[ "$spec" =~ ^[0-9a-fA-F]+(,[0-9a-fA-F]+)+$ ]] || return 1

	local IFS=','
	local -a parts=()
	read -r -a parts <<< "$spec"
	(( ${#parts[@]} % 2 == 0 )) || return 1

	local i a b va vb
	for (( i = 0; i < ${#parts[@]}; i += 2 )); do
		a="${parts[$i]}"
		b="${parts[$((i + 1))]}"
		va=$(( 16#$a ))
		vb=$(( 16#$b ))
		(( va != 0 && vb != 0 && va != vb )) || return 1
	done
	return 0
}

load_conf() {
	TB_LOOPBACK_ENABLED=0
	TB_LOOPBACK_ROUTES="1,3"
	TB_LOOPBACK_THROTTLE_NS=0
	TB_LOOPBACK_SUPPRESS_TBNET=1

	if [[ -f "$CONF_FILE" ]]; then
		# shellcheck disable=SC1090
		source "$CONF_FILE"
	fi
}

require_write_access() {
	local target_dir
	target_dir="$(dirname "$CONF_FILE")"
	if [[ -z "$ROOT_PREFIX" && "${EUID:-$(id -u)}" -ne 0 ]]; then
		printf 'error: root privileges required (re-run with sudo)\n' >&2
		exit 1
	fi
	mkdir -p "$target_dir" "$(dirname "$MODPROBE_FILE")"
}

write_conf() {
	cat > "$CONF_FILE" <<EOF
# Same-host Thunderbolt RDMA loopback rig configuration.
# Managed by tb-loopback; edit and run 'sudo tb-loopback apply' or use 'tb-loopback on/off'.
TB_LOOPBACK_ENABLED=${TB_LOOPBACK_ENABLED}
TB_LOOPBACK_ROUTES="${TB_LOOPBACK_ROUTES}"
TB_LOOPBACK_THROTTLE_NS=${TB_LOOPBACK_THROTTLE_NS}
TB_LOOPBACK_SUPPRESS_TBNET=${TB_LOOPBACK_SUPPRESS_TBNET}
EOF
}

cleanup_legacy_modprobe() {
	local f
	for f in "${LEGACY_MODPROBE_FILES[@]}"; do
		rm -f "$f"
	done
}

sync_modprobe() {
	cleanup_legacy_modprobe
	if [[ "${TB_LOOPBACK_ENABLED}" == "1" ]]; then
		{
			printf '# Managed by tb-loopback (from %s). Run "sudo tb-loopback off" to disable.\n' "$CONF_FILE"
			printf 'options thunderbolt loop_routes=%s\n' "$TB_LOOPBACK_ROUTES"
			printf 'options thunderbolt_frame data_ring_throttle_ns=%s\n' "$TB_LOOPBACK_THROTTLE_NS"
			if [[ "${TB_LOOPBACK_SUPPRESS_TBNET}" == "1" ]]; then
				printf 'blacklist thunderbolt_net\n'
			fi
		} > "$MODPROBE_FILE"
	else
		rm -f "$MODPROBE_FILE"
	fi
}

run_modprobe() {
	[[ "${TB_LOOPBACK_NO_MODPROBE:-0}" == "1" || -n "$ROOT_PREFIX" ]] && return 0
	command -v modprobe >/dev/null 2>&1 || return 0
	modprobe "$@" 2>/dev/null || true
}

apply_runtime() {
	local loop_param="$SYSFS_ROOT/module/thunderbolt/parameters/loop_routes"
	local throttle_param="$SYSFS_ROOT/module/thunderbolt_frame/parameters/data_ring_throttle_ns"

	if [[ "${TB_LOOPBACK_ENABLED}" == "1" ]]; then
		if [[ "${TB_LOOPBACK_SUPPRESS_TBNET}" == "1" ]]; then
			run_modprobe -r thunderbolt_net
		fi
		if [[ -e "$loop_param" ]]; then
			if [[ -w "$loop_param" ]]; then
				printf '%s\n' "$TB_LOOPBACK_ROUTES" > "$loop_param"
			else
				printf 'warning: %s is read-only on the loaded module; loop_routes=%s will activate on next thunderbolt load/boot\n' \
					"$loop_param" "$TB_LOOPBACK_ROUTES" >&2
			fi
		fi
		run_modprobe thunderbolt_frame "data_ring_throttle_ns=${TB_LOOPBACK_THROTTLE_NS}"
		run_modprobe thunderbolt_frame_rxe
		if [[ -w "$throttle_param" ]]; then
			printf '%s\n' "$TB_LOOPBACK_THROTTLE_NS" > "$throttle_param"
		fi
	else
		if [[ -e "$loop_param" ]]; then
			if [[ -w "$loop_param" ]]; then
				printf 'off\n' > "$loop_param"
			else
				local cur
				cur="$(tr -d '[:space:]' < "$loop_param" 2>/dev/null || true)"
				if [[ -n "$cur" ]]; then
					printf 'warning: %s is read-only on the loaded module (currently "%s"); cleared persistent config for next load/boot\n' \
						"$loop_param" "$cur" >&2
				fi
			fi
		fi
	fi
}

cmd_status() {
	load_conf
	local loop_param="$SYSFS_ROOT/module/thunderbolt/parameters/loop_routes"
	local throttle_param="$SYSFS_ROOT/module/thunderbolt_frame/parameters/data_ring_throttle_ns"
	local live_routes="(module not loaded)"
	local live_writable="no"
	local live_throttle="(module not loaded)"
	local legacy_present="none"
	local -a found_legacy=()
	local f

	if [[ -r "$loop_param" ]]; then
		live_routes="$(tr -d '\n' < "$loop_param")"
		[[ -w "$loop_param" || ( -z "$ROOT_PREFIX" && -u "$loop_param" ) ]] || true
		if [[ "$(stat -c '%a' "$loop_param" 2>/dev/null || echo 444)" == *6* ]]; then
			live_writable="yes"
		fi
	fi
	if [[ -r "$throttle_param" ]]; then
		live_throttle="$(tr -d '\n' < "$throttle_param")"
	fi
	for f in "${LEGACY_MODPROBE_FILES[@]}"; do
		[[ -e "$f" ]] && found_legacy+=("$f")
	done
	if (( ${#found_legacy[@]} > 0 )); then
		legacy_present="${found_legacy[*]}"
	fi

	printf 'configured_enabled: %s\n' "$TB_LOOPBACK_ENABLED"
	printf 'configured_routes: %s\n' "$TB_LOOPBACK_ROUTES"
	printf 'configured_throttle_ns: %s\n' "$TB_LOOPBACK_THROTTLE_NS"
	printf 'configured_suppress_tbnet: %s\n' "$TB_LOOPBACK_SUPPRESS_TBNET"
	printf 'config_file: %s (%s)\n' "$CONF_FILE" "$([[ -f "$CONF_FILE" ]] && echo present || echo default)"
	printf 'modprobe_dropin: %s (%s)\n' "$MODPROBE_FILE" "$([[ -f "$MODPROBE_FILE" ]] && echo active || echo absent)"
	printf 'legacy_modprobe_files: %s\n' "$legacy_present"
	printf 'live_loop_routes: %s (runtime_writable=%s)\n' "${live_routes:-<empty>}" "$live_writable"
	printf 'live_data_ring_throttle_ns: %s\n' "$live_throttle"
}

main() {
	local cmd="${1:-status}"
	[[ $# -gt 0 ]] && shift || true

	case "$cmd" in
		-h|--help|help)
			usage
			exit 0
			;;
		status)
			[[ $# -eq 0 ]] || { usage >&2; exit 1; }
			cmd_status
			;;
		on|enable)
			load_conf
			local runtime_only=0
			while [[ $# -gt 0 ]]; do
				case "$1" in
					--routes)
						TB_LOOPBACK_ROUTES="${2:-}"
						shift 2
						;;
					--throttle-ns)
						TB_LOOPBACK_THROTTLE_NS="${2:-}"
						shift 2
						;;
					--keep-tbnet)
						TB_LOOPBACK_SUPPRESS_TBNET=0
						shift
						;;
					--suppress-tbnet)
						TB_LOOPBACK_SUPPRESS_TBNET=1
						shift
						;;
					--runtime-only)
						runtime_only=1
						shift
						;;
					*)
						printf 'error: unknown option: %s\n' "$1" >&2
						usage >&2
						exit 1
						;;
				esac
			done
			validate_routes "$TB_LOOPBACK_ROUTES" || {
				printf 'error: invalid --routes "%s" (expected comma-separated non-zero distinct hex pairs, e.g. 1,3)\n' \
					"$TB_LOOPBACK_ROUTES" >&2
				exit 1
			}
			[[ "$TB_LOOPBACK_THROTTLE_NS" =~ ^[0-9]+$ ]] || {
				printf 'error: invalid --throttle-ns "%s" (expected non-negative integer)\n' \
					"$TB_LOOPBACK_THROTTLE_NS" >&2
				exit 1
			}
			TB_LOOPBACK_ENABLED=1
			if [[ "$runtime_only" == "0" ]]; then
				require_write_access
				write_conf
				sync_modprobe
			fi
			apply_runtime
			cmd_status
			;;
		off|disable)
			load_conf
			local runtime_only=0
			while [[ $# -gt 0 ]]; do
				case "$1" in
					--runtime-only)
						runtime_only=1
						shift
						;;
					*)
						printf 'error: unknown option: %s\n' "$1" >&2
						usage >&2
						exit 1
						;;
				esac
			done
			TB_LOOPBACK_ENABLED=0
			if [[ "$runtime_only" == "0" ]]; then
				require_write_access
				write_conf
				sync_modprobe
			fi
			apply_runtime
			cmd_status
			;;
		apply)
			[[ $# -eq 0 ]] || { usage >&2; exit 1; }
			load_conf
			if [[ "$TB_LOOPBACK_ENABLED" == "1" ]]; then
				validate_routes "$TB_LOOPBACK_ROUTES" || {
					printf 'error: invalid TB_LOOPBACK_ROUTES="%s" in %s\n' \
						"$TB_LOOPBACK_ROUTES" "$CONF_FILE" >&2
					exit 1
				}
			fi
			require_write_access
			sync_modprobe
			apply_runtime
			cmd_status
			;;
		*)
			printf 'error: unknown command: %s\n' "$cmd" >&2
			usage >&2
			exit 1
			;;
	esac
}

main "$@"
