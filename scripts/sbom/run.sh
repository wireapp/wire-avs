#!/usr/bin/env bash
# Build the SBOM for one target. Reads the checkout, never writes to it.
#
#   ./run.sh sftd       <wire-avs-service checkout> <git ref> [version]
#   ./run.sh avs-native <wire-avs checkout>         <git ref> [version]
#   ./run.sh avs-wasm   <wire-avs checkout>         <git ref> [version]
#
# Output goes to $OUT (default build/sbom in this repo, which .gitignore covers). The final file is <target>.final.licensed.cdx.json.
# Licence texts are read from the checkout's working tree, so check out <git ref> there first.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TARGET="${1:?target: sftd | avs-native | avs-wasm}"
REPO="$(cd "${2:?path to checkout}" && pwd)"
REF="${3:?git ref (tag, branch or commit)}"
VERSION="${4:-$REF}"
OUT="${OUT:-$HERE/../../build/sbom}"
PY="${PYTHON:-python3}"
mkdir -p "$OUT"

S="$HERE"; C="$HERE/config"
sub() { "$PY" -I "$S/submodules2cdx.py" "$REPO" --ref "$REF" --resolve-tags --cpe-map "$C/cpe-map.json" "$@" \
          > "$OUT/$TARGET.submodules.cdx.json" 2> "$OUT/$TARGET.submodules.log"; }

case "$TARGET" in
sftd)
  sub --exclude 'contrib/avs/contrib/openssl=not linked: libre uses BoringSSL from libwebrtc (Makefile USE_OPENSSL override); no OpenSSL 3 symbols in sftd' \
      --exclude 'contrib/avs/contrib/googletest=test only' \
      --exclude 'contrib/avs/contrib/rem=not linked into sftd (no rem symbols)' \
      --exclude 'contrib/avs/contrib/baresip=not linked into sftd (no baresip symbols)'
  # runtime base image of sftd's Dockerfile (pinned digest); --platform matters on arm64 hosts
  syft "registry:${SFTD_BASE_IMAGE:-ubuntu@sha256:076e7bf82319619f28dd0aa9c02ab34b055ad37100395b4f49a2ffba04fb5e11}" \
       --platform linux/amd64 -q -o cyclonedx-json="$OUT/sftd.base-image.cdx.json"
  "$PY" -I "$S/merge.py" --name sftd --version "$VERSION" \
       "$OUT/sftd.submodules.cdx.json" "$C/sftd-extra.cdx.json" "$OUT/sftd.base-image.cdx.json" > "$OUT/sftd.final.cdx.json"
  ;;
avs-native)
  sub --exclude 'contrib/openssl=native builds set HAVE_WEBRTC=1, so libre uses the BoringSSL in libwebrtc and OpenSSL is not built (mk/contrib.mk); no OpenSSL 3 symbols in the macOS build' \
      --exclude 'contrib/googletest=test only'
  "$PY" -I "$S/merge.py" --name wire-avs-native --version "$VERSION" \
       "$OUT/avs-native.submodules.cdx.json" "$C/avs-native-extra.cdx.json" > "$OUT/avs-native.final.cdx.json"
  ;;
avs-wasm)
  sub --exclude 'contrib/openssl/=openssl test and fuzz submodules, not built into libcrypto/libssl' \
      --exclude 'contrib/rew=not linked into the wasm module (mk/dist.mk link list)' \
      --exclude 'contrib/rem=not linked into the wasm module (mk/dist.mk link list)' \
      --exclude 'contrib/baresip=not built for wasm (CONTRIB_PARTS_wasm in mk/contrib.mk)' \
      --exclude 'contrib/googletest=test only'
  # root = the published npm tarball (name, version, SHA-512); edit the file for another release
  "$PY" -I "$S/merge.py" --name avs --version "$VERSION" \
       "$C/avs-wasm-npm-root.cdx.json" "$OUT/avs-wasm.submodules.cdx.json" > "$OUT/avs-wasm.final.cdx.json"
  ;;
*) echo "unknown target: $TARGET" >&2; exit 2 ;;
esac

"$PY" -I "$S/licenses.py" --config "$C/$TARGET-licenses.json" --root "$REPO" \
     --sbom "$OUT/$TARGET.final.cdx.json" --out-sbom "$OUT/$TARGET.final.licensed.cdx.json" \
     --notices "$OUT/$TARGET.THIRD_PARTY_NOTICES.txt"
"$PY" -I "$S/validate.py" "$OUT/$TARGET.final.licensed.cdx.json"
