#!/usr/bin/env bash
# Compare whole-system memory cost of Tide Island per backend / GPU.
# Usage: scripts/measure-gpu-memory.sh [build-dir] [settle-seconds]
# Extra cases: CASES="name|ENV=val ENV2=val;name2|..." scripts/measure-gpu-memory.sh
set -u

build=${1:-build/release-gcc}
settle=${2:-20}
exe="$build/Tide-island"
[[ -x $exe ]] || { echo "not found: $exe" >&2; exit 1; }
pgrep -x Tide-island >/dev/null || pgrep -x Tide-island-vul >/dev/null &&
	{ echo "Tide Island is already running; stop it first." >&2; exit 1; }

comp_pid=${COMPOSITOR_PID:-$(pgrep -o -x -d' ' 'Hyprland|sway|niri|kwin_wayland|river|labwc|wayfire|mutter|gnome-shell' | cut -d' ' -f1)}
[[ -n $comp_pid ]] || echo "warning: compositor not found, set COMPOSITOR_PID" >&2

pss_kb() { awk '/^Pss:/{print $2}' "/proc/$1/smaps_rollup" 2>/dev/null || echo 0; }

# Prints "card<N>:<used KiB>:<power state>" for each GPU.
gpu_snapshot() {
	local d n dev used
	for d in /sys/class/drm/card[0-9]; do
		[[ -e $d ]] || continue
		n=${d##*/}; dev=$d/device; used=0
		if [[ -r $dev/mem_info_vram_used ]]; then
			used=$(( ($(<"$dev/mem_info_vram_used") + $(<"$dev/mem_info_gtt_used")) / 1024 ))
		elif [[ $(<"$dev/vendor") == 0x10de ]] && command -v nvidia-smi >/dev/null; then
			used=$(( $(nvidia-smi --id="$(basename "$(readlink -f "$dev")")" --query-gpu=memory.used --format=csv,noheader,nounits 2>/dev/null || echo 0) * 1024 ))
		fi
		echo "$n:$used:$(cat "$dev/power_state" 2>/dev/null || echo ?)"
	done
}

# Default cases: auto, both backends, and Vulkan forced onto every Vulkan device.
cases=("auto|" "gles|TIDE_GFX_BACKEND=gles" "vulkan|TIDE_GFX_BACKEND=vulkan")
if command -v vulkaninfo >/dev/null; then
	while IFS= read -r name; do
		vendor=${name%% *}
		case $vendor in
			AMD) icd=radeon ;; NVIDIA) icd=nvidia ;; Intel) icd=intel ;; *) icd="" ;;
		esac
		# Load only this GPU's driver, as auto selection would on a same-GPU setup.
		icd_file=$(ls /usr/share/vulkan/icd.d/${icd:-none}_icd*.json 2>/dev/null | sort -r | head -1)
		cases+=("vulkan@$vendor|TIDE_GFX_BACKEND=vulkan TIDE_VK_DEVICE=$vendor${icd_file:+ VK_DRIVER_FILES=$icd_file}")
	done < <(vulkaninfo --summary 2>/dev/null | sed -n 's/^\s*deviceName\s*=\s*//p' | grep -v llvmpipe | sort -u)
fi
[[ -n ${CASES:-} ]] && IFS=';' read -r -a cases <<<"$CASES"

echo "compositor pid: ${comp_pid:-none}, settle: ${settle}s"
printf '%-40s %9s %11s %s\n' case app_PSS comp_ΔPSS "GPU Δ (KiB) / power"
for c in "${cases[@]}"; do
	label=${c%%|*}; envs=${c#*|}
	comp0=$( [[ -n $comp_pid ]] && pss_kb "$comp_pid" || echo 0)
	mapfile -t gpu0 < <(gpu_snapshot)

	# shellcheck disable=SC2086
	env $envs "$exe" >/dev/null 2>&1 & pid=$!
	sleep "$settle"
	if ! kill -0 "$pid" 2>/dev/null; then
		printf '%-40s %s\n' "$label" "exited early (backend unusable?)"; continue
	fi

	app=$(pss_kb "$pid")
	comp1=$( [[ -n $comp_pid ]] && pss_kb "$comp_pid" || echo 0)
	mapfile -t gpu1 < <(gpu_snapshot)
	drivers=$(grep -oE '[^/ ]*(nvidia|radeon|amdgpu|iris|radeonsi|libvulkan_[a-z]+|libEGL_[a-z]+)[^/ ]*\.so[^ ]*' "/proc/$pid/maps" | sort -u | tr '\n' ' ')
	kill "$pid"; wait "$pid" 2>/dev/null; sleep 2

	gpu=""
	for i in "${!gpu1[@]}"; do
		IFS=: read -r n u1 p <<<"${gpu1[$i]}"; IFS=: read -r _ u0 _ <<<"${gpu0[$i]:-::}"
		gpu+="$n:$(( u1 - ${u0:-0} ))/$p  "
	done
	printf '%-40s %7d K %9d K %s\n' "$label" "$app" "$(( comp1 - comp0 ))" "$gpu"
	echo "    drivers: $drivers"
done
