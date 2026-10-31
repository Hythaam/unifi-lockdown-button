#!/usr/bin/env bash
# Inspects or sets the lock rule on ONE UniFi Access door, for checking what
# each rule actually does before the firmware relies on it. Prints the door's
# relay state and lock rule, and for a change asks you to type the door's name
# before sending it, then shows the state again afterwards with the call time.
#
#   list                          every door with relay state and lock rule
#   <door>                        one door's state (read-only)
#   <door> lock_now               end an active unlock window and any temporary unlock
#   <door> lock_early             end an active unlock window
#   <door> reset                  end a temporary unlock (not applicable to lock_early)
#   <door> custom <minutes>       unlock for that many minutes
#   <door> keep_lock | keep_unlock
#
# <door> is a door name (case-insensitive; a unique substring will do) or id.
# These are real changes to real doors: run them only when that is safe.
#
# Usage: UNIFI_TOKEN=... [UNIFI_HOST=192.168.1.1] ./scripts/door-rule.sh <args>
set -euo pipefail

if [ -z "${UNIFI_TOKEN:-}" ]; then
  echo "error: UNIFI_TOKEN is not set. Run: UNIFI_TOKEN=<token> $0 ..." >&2
  exit 1
fi
if [ $# -lt 1 ]; then
  sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//' >&2
  exit 1
fi

# The program goes in with -c rather than on stdin, so stdin stays free for the
# confirmation. Only the program text is on the command line; the token stays
# in the environment.
PROGRAM=$(cat <<'PY'
import json, os, ssl, sys, time, urllib.error, urllib.request

host, args = sys.argv[1], sys.argv[2:]
base = f"https://{host}:12445/api/v1/developer"
token = os.environ["UNIFI_TOKEN"]
RULES = {"lock_now", "lock_early", "reset", "custom", "keep_lock", "keep_unlock"}

# The controller uses a self-signed cert (TLS verification off, per plan).
ctx = ssl.create_default_context()
ctx.check_hostname = False
ctx.verify_mode = ssl.CERT_NONE

def call(method, path, body=None):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(base + path, data=data, method=method, headers={
        "Authorization": f"Bearer {token}", "Accept": "application/json",
        "Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, context=ctx, timeout=30) as resp:
            return resp.status, json.load(resp)
    except urllib.error.HTTPError as e:
        return e.code, {"raw": e.read().decode(errors="replace")[:300]}

def when(epoch):
    if not epoch:
        return ""
    if epoch > time.time() + 10 * 365 * 86400:
        return "(indefinite)"
    return time.strftime("until %a %H:%M:%S", time.localtime(epoch))

def state(door):
    _, d = call("GET", f"/doors/{door['id']}")
    _, r = call("GET", f"/doors/{door['id']}/lock_rule")
    relay = (d.get("data") or {}).get("door_lock_relay_status", "?")
    rule = r.get("data") if isinstance(r.get("data"), dict) else r
    rtype = (rule or {}).get("type") or "-"
    return f"relay={relay:<7} rule={rtype} {when((rule or {}).get('ended_time'))}".rstrip(), r

status, listing = call("GET", "/doors")
if status != 200:
    sys.exit(f"GET /doors returned HTTP {status}: {listing}")
doors = [d for d in listing.get("data") or [] if d.get("is_bind_hub")]

if args[0] == "list":
    for d in doors:
        print(f"  {d['name']:<28} {state(d)[0]}")
    sys.exit(0)

key = args[0].lower()
matches = [d for d in doors if d["id"] == args[0] or d["name"].lower() == key]
if not matches:
    matches = [d for d in doors if key in d["name"].lower()]
if len(matches) != 1:
    names = ", ".join(d["name"] for d in matches) or "none"
    sys.exit(f"'{args[0]}' matches {len(matches)} hub-bound doors ({names}); be more specific")
door = matches[0]

text, raw = state(door)
print(f"{door['name']}  ({door['id']})")
print(f"  before: {text}")
print(f"  raw lock_rule response: {json.dumps(raw)}")
if len(args) == 1:
    sys.exit(0)

rule = args[1]
if rule not in RULES:
    sys.exit(f"unknown rule '{rule}'; one of: {', '.join(sorted(RULES))}")
body = {"type": rule}
if rule == "custom":
    if len(args) < 3 or not args[2].isdigit() or int(args[2]) < 1:
        sys.exit("custom needs a whole number of minutes, e.g.: custom 10")
    body["interval"] = int(args[2])

try:
    typed = input(f"Send {json.dumps(body)} to '{door['name']}'? Type the door name to confirm: ")
except EOFError:
    typed = ""
if typed.strip().lower() != door["name"].lower():
    sys.exit("not confirmed; nothing sent")

t0 = time.monotonic()
status, resp = call("PUT", f"/doors/{door['id']}/lock_rule", body)
elapsed = time.monotonic() - t0
print(f"  PUT {rule}: HTTP {status} in {elapsed:.1f} s  {json.dumps(resp)}")
time.sleep(2)
print(f"  after:  {state(door)[0]}")
PY
)
python3 -c "$PROGRAM" "${UNIFI_HOST:-192.168.1.1}" "$@"
