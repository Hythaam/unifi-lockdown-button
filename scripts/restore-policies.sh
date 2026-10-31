#!/usr/bin/env bash
# Restores UniFi Access policy door bindings from a backup-policies.sh file,
# independently of the device. DRY RUN by default: it compares the backup with
# the live controller and prints what it would change. Pass --commit to write.
#
# Only policies whose live bindings differ from the backup are written, and
# each write is verified by reading the policy back: the controller has been
# seen to return SUCCESS while storing nothing (see UnifiAccess.cpp), so a
# SUCCESS response alone is not trusted. Policies in the live controller but
# not in the backup are reported and left alone.
#
# Usage: UNIFI_TOKEN=... ./scripts/restore-policies.sh <backup.json> [controller-ip] [--commit]
set -euo pipefail

BACKUP="${1:-}"
HOST="${2:-192.168.1.1}"
COMMIT="no"
for arg in "$@"; do
  [ "$arg" = "--commit" ] && COMMIT="yes"
done
[ "$HOST" = "--commit" ] && HOST="192.168.1.1"

if [ -z "$BACKUP" ] || [ "$BACKUP" = "--commit" ] || [ ! -f "$BACKUP" ]; then
  echo "usage: UNIFI_TOKEN=... $0 <backup.json> [controller-ip] [--commit]" >&2
  exit 1
fi
if [ -z "${UNIFI_TOKEN:-}" ]; then
  echo "error: UNIFI_TOKEN is not set. Run: UNIFI_TOKEN=<token> $0 ..." >&2
  exit 1
fi

# UNIFI_BASE overrides the API base URL (used for testing against a mock).
BASE="${UNIFI_BASE:-https://${HOST}:12445/api/v1/developer}"

python3 - "$BACKUP" "$BASE" "$COMMIT" <<'PY'
import json, ssl, sys, urllib.request

backup_path, base, commit = sys.argv[1], sys.argv[2], sys.argv[3] == "yes"
import os
token = os.environ["UNIFI_TOKEN"]

# The controller uses a self-signed cert (TLS verification off, per plan).
ctx = ssl.create_default_context()
ctx.check_hostname = False
ctx.verify_mode = ssl.CERT_NONE

def call(method, path, body=None):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(base + path, data=data, method=method, headers={
        "Authorization": f"Bearer {token}",
        "Accept": "application/json",
        "Content-Type": "application/json",
    })
    with urllib.request.urlopen(req, context=ctx, timeout=15) as resp:
        doc = json.load(resp)
    if doc.get("code") != "SUCCESS":
        raise RuntimeError(f"{method} {path}: code={doc.get('code')!r} msg={doc.get('msg')!r}")
    return doc

def binding_key(resources):
    return sorted((r.get("type", ""), r.get("id", "")) for r in (resources or []))

with open(backup_path) as f:
    backup = json.load(f)
if backup.get("code") != "SUCCESS" or not isinstance(backup.get("data"), list):
    sys.exit(f"error: {backup_path} is not a successful access_policies response")
wanted = {p["id"]: p for p in backup["data"]}

live = {p["id"]: p for p in call("GET", "/access_policies")["data"]}

to_fix = []
for pid, p in wanted.items():
    if pid not in live:
        print(f"  MISSING   {p.get('name','?'):<40} not on the controller (deleted?) — skipped")
        continue
    have, want = binding_key(live[pid].get("resources")), binding_key(p.get("resources"))
    if have == want:
        print(f"  ok        {p.get('name','?'):<40} {len(want):>2} bindings")
    else:
        print(f"  DIFFERS   {p.get('name','?'):<40} live {len(have):>2} -> backup {len(want):>2}")
        to_fix.append(p)
for pid, p in live.items():
    if pid not in wanted:
        print(f"  NEW       {p.get('name','?'):<40} not in the backup — left alone")

print(f"\n{len(to_fix)} of {len(wanted)} policies differ from the backup.")
if not to_fix:
    sys.exit(0)
if not commit:
    print("Dry run — nothing written. Re-run with --commit to restore them.")
    sys.exit(0)

failed = []
for p in to_fix:
    # The write field is "resource" (singular). GET returns "resources"
    # (plural); sending the plural is silently ignored and empties the policy.
    body = {"name": p["name"], "resource": p.get("resources") or []}
    if p.get("schedule_id"):
        body["schedule_id"] = p["schedule_id"]
    try:
        call("PUT", f"/access_policies/{p['id']}", body)
    except Exception as e:
        print(f"  WRITE FAILED  {p['name']}: {e}")
        failed.append(p["name"])

# Verify against a fresh read rather than trusting the PUT responses.
live = {p["id"]: p for p in call("GET", "/access_policies")["data"]}
for p in to_fix:
    if p["name"] in failed:
        continue
    if binding_key(live.get(p["id"], {}).get("resources")) == binding_key(p.get("resources")):
        print(f"  restored  {p['name']}")
    else:
        print(f"  NOT RESTORED (read-back differs)  {p['name']}")
        failed.append(p["name"])

if failed:
    sys.exit(f"\n{len(failed)} policies were NOT restored: {', '.join(failed)}")
print(f"\nAll {len(to_fix)} differing policies restored and verified.")
PY
