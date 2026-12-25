#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

CC="${CC:-gcc}"
INC_FLAGS=(-Isrc)

# Use system CUPS headers if installed, otherwise fall back to bundled OpenPrinting CUPS headers
if command -v cups-config >/dev/null 2>&1; then
  # shellcheck disable=SC2207
  INC_FLAGS+=($(cups-config --cflags))
elif [ ! -f /usr/include/cups/cups.h ] && [ -d include/cups ]; then
  INC_FLAGS+=(-Iinclude)
fi

# Resolve libcups link flags portably across Debian/Ubuntu, Fedora/RHEL, Arch, x86_64/aarch64
CUPS_LIBS=()
if command -v cups-config >/dev/null 2>&1; then
  # shellcheck disable=SC2207
  CUPS_LIBS=($(cups-config --libs))
elif echo "int main(void){return 0;}" | "$CC" -x c - -lcups -o /dev/null 2>/dev/null; then
  CUPS_LIBS=(-lcups)
else
  LIBCUPS_SO="$({ ldconfig -p 2>/dev/null || /sbin/ldconfig -p 2>/dev/null || /usr/sbin/ldconfig -p 2>/dev/null || true; } | awk '/libcups\.so\.2 /{print $NF; exit}')"
  if [ -z "$LIBCUPS_SO" ]; then
    for candidate in \
      /usr/lib/x86_64-linux-gnu/libcups.so.2 \
      /usr/lib/aarch64-linux-gnu/libcups.so.2 \
      /usr/lib64/libcups.so.2 \
      /usr/lib/libcups.so.2; do
      if [ -f "$candidate" ]; then
        LIBCUPS_SO="$candidate"
        break
      fi
    done
  fi
  if [ -z "$LIBCUPS_SO" ]; then
    echo "ERROR: libcups.so.2 not found. Install libcups2-dev (Debian/Ubuntu) or cups-devel (Fedora)." >&2
    exit 1
  fi
  CUPS_LIBS=("$LIBCUPS_SO")
fi

"$CC" -O2 -Wall -Wextra -DCAPT_DEBUG \
  "${INC_FLAGS[@]}" \
  src/rastertocapt.c src/capt-command.c src/capt-status.c src/generic-ops.c \
  src/hiscoa-common.c src/hiscoa-compress.c src/paper.c src/printer.c src/prn_lbp2900.c \
  "${CUPS_LIBS[@]}" \
  -o rastertocapt

chmod 0755 rastertocapt

if command -v ppdc >/dev/null 2>&1; then
  mkdir -p ppd
  ppdc -d ppd src/canon-lbp.drv
  if command -v cupstestppd >/dev/null 2>&1; then
    cupstestppd -I filters ppd/CanonLBP-6020.ppd
  fi
else
  echo "NOTE: ppdc not installed; using pre-built PPD files in ./ppd/"
fi

echo "Built ./rastertocapt and ./ppd/CanonLBP-6020.ppd successfully."
