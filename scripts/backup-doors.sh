#!/usr/bin/env bash
# Read-only backup of UniFi Access doors and their current lock rules. GET only:
# this script never modifies the controller. Saves the door list plus, for
# every hub-bound door, GET /doors/{id}/lock_rule, so the state a lockdown test
# starts from is on record. The lift only reopens doors it locked itself, but
# a manual rule set in the UI is worth knowing about before a test.
#
# The token is read from $UNIFI_TOKEN inside Python, so it never appears in a
# process listing or on disk.
#
# Usage: UNIFI_TOKEN=... ./scripts/backup-doors.sh [controller-ip]
set -euo pipefail

HOST="${1:-192.168.1.1}"
OUT="door-backup-$(date +%Y%m%d-%H%M%S).json"

if [ -z "${UNIFI_TOKEN:-}" ]; then
  echo "error: UNIFI_TOKEN is not set. Run: UNIFI_TOKEN=<token> $0" >&2
  exit 1
fi

python3 - "$HOST" "$OUT" <<'PY'
import json, os, ssl, sys, time, urllib.request

host, out_path = sys.argv[1], sys.argv[2]
base = f"https://{host}:12445/api/v1/developer"
token = os.environ["UNIFI_TOKEN"]

# The controller uses a self-signed cert (TLS verification off, per plan).
ctx = ssl.create_default_context()
ctx.check_hostname = False
ctx.verify_mode = ssl.CERT_NONE

def get(path):
    req = urllib.request.Request(base + path, headers={
        "Authorization": f"Bearer {token}", "Accept": "application/json"})
    with urllib.request.urlopen(req, context=ctx, timeout=15) as resp:
        return json.load(resp)

doc = get("/doors")
doors = doc.get("data") or []
rules = {}
for d in doors:
    if not d.get("is_bind_hub"):
        continue
    try:
        rules[d["id"]] = get(f"/doors/{d['id']}/lock_rule").get("data")
    except Exception as e:  # recorded, not fatal: the door list is still worth saving
        rules[d["id"]] = {"error": str(e)}
doc["lock_rules"] = rules
doc["saved_at_epoch"] = int(time.time())
with open(out_path, "w") as f:
    json.dump(doc, f, indent=1)

def when(epoch):
    if not epoch:
        return ""
    if epoch > time.time() + 10 * 365 * 86400:
        return "indefinite"
    return time.strftime("until %a %H:%M", time.localtime(epoch))

print(f"saved {out_path}  (API code: {doc.get('code', '?')!r}, msg: {doc.get('msg', '?')!r})")
print(f"doors: {len(doors)}  (relay = physical lock state now; rule = lock rule or active window)")
for d in doors:
    hub = "hub" if d.get("is_bind_hub") else "no hub"
    rule = rules.get(d.get("id")) or {}
    if "error" in rule:
        rtext = f"rule unreadable: {rule['error']}"
    else:
        rtext = f"rule={rule.get('type') or '-'} {when(rule.get('ended_time'))}".rstrip()
    print(f"  {d.get('name','<unnamed>'):<28} {hub:<7} relay={d.get('door_lock_relay_status','?'):<7} {rtext}")
manual = [d["name"] for d in doors if (rules.get(d.get("id")) or {}).get("type") in ("keep_lock", "keep_unlock", "custom")]
if manual:
    print("\nNOTE: manual lock rules in place: " + ", ".join(manual))
PY
