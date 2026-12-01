#!/bin/bash
# amd-relay/build.sh <out dir>: one build of everything this fork changes for
# "AMD renders, NVIDIA transfers and scans out": NVAccel, NVRMFB, the root transfer
# helper and its wait probe, plus a manifest of what was built. Nothing is installed.
#
#   OGKM=<pristine NVIDIA open-gpu-kernel-modules at tag 620.70.06>   (headers only; no RM build needed)
#     git clone --depth 1 -b 620.70.06 https://github.com/NVIDIA/open-gpu-kernel-modules
#
# NVRM, NVRMAGDC, the Metal plugin, NVK and the firmware are not changed by this
# fork: they come from the upstream 3.1 package, and install.py checks their hashes.
set -euo pipefail
OUT=${1:?usage: OGKM=<open-gpu-kernel-modules 620.70.06> amd-relay/build.sh <out dir>}
: "${OGKM:?set OGKM to a pristine open-gpu-kernel-modules 620.70.06 tree}"
HERE=$(cd "$(dirname "$0")" && pwd); REPO=$(cd "$HERE/.." && pwd)
[ -d "$OGKM/src/nvidia-modeset" ] && [ -d "$OGKM/src/common" ] || { echo "STOP: $OGKM is not an open-gpu-kernel-modules tree"; exit 2; }
[ ! -e "$OUT" ] || { echo "STOP: $OUT already exists"; exit 2; }
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
MINVER=15.5; ACCEL_VERSION=3.1.906; FB_VERSION=3.1
SCRATCH=$(mktemp -d "${TMPDIR:-/tmp}/amd-relay-build.XXXXXXXX"); trap 'rm -rf "$SCRATCH"' EXIT
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
uuid() { dwarfdump --uuid "$1" | awk '{print $2}'; }

echo "== host tests (ASan/UBSan)"
A="$REPO/kexts/NVRM/accel"; T="$SCRATCH/tests"; mkdir "$T"
SAN=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined)
for t in test-park-refresh test-refresh-pacing test-gpu-interval test-snapshot-ring test-pipeline; do
  xcrun clang -std=c11 -D_DARWIN_C_SOURCE "${SAN[@]}" -I"$HERE/helper" -I"$A" "$HERE/tests/$t.c" -o "$T/$t"; "$T/$t"
done
xcrun clang++ -std=c++17 "${SAN[@]}" -I"$A" "$HERE/tests/test-trace-ring.cpp" -o "$T/test-trace-ring"; "$T/test-trace-ring"

python3 "$HERE/tests/test-install.py" | tail -1

