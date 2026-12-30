#!/bin/sh
# selftests.sh — automated checks for snd-usb-babyface-pro WITHOUT the
# card: the law selftests (fader/master/display/EQ), the EQ slot, PCM
# completion, meter and failed-write selftests, the module build, and checkpatch.
# The hardware regress (regress.sh) needs the card and a free device.
#
# Usage: sh selftests.sh          (from tools/kernel or the repo root)
set -u
cd "$(dirname "$0")"
FAIL=0

echo "== law selftests =="
# Each selftest runs the driver's own law code: extract_laws.py pulls the
# definitions it names out of the driver sources into a header.
# pcm_selftest runs the URB completion handlers and eq_slot_selftest the EQ
# controls, which need the kernel stand-ins of pcm_shim.h and eq_shim.h
# ahead of the extracted code.  rollback_selftest and meter_selftest compile
# the control and meter files with the driver's own header against ctl_shim.h.
# The kernel headers they include are empty files here.
STUBS=/tmp/babyface-stubs
mkdir -p $STUBS/linux $STUBS/sound
sed -n 's/^#include <\(.*\)>.*/\1/p' babyfacepro.h babyfacepro-ctl.c babyfacepro-meter.c |
	while read -r h; do : > "$STUBS/$h"; done
for t in fader_selftest master_selftest disp_selftest eq_selftest eq_slot_selftest \
	 pcm_selftest rollback_selftest meter_selftest; do
	LM=""
	case "$t" in eq_selftest|meter_selftest) LM="-lm";; esac
	SHIM=""
	[ "$t" = pcm_selftest ] && SHIM="-include pcm_shim.h"
	[ "$t" = eq_slot_selftest ] && SHIM="-include eq_shim.h"
	case "$t" in rollback_selftest|meter_selftest)
		SHIM="-I$STUBS -include ctl_shim.h -include babyfacepro.h";;
	esac
	if python3 extract_laws.py "$t.c" > "/tmp/$t-laws.h" &&
	   gcc -O2 -Wall -Werror $SHIM -include "/tmp/$t-laws.h" -o "/tmp/$t" "$t.c" $LM &&
	   "/tmp/$t" > /tmp/$t.out 2>&1; then
		echo "  PASS  $t"
		grep -E '^ok' /tmp/$t.out | tail -1 > /dev/null
	else
		echo "  FAIL  $t"
		tail -5 /tmp/$t.out
		FAIL=1
	fi
done

# SELFTESTS_NO_BUILD=1 stops here: what CI runs, where no kernel tree
# matches the running kernel.
if [ -n "${SELFTESTS_NO_BUILD:-}" ]; then
	echo "== RESULT: $([ $FAIL -eq 0 ] && echo ALL OK || echo FAILURES) (build and checkpatch skipped) =="
	exit $FAIL
fi

echo "== module build =="
KSRC=/lib/modules/$(uname -r)/build
if make LLVM=1 -C "$KSRC" M="$PWD" modules > /tmp/kbuild.out 2>&1; then
	echo "  PASS  make modules"
else
	echo "  FAIL  make modules"
	tail -10 /tmp/kbuild.out
	FAIL=1
fi

echo "== checkpatch =="
KP="$KSRC/scripts/checkpatch.pl"
if [ -x "$KP" ]; then
	for f in babyfacepro.c babyfacepro-ctl.c babyfacepro-meter.c babyfacepro.h; do
		if $KP --no-tree --strict -f "$f" 2>&1 | grep -qE 'ERROR|WARNING'; then
			echo "  WARN  $f (see checkpatch below)"
			$KP --no-tree --strict -f "$f" 2>&1 | grep -E 'ERROR|WARNING'
			FAIL=1
		else
			echo "  PASS  $f"
		fi
	done
else
	echo "  SKIP  checkpatch (no $KP)"
fi

echo "== RESULT: $([ $FAIL -eq 0 ] && echo ALL OK || echo FAILURES) =="
exit $FAIL
