#!/bin/bash
# Cross-compile the Juno chorus for the LoopPad MOD device and package the LV2
# bundle as a tarball.
#
#   ./build-mod.sh                      # build + validate + write the tarball
#   ./build-mod.sh --deploy root@HOST   # ...and install it on a running device
#   ./build-mod.sh --clean
#
# WHY A TARBALL: the bundle goes on the DATA partition, not into the image.
# /data/mod/lv2 is the only writable directory in LV2_PATH - both S65modhost and
# S66modui export LV2_PATH="/usr/lib/lv2:/data/mod/lv2" - so a pedal can be added
# or replaced without reflashing, and it survives an A/B upgrade.
#
# The tar is rooted the same way LoopPad_Unified/plugins/build-plugins.sh roots its
# deploy stream (entries are ./juno_chorus.lv2/...), so the two are
# interchangeable at the receiving end:
#
#     tar xzf juno_chorus-lv2-aarch64.tar.gz -C /data/mod/lv2
#
# THE TOOLCHAIN IS THE ROOTFS TOOLCHAIN, not a generic aarch64 cross-gcc. Linking
# through the same compiler that built the image makes the .so ABI-identical to
# it by construction; a stock Debian aarch64-linux-gnu-g++ can produce a .so that
# loads on the device and then crashes mod-host on a libstdc++ mismatch.
#
# TWO CHECKS BELOW GATE THE BUILD, because both failure modes are silent at build
# time and only show up on the device:
#
#   * A host-arch .so looks fine until mod-host refuses to load it, and the
#     plugin simply never appears in the browser with no error in the UI.
#   * A missing modgui is not an error either - mod-ui just falls back to generic
#     sliders, which is exactly what this port exists to avoid.

set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"

# Override if LoopPad_Unified lives elsewhere.
LOOPPAD_ROOT="${LOOPPAD_ROOT:-${HOME}/Sources/LoopPad_Unified}"
OUT="${LOOPPAD_ROOT}/Buildroot/build/output"
SYSROOT="${OUT}/staging"
CXX="${OUT}/host/bin/aarch64-buildroot-linux-gnu-g++"

BUNDLE_NAME="juno_chorus.lv2"
SO_NAME="juno_chorus.so"
SRC="${HERE}/juno_chorus.cpp"

WORK="${HERE}/build-mod"
STAGE="${WORK}/lv2"
BUNDLE="${STAGE}/${BUNDLE_NAME}"
TARBALL="${HERE}/juno_chorus-lv2-aarch64.tar.gz"

DEVICE_LV2_DIR="/data/mod/lv2"

# -ffast-math is safe here: every delay-line index is clamped in C rather than
# left to IEEE semantics, and the DSP has no NaN handling to preserve. The
# control-jump and out-of-range cases in tools/test-dsp.c are what back that up.
CXXFLAGS="-Wall -Wextra -std=c++11 -fPIC -DPIC -O3 -ffast-math -fvisibility=hidden"
LDFLAGS="-shared -Wl,-z,nodelete -Wl,--no-undefined"

die() { echo "ERROR: $*" >&2; exit 1; }

DEPLOY_HOST=""
while [ $# -gt 0 ]; do
    case "$1" in
        --deploy) [ $# -ge 2 ] || die "--deploy needs a user@host"; DEPLOY_HOST="$2"; shift 2 ;;
        --clean)  rm -rf "${WORK}" "${TARBALL}"; echo "cleaned"; exit 0 ;;
        -h|--help) sed -n '2,12p' "$0" | sed 's/^# \?//'; exit 0 ;;
        *) die "unknown argument: $1" ;;
    esac
done

# --- preflight -------------------------------------------------------------
[ -x "${CXX}" ]     || die "cross g++ not found: ${CXX}
       Build the LoopPad rootfs first, or set LOOPPAD_ROOT."
[ -d "${SYSROOT}" ] || die "staging sysroot missing: ${SYSROOT}"
command -v file >/dev/null || die "missing host tool: file"

# --- compile ---------------------------------------------------------------
rm -rf "${WORK}"
mkdir -p "${BUNDLE}"

echo "Compiling ${SO_NAME} for aarch64..."
"${CXX}" --sysroot="${SYSROOT}" ${CXXFLAGS} ${LDFLAGS} \
    -I"${SYSROOT}/usr/include" \
    -o "${BUNDLE}/${SO_NAME}" "${SRC}" -lm

# --- assemble the bundle ---------------------------------------------------
# modgui/ is copied wholesale: modgui.ttl points modgui:resourcesDirectory at it
# and mod-ui serves anything inside over /resources/<path>?uri=...
install -m 644 "${HERE}/manifest.ttl"     "${BUNDLE}/manifest.ttl"
install -m 644 "${HERE}/juno_chorus.ttl"  "${BUNDLE}/juno_chorus.ttl"
install -m 644 "${HERE}/modgui.ttl"       "${BUNDLE}/modgui.ttl"
cp -r "${HERE}/modgui" "${BUNDLE}/modgui"
install -m 644 "${HERE}/LICENSE" "${BUNDLE}/LICENSE"
chmod -R a+rX "${BUNDLE}/modgui"
chmod 644 "${BUNDLE}/${SO_NAME}"

