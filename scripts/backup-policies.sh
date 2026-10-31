#!/usr/bin/env bash
# Read-only backup of UniFi Access policies. GET only — this script never
# modifies the controller. The API token is taken from $UNIFI_TOKEN and is
# never written to disk or passed on a command line; only the policy JSON
# response is saved.
#
# Usage: UNIFI_TOKEN=... ./scripts/backup-policies.sh [controller-ip]
set -euo pipefail

HOST="${1:-192.168.1.1}"
OUT="policy-backup-$(date +%Y%m%d).json"

if [ -z "${UNIFI_TOKEN:-}" ]; then
  echo "error: UNIFI_TOKEN is not set. Run: UNIFI_TOKEN=<token> $0" >&2
  exit 1
fi

# -k: the controller uses a self-signed cert (TLS verification off, per plan).
# The auth header goes in on stdin (-H @-) from printf, a shell builtin, so the
# token never appears in curl's argv where any local user could read it in ps.
printf 'Authorization: Bearer %s\n' "${UNIFI_TOKEN}" | curl -sSf -k \
  -H @- \
  -H "Accept: application/json" \
  "https://${HOST}:12445/api/v1/developer/access_policies" \
  -o "${OUT}"

python3 - "$OUT" <<'EOF'
import json, sys
with open(sys.argv[1]) as f:
    doc = json.load(f)
data = doc.get("data") or []
print(f"saved {sys.argv[1]}  (API code: {doc.get('code', '?')!r}, msg: {doc.get('msg', '?')!r})")
print(f"policies: {len(data)}")
for p in data:
    doors = len(p.get("resources") or [])
    print(f"  {p.get('id','<no id>')}  {p.get('name','<unnamed>'):<34} {doors:>2} door bindings")
EOF
