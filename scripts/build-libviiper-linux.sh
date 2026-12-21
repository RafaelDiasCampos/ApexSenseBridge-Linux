#!/usr/bin/env bash
# Build exactly the upstream revision used by ApexSenseBridge 1.1.0 plus ASB
# PCM extensions and Linux-only attachment handling. No sudo during build.
set -euo pipefail
repo_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
revision=6b71b148a2243fab77ee1a46f4e22e00bd7d5a04
if [[ $# -lt 1 || $# -gt 2 ]]; then
    echo "Usage: $0 /path/to/libVIIPER.so [path/to/VIIPER-git-checkout]" >&2
    exit 2
fi
output="$(realpath -m -- "$1")"
mkdir -p -- "$(dirname -- "$output")"
checkout="$(realpath -m -- "${2:-$(dirname -- "$output")/viiper-checkout}")"
if [[ ! -d "$checkout/.git" ]]; then
    if [[ $# == 2 ]]; then
        echo "VIIPER checkout not found: $checkout" >&2
        exit 1
    fi
    git clone --no-checkout https://github.com/Alia5/VIIPER.git "$checkout"
fi
git -C "$checkout" cat-file -e "$revision^{commit}"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
git -C "$checkout" archive "$revision" | tar -x -C "$work"
cd "$work"
git apply --check "$repo_dir/third_party/viiper-patches/viiper-v0.7.0-asb.patch"
git apply "$repo_dir/third_party/viiper-patches/viiper-v0.7.0-asb.patch"
git apply --check "$repo_dir/third_party/viiper-patches/viiper-linux-autoattach.patch"
git apply "$repo_dir/third_party/viiper-patches/viiper-linux-autoattach.patch"
git apply --check "$repo_dir/third_party/viiper-patches/viiper-linux-cleanup.patch"
git apply "$repo_dir/third_party/viiper-patches/viiper-linux-cleanup.patch"
git apply --check "$repo_dir/third_party/viiper-patches/viiper-linux-framing.patch"
git apply "$repo_dir/third_party/viiper-patches/viiper-linux-framing.patch"
git apply --check "$repo_dir/third_party/viiper-patches/viiper-linux-envelope-pacing.patch"
git apply "$repo_dir/third_party/viiper-patches/viiper-linux-envelope-pacing.patch"
git apply --check "$repo_dir/third_party/viiper-patches/viiper-linux-frequency-bands.patch"
git apply "$repo_dir/third_party/viiper-patches/viiper-linux-frequency-bands.patch"
if [[ "${ASB_VIIPER_TEST:-0}" == 1 ]]; then
    GOTOOLCHAIN=local go test ./device/dualsense ./internal/server/usb
fi
# Build in a temporary directory, so a failed build never replaces a valid .so.
CGO_ENABLED=1 GOTOOLCHAIN=local go build -buildmode=c-shared -trimpath -buildvcs=false \
    -ldflags '-s -w -buildid=asb-libviiper-v0.7.0-asb15-linux' \
    -o "$work/libVIIPER.so" ./lib/viiper
git -C "$checkout" archive "$revision" | gzip -n > "$work/viiper-base.tar.gz"
install -m 0644 "$work/viiper-base.tar.gz" "$(dirname -- "$output")/viiper-base.tar.gz"
install -m 0755 "$work/libVIIPER.so" "$output"
