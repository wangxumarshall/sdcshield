#!/bin/bash
# Build OpenSSL 3.5.0 as a static libcrypto for SDCShield (aarch64).
# Produces: install/lib/libcrypto.a + install/include/openssl/
# Rationale: no-apps/no-tests trims the build to just the library we link;
# no-shared gives a self-contained static archive (no runtime .so dependency).
# Legacy provider is kept (no no-legacy flag) for potential ipsec test usage.
# Probe-verified 2026-09-15: configure ~15s + build ~15s at -j64 on Kunpeng 920.
set -euo pipefail
cd "$(dirname "$0")"
JOBS=${JOBS:-$(nproc)}
[ -f install/lib/libcrypto.a ] && { ldd --version 2>/dev/null | head -1 | grep -oE "[0-9]+\.[0-9]+$" > install/.glibc-build-tag 2>/dev/null || true; echo "install/ already present"; exit 0; }
rm -rf openssl-3.5.0
mkdir openssl-3.5.0
tar xzf openssl-3.5.0.tar.gz -C openssl-3.5.0 --strip-components=1
cd openssl-3.5.0
# Local fixes go onto the unpacked tree, so the vendored tarball and its
# checksum stay untouched. --forward also makes "already applied" a non-zero
# exit: under `set -e` any patch that does not apply cleanly fails the build
# instead of leaving the bug in the library.
#   vpsm4_ex-armv8.pl: load_sbox() fetches the 6th S-box vector with
#   `ldr #:lo12:(.Lsbox_magic+80)`. When the final link places .Lsbox_magic at
#   a page offset >= 0xfb0 the low-12 relocation wraps to the page base, the
#   AND-mask vector reads unrelated code and every SM4 key schedule is wrong
#   (openssl_sm3sm4: sm4-cbc roundtrip mismatch). Page-safe form: adrp + add
#   #:lo12:.Lsbox_magic, then ldr with plain [x9, #imm] offsets.
patch -p1 --forward < ../patches/openssl-3.5.0-vpsm4_ex-load_sbox-page-safe.patch
./Configure linux-aarch64 --prefix="$PWD/../install" \
    no-shared no-tests no-docs no-apps --release
make -j"$JOBS" build_sw
if ! make install_sw 2>/dev/null; then
    echo "install_sw failed (likely due to no-apps); falling back to install_dev"
    make install_dev
fi
echo "OK: $(ls -la ../install/lib/libcrypto.a)"
