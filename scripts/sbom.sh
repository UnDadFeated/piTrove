#!/usr/bin/env bash
set -Eeuo pipefail

IMAGE="${1:-pitrove-pitrove:latest}"
OUT="${2:-sbom.spdx.json}"
SYFT_IMAGE="${SYFT_IMAGE:-anchore/syft:v1.26.1}"

tmp_out="$(mktemp "${OUT}.tmp.XXXXXX")"
trap 'rm -f -- "$tmp_out"' EXIT
docker run --rm \
  -v /var/run/docker.sock:/var/run/docker.sock \
  "$SYFT_IMAGE" \
  packages "docker:${IMAGE}" \
  -o spdx-json > "$tmp_out"
mv -f -- "$tmp_out" "$OUT"
trap - EXIT

echo "SBOM written to $OUT"