echo "== NVRMFB"
cp -R "$OGKM" "$SCRATCH/ogkm"   # the display patches go on a scratch copy, never on the caller's tree
for p in "$REPO"/kexts/NVRM/patches/*.patch; do
  root="$SCRATCH/ogkm"
  patch -d "$root" -p1 -F0 -fs --dry-run < "$p" >/dev/null 2>&1 || root="$SCRATCH/ogkm/src/nvidia-modeset"
  patch -d "$root" -p1 -F0 -fs --no-backup-if-mismatch < "$p"
done
MINVER=$MINVER OGKM="$SCRATCH/ogkm" bash "$REPO/build/fb_build.sh" "$REPO/kexts" "$OUT/fb"
mkdir -p "$OUT/kexts"; mv "$OUT/fb/NVRMFB.kext" "$OUT/kexts/"

echo "== NVAccel"
# The accelerator needs only headers here, so it is compiled directly instead of through
# accel_build.sh, which reads the RM build's defines from a built tree.
SRC="$REPO/kexts/NVRM"; KHDR="$(xcrun --show-sdk-path)/System/Library/Frameworks/Kernel.framework/Headers"
mkdir -p "$OUT/accel" "$OUT/kexts/NVAccel.kext/Contents/MacOS"
xcrun clang++ -arch x86_64 -mmacosx-version-min=$MINVER -fapple-kext -mkernel -nostdinc -I"$KHDR" \
  -I"$SRC" -I"$SRC/accel" -I"$SRC/accel/iofam" -I"$SRC/accel/re" \
  -I"$OGKM/src/nvidia/arch/nvalloc/unix/include" -I"$OGKM/src/common/sdk/nvidia/inc" -I"$OGKM/src/common/sdk/nvidia/inc/hw" \
  -I"$OGKM/src/common/inc" -I"$OGKM/src/common/shared/inc" -I"$OGKM/src/common/unix/common/inc" -I"$OGKM/src/common/modeset" \
  -I"$OGKM/src/nvidia-modeset/kapi/interface" -I"$OGKM/src/nvidia-modeset/kapi/include" -I"$OGKM/src/nvidia-modeset/interface" \
  -I"$OGKM/src/nvidia-modeset/include" -I"$OGKM/src/nvidia-modeset/os-interface/include" -I"$OGKM/src/common/unix/nvidia-push/interface" \
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common \
  -Wall -Wno-unused-parameter -Wno-inconsistent-missing-override -Wno-unused-function -O2 \
  -c "$SRC/accel/nvrm-accel.cpp" -o "$OUT/accel/nvrm-accel.o" 2>"$OUT/accel/accel.err" || { grep error "$OUT/accel/accel.err" | head -20; exit 1; }
[ "$(grep -c ': warning:' "$OUT/accel/accel.err" || true)" = 0 ] || { echo "STOP: NVAccel compiled with warnings"; head "$OUT/accel/accel.err"; exit 4; }
xcrun clang++ -arch x86_64 -mmacosx-version-min=$MINVER -fapple-kext -nostdlib -Xlinker -kext -lkmodc++ -lkmod -lcc_kext \
  "$OUT/accel/nvrm-accel.o" -o "$OUT/kexts/NVAccel.kext/Contents/MacOS/NVAccel"
cp "$SRC/accel/Info.plist" "$OUT/kexts/NVAccel.kext/Contents/Info.plist"
for pair in "NVAccel:$ACCEL_VERSION" "NVRMFB:$FB_VERSION"; do
  plist="$OUT/kexts/${pair%%:*}.kext/Contents/Info.plist"
  plutil -replace CFBundleVersion -string "${pair##*:}" "$plist"; plutil -replace CFBundleShortVersionString -string "${pair##*:}" "$plist"
  plutil -convert xml1 "$plist"; plutil -lint "$plist" >/dev/null
done
ACCEL="$OUT/kexts/NVAccel.kext/Contents/MacOS/NVAccel"; FB="$OUT/kexts/NVRMFB.kext/Contents/MacOS/NVRMFB"

echo "== helper"
mkdir -p "$OUT/helper" "$SCRATCH/pin"
# The helper refuses to run against any other accelerator binary than the one built here.
echo "#define NVPIPE_KERNEL_SHA256 \"$(sha "$ACCEL")\"" > "$SCRATCH/pin/pipeline-build-pin.h"
xcrun clang -O2 -Wall -Wextra -Werror -dynamiclib "$HERE/helper/wait-probe.c" -install_name @rpath/libnvwait_probe.dylib -o "$OUT/helper/libnvwait_probe.dylib"
xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations -Wno-unused-function \
  -I"$SCRATCH/pin" -I"$HERE/helper" -I"$A" -I"$REPO/plugin" \
  -framework Foundation -framework Metal -framework IOSurface -framework IOKit \
  -L"$OUT/helper" -lnvwait_probe -Wl,-rpath,@executable_path "$HERE/helper/gpu-display-pipeline.m" -o "$OUT/helper/nvmtltest"

cp "$HERE/service/manage-display-relay.py" "$HERE/service/install.py" "$HERE/service/nvmtl-allow.txt" "$HERE/service/recover.sh" "$OUT/"
REV=$(git -C "$REPO" rev-parse HEAD 2>/dev/null || echo unknown); DIRTY=$(git -C "$REPO" status --porcelain 2>/dev/null | wc -l | tr -d ' ')
PLUGIN_PIN=$(sed -n 's/.*NVRELAY_PLUGIN_SHA256 "\(.*\)".*/\1/p' "$HERE/helper/nv_relay_plugin_pin.h")
cat > "$OUT/manifest.json" <<JSON
{
  "schema": 1,
  "revision": "$REV",
  "uncommittedFiles": $DIRTY,
  "macOSBuilt": "$(sw_vers -productVersion) ($(sw_vers -buildVersion))",
  "compiler": "$(xcrun clang --version | head -1)",
  "built": {
    "NVAccel": {"version": "$ACCEL_VERSION", "sha256": "$(sha "$ACCEL")", "uuid": "$(uuid "$ACCEL")", "infoSha256": "$(sha "$OUT/kexts/NVAccel.kext/Contents/Info.plist")"},
    "NVRMFB": {"version": "$FB_VERSION", "sha256": "$(sha "$FB")", "uuid": "$(uuid "$FB")", "infoSha256": "$(sha "$OUT/kexts/NVRMFB.kext/Contents/Info.plist")"},
    "helper": {"sha256": "$(sha "$OUT/helper/nvmtltest")"},
    "probe": {"sha256": "$(sha "$OUT/helper/libnvwait_probe.dylib")"},
    "manager": {"sha256": "$(sha "$OUT/manage-display-relay.py")"},
    "policy": {"sha256": "$(sha "$OUT/nvmtl-allow.txt")"},
    "recovery": {"sha256": "$(sha "$OUT/recover.sh")"},
    "installer": {"sha256": "$(sha "$OUT/install.py")"}
  },
  "requiredUpstream": {
    "/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver": "$PLUGIN_PIN",
    "/Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib": "90913f3c71aebe0648bdc6c69932bd4baf64a436edb528ac2c8f87fa568d0ff2"
  }
}
JSON
rm -rf "$OUT/fb" "$OUT/accel"
python3 -c "import json,sys; d=json.load(open(sys.argv[1])); print(json.dumps(d['built'], indent=2))" "$OUT/manifest.json"
echo "built: $OUT   (install with: sudo python3 $OUT/install.py)"
