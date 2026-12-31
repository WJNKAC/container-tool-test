#!/bin/sh
# Build the System A workspace (nightly) and produce a Debian package
# with cargo-deb.  Output: dist/systema_<ver>_<arch>.deb (and a copy at repo root dist/).
set -eu

cd "$(dirname "$0")"

# This workspace requires the `different-binary-name` cargo feature.
if cargo --version | grep -qv nightly; then
	CARGO="cargo +nightly"
else
	CARGO="cargo"
fi

echo "[pack-deb] building workspace (release) ..."
$CARGO build --workspace --release

echo "[pack-deb] checking assets ..."
missing=0
for b in systema-sysa systema-sysi systema-sysf systema-sysf.systemd \
	systema-syss systema-syst systema-sysk systema-sysc systema-sysd \
	systema-sysn systema-syse systema-sysm.linux systema-sysm.unix \
	systema-sysr systema-sysw.systemd systema-stagingctl systema-unitstatectl \
	systema-bootlog; do
	[ -x "target/release/$b" ] || { echo "  missing: target/release/$b" >&2; missing=1; }
done
[ "$missing" -eq 0 ] || exit 1

echo "[pack-deb] cargo deb ..."
$CARGO deb -p systema-deb --no-build --deb-version "0.1.0"

echo "[pack-deb] done:"
ls -lh target/debian/*.deb