# --- gate ------------------------------------------------------------------
echo
arch="$(file -b "${BUNDLE}/${SO_NAME}" | grep -o 'ARM aarch64' || echo 'NOT-aarch64')"
if [ -d "${BUNDLE}/modgui" ] && [ -f "${BUNDLE}/modgui.ttl" ]; then gui=yes; else gui=NO; fi
uri="$(grep -v '^@prefix' "${BUNDLE}/manifest.ttl" \
       | grep -o '<https\?://[^>]*>' | head -1 | tr -d '<>')"

printf '  %-24s %-11s %-7s %s\n' bundle arch modgui uri
printf '  %-24s %-11s %-7s %s\n' "${BUNDLE_NAME}" "${arch}" "${gui}" "${uri}"

[ "${arch}" = "ARM aarch64" ] || die "wrong architecture - is ${CXX} the rootfs compiler?"
[ "${gui}" = yes ]            || die "bundle has no modgui - mod-ui would render generic sliders"
[ -n "${uri}" ]               || die "no plugin URI in manifest.ttl"

# The real check: load the bundle with lilv, which is what mod-host and mod-ui
# each do at process start. This is where a Turtle typo, a wrong port range or a
# modgui path that does not resolve gets caught - all of which fail SILENTLY on
# the device (missing plugin, or generic sliders instead of the pedal).
echo
if command -v python3 >/dev/null; then
    python3 "${HERE}/tools/verify-bundle.py" "${BUNDLE}" \
        || die "the bundle did not pass lilv verification"
else
    echo "  lilv verification: skipped (no python3 on PATH)"
fi
echo

# Optional, but catches a Turtle typo that would otherwise strand the plugin.
# lv2_validate is only a shell wrapper around sord_validate, so check for the
# tool that does the work - otherwise a missing serd package reads as a warning
# about the TTL rather than as "nothing was checked".
if command -v sord_validate >/dev/null && command -v lv2_validate >/dev/null; then
    if lv2_validate "${BUNDLE}"/*.ttl >"${WORK}/validate.log" 2>&1; then
        echo "  lv2_validate: ok"
    else
        echo "  lv2_validate: FAILED" >&2
        sed 's/^/    /' "${WORK}/validate.log" >&2
        die "the bundle's Turtle did not validate"
    fi
else
    echo "  lv2_validate: skipped (sord_validate not installed - apt install lv2-dev serdi sordi)"
fi

# The device only has libc/libm/libstdc++; anything else here will not resolve.
echo
echo "  Shared library needs:"
"${OUT}/host/bin/aarch64-buildroot-linux-gnu-objdump" -p "${BUNDLE}/${SO_NAME}" \
    | awk '/NEEDED/ {print "    " $2}'

# --- package ---------------------------------------------------------------
tar czf "${TARBALL}" -C "${STAGE}" .
echo
echo "  ${TARBALL##*/}  ($(du -h "${TARBALL}" | cut -f1))"

# --- deploy ----------------------------------------------------------------
# Untar over the top; never rm -rf the target. mod-ui writes user presets into
# /data/mod/lv2 as new bundles, so wiping it would destroy them.
if [ -n "${DEPLOY_HOST}" ]; then
    echo
    echo "Deploying to ${DEPLOY_HOST}:${DEVICE_LV2_DIR} ..."
    ssh -n "${DEPLOY_HOST}" "mkdir -p ${DEVICE_LV2_DIR}"
    # Decompress with a separate gzip rather than `tar xzf -`: the device runs
    # BusyBox tar, which has no -z. Piping through gzip -dc works on both
    # BusyBox and GNU tar, so this does not depend on which one is over there.
    ssh "${DEPLOY_HOST}" "gzip -dc | tar xf - -C ${DEVICE_LV2_DIR}" < "${TARBALL}"
    echo "  installed ${DEVICE_LV2_DIR}/${BUNDLE_NAME}"
    echo
    echo "Restart both services so they rescan - mod-host FIRST, because S66modui"
    echo "refuses to start while mod-host is down, and each builds its lilv world"
    echo "once at process start:"
    echo
    echo "    ssh ${DEPLOY_HOST} '/etc/init.d/S65modhost restart && /etc/init.d/S66modui restart'"
else
    echo
    echo "Install on the device with:"
    echo
    # BusyBox tar on the device has no -z, hence the separate gzip.
    echo "    scp ${TARBALL##*/} root@HOST:/tmp/"
    echo "    ssh root@HOST 'mkdir -p ${DEVICE_LV2_DIR} && gzip -dc /tmp/${TARBALL##*/} | tar xf - -C ${DEVICE_LV2_DIR}'"
    echo "    ssh root@HOST '/etc/init.d/S65modhost restart && /etc/init.d/S66modui restart'"
    echo
    echo "Or let this script do it: ./build-mod.sh --deploy root@HOST"
fi
