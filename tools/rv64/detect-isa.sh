#!/usr/bin/env sh
# Detect or resolve the safe RV64 host C compiler profile and -march flags.
# Supports RV64GC (C920/JH7110/generic), rv64gc_zba_zbb (P550), RVA22 (K1/UR-CP100), and RVA23 (K3+).
# Host C builds omit 'v' so auto-vectorization cannot emit unaligned vle*.v
# on strict-alignment RVV cores; generated JIT code probes RVV 1.0 dynamically.
set -eu

mode=--cflags
profile=${RV64_PROFILE:-auto}
isa_override=

while [ "$#" -gt 0 ]; do
	case "$1" in
		--profile|--cflags) mode=$1 ;;
		--isa) shift; isa_override=${1:?--isa requires a value} ;;
		-h|--help)
			printf 'Usage: %s [--cflags|--profile] [--isa <cpuinfo-isa>]\n' "$0"
			printf 'Environment: RV64_PROFILE=auto|rv64gc|rv64gc_zba_zbb|rva22|rva23\n'
			exit 0
			;;
		*) printf 'Unknown option: %s\n' "$1" >&2; exit 2 ;;
	esac
	shift
done

if [ "$profile" = auto ]; then
	isa=$isa_override
	if [ -z "$isa" ] && [ -r /proc/cpuinfo ]; then
		isa=$(awk -F: '/^isa[[:space:]]*:/ {gsub(/[[:space:]]/, "", $2); print tolower($2); exit}' /proc/cpuinfo)
	fi
	base=${isa%%_*}
	exts="_${isa}_"
	has_b=0
	has_zba_zbb=0
	case "$base" in
		*b*) has_b=1 ;;
	esac
	case "$exts" in
		*_zba_*)
			case "$exts" in
				*_zbb_*)
					has_zba_zbb=1
					case "$exts" in
						*_zbs_*) has_b=1 ;;
					esac
					;;
			esac
			;;
	esac
	has_zicond=0
	case "$exts" in
		*_zicond_*) has_zicond=1 ;;
	esac
	if [ "$has_b" = 1 ] && [ "$has_zicond" = 1 ]; then
		profile=rva23
	elif [ "$has_b" = 1 ]; then
		profile=rva22
	elif [ "$has_zba_zbb" = 1 ]; then
		profile=rv64gc_zba_zbb
	else
		profile=rv64gc
	fi
fi

case "$profile" in
	rv64gc|gc)
		profile=rv64gc
		cflags='-march=rv64gc -mabi=lp64d'
		;;
	rv64gc_zba_zbb|p550)
		profile=rv64gc_zba_zbb
		cflags='-march=rv64gc_zba_zbb -mabi=lp64d'
		;;
	rva22)
		cflags='-march=rv64gc_zba_zbb_zbs -mabi=lp64d'
		;;
	rva23)
		cflags='-march=rv64gc_zba_zbb_zbs_zicond -mabi=lp64d'
		;;
	*)
		printf 'Unsupported RV64_PROFILE: %s (expected auto, rv64gc, rv64gc_zba_zbb, rva22, or rva23)\n' "$profile" >&2
		exit 2
		;;
esac

if [ "$mode" = --profile ]; then
	printf '%s\n' "$profile"
else
	printf '%s\n' "$cflags"
fi
