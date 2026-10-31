# UniFi Access Lockdown Controller — M5Stack M5UnitPoEP4

A wired button on **G44** puts UniFi Access into lockdown. While the button is
held:

- **Open doors are locked.** A door on an unlock schedule ignores badge
  policies entirely, so clearing policies alone would leave it standing open.
  Every hub-bound door's lock rule is read, and a door in an unlock window, on
  a timed unlock or set to keep-unlocked gets `lock_rule: lock_now`, which ends
  that and returns the door to normal badge operation. A window that opens
  later in the lockdown is ended again within about 30 seconds.
- **Only the exempt policies still open doors.** Every access policy except
  the configured exempt policies has its door / door-group resources cleared.

When the button is released the policies are written back from a snapshot,
and each door the lockdown locked is put back the way it would have been: a
door whose unlock window is still running is reopened for the rest of it
(`lock_rule: custom`), a keep-unlocked rule is reinstated, and the rest are
left to their schedules. The schedules themselves are never modified.

`keep_lock` and UniFi's own emergency lockdown were both tried first; both
refuse *every* badge, exempt ones included. See
[What we learned about the UniFi Access API](#what-we-learned-about-the-unifi-access-api).

Everything is driven from the USB serial console. Configuration and logs live in
flash and survive power cycles.

---

## Files

| File | Purpose |
| --- | --- |
| `UniFiLockdownFirmware.ino` | `setup()` / `loop()` wiring |
| `hw_config.h` | **Pin map and build constants — verify this first** |
| `Logger.{h,cpp}` | Serial mirror + rotating log files in LittleFS |
| `Config.{h,cpp}` | NVS-backed parameters, validation and metadata |
| `ButtonInput.{h,cpp}` | Debounced G44 input, NO/NC handling, test override |
| `StatusLed.{h,cpp}` | Non-blocking blink-pattern player |
| `Net.{h,cpp}` | PoE Ethernet bring-up, link events, SNTP |
| `UnifiAccess.{h,cpp}` | UniFi Access developer API client |
| `Lockdown.{h,cpp}` | Snapshot / clear / restore state machine |
| `Console.{h,cpp}` | Serial command parser and help output |
| `../scripts/setup-arduino-cli.sh` | Installs arduino-cli, the esp32 core and ArduinoJson |
| `../scripts/build.sh` | Compiles and/or uploads from the command line |
| `../scripts/backup-policies.sh` | Read-only backup of every access policy |
| `../scripts/backup-doors.sh` | Read-only backup of every door and its current lock rule |
| `../scripts/restore-policies.sh` | Restores policy door bindings from a backup without the device; dry run unless `--commit` |
| `../scripts/door-rule.sh` | Shows or sets the lock rule on one door, for testing what a rule does |
| `../scripts/set-device-token.sh` | Writes the API token from the macOS Keychain onto the device |

Arduino requires a sketch's `.ino` file to be named after its containing
folder, so the sketch file is `UniFiLockdownFirmware.ino`, not
`UniFiLockdown.ino`.

---

## Before the first flash — things to verify

These are the parts I could not confirm against your exact hardware and
controller. Each is isolated so it is a small edit.

**1. Pin map (`hw_config.h`, VERIFY block).** Set from M5Stack's published Unit
PoE-P4 pin map, but not yet confirmed on hardware. Check against the schematic
for your board revision. If the unit fronts the PHY over SPI instead of RMII,
set `ETH_IFACE_MODE` to `ETH_IFACE_SPI` and fill in the SPI pins. The button pin
(G44) is per your requirement and needs no change.

- **Status LED** is driven as a plain GPIO on **G15** (the green channel of the
  onboard RGB LED, which is three discrete GPIOs — G15 green, G16 blue, G17 red
  — not an addressable part). G45 is the onboard *user button*, so nothing
  drives it. If the LED reads inverted, set `STATUS_LED_ACTIVE_HIGH` to 0.
- **PHY address** is `ETH_PHY_ADDR_AUTO`, so the strap address is discovered by
  scanning the MDIO bus rather than assumed.

`ETH_CLOCK_MODE` is already fixed to `EMAC_CLK_EXT_IN` for this reason: on
ESP32-P4, `eth_clock_mode_t` is `emac_rmii_clock_mode_t` from the IDF, a
different enum from classic ESP32's GPIO-numbered one — `ETH_CLOCK_GPIO0_IN`
doesn't exist on P4 and fails to compile. `EMAC_CLK_EXT_IN` (PHY drives the
RMII clock, P4 reads it in) is the P4 equivalent of the original intent.

**2. UniFi Access data model.** In UniFi Access an *access policy* carries a
`resources` array — the doors and door groups it applies to — and policies are
assigned to users and user groups. So "remove all policies from all doors" is
implemented as "clear each policy's `resources` array", and restore writes those
arrays back. That preserves the policies themselves, their names and their
schedules; only the door bindings move. If your controller models this
differently, `UnifiAccess.cpp` is the only file that needs to change.

**3. API endpoints and token.** The client uses these, on port 12445, with
the permission each needs according to the UniFi Access API reference:

| Call | Permission |
| --- | --- |
| `GET /api/v1/developer/access_policies` | `view:policy` |
| `PUT /api/v1/developer/access_policies/{id}` | `edit:policy` |
| `GET /api/v1/developer/doors` | `view:space` |
| `GET /api/v1/developer/doors/{id}/lock_rule` | `view:space` |
| `PUT /api/v1/developer/doors/{id}/lock_rule` | `edit:space` |

In the UniFi Access token dialog that is **Access Policy (edit)** and
**Locations (edit)**: "space" in the reference is "Locations" in the UI.
Nothing else is needed; in particular Locations (view) is **not** enough, since
every lock-rule change is then refused (HTTP 401) and scheduled-open doors stay
open through a lockdown. A token's permissions cannot be changed after it is
created, so a token missing one has to be replaced. Lock-rule calls need UniFi
Access 1.24.6 or newer. Before trusting the device with live doors, work through
[Validating on the live controller](#validating-on-the-live-controller).

**4. Why the log is rotating files, not a ring buffer (fixed; do not undo).**
`Logger.cpp` originally implemented the log as random-access `seek()` +
`write()` into a pre-allocated 1 MiB file. That bricked the boot. LittleFS is
copy-on-write and stores files as CTZ skip-lists, so an in-place write in the
middle of a large file rewrites a large part of the block chain. Measured on
real M5UnitPoEP4 hardware (esp32 core 3.3.11, 3 MB filesystem partition):

| Operation on a 1 MiB LittleFS file | Measured cost |
| --- | --- |
| Sequential append, 256-byte writes | ~3 s for the whole 1 MiB (fine) |
| `seek()` + `write()` of **200 bytes** mid-file | **4.7 s** |
| Same, second time | **5.2 s** |
| Same, third time | did not complete |

The device pre-allocated fine, then each of the first log flushes stalled for
seconds and churned flash until the partition was exhausted
(`esp_littlefs: ... No more free space`), wedging about 12 seconds into boot —
deterministically, from a fully erased chip, at every partition size tried.

This was a design bug here, **not** a platform or LittleFS defect: sequential
writes of the same size on the same hardware are fine, and per-file overhead is
a constant 12 KB. LittleFS is simply not a backing store for a random-access
ring buffer. See
[littlefs #1054](https://github.com/littlefs-project/littlefs/issues/1054) and
[DESIGN.md](https://github.com/littlefs-project/littlefs/blob/master/DESIGN.md).

It is now a rotating set of append-only files (`LOG_DIR`, `LOG_FILE_BYTES`,
`LOG_MAX_FILES`), which only ever appends to the newest file and deletes whole
old ones — both operations LittleFS handles well. File size was picked by
measurement, appending 2 KiB at a time (the real flush size) at steady state:

| File size | Files | Append avg | Append worst | Rotate avg | Rotate worst |
| --- | --- | --- | --- | --- | --- |
| 32 KiB | 32 | 33.1 ms | 358 ms | 69.1 ms | 478 ms |
| 64 KiB | 16 | 18.4 ms | 208 ms | 37.8 ms | 227 ms |
| **128 KiB** | **8** | **17.8 ms** | **147 ms** | **28.2 ms** | **162 ms** |
| 256 KiB | 4 | 26.1 ms | 125 ms | — | — |

It is a U-curve: below ~64 KiB the cost of scanning directory entries
dominates, above ~128 KiB the per-file append cost takes over. 128 KiB x 8 sits
at the bottom. Note this means logs roll off in whole 128 KiB files, so the
retained log sits between ~896 KiB and 1 MiB rather than at exactly 1 MiB.

---

## Board and library setup

### Option A — arduino-cli (scripted)

```bash
./scripts/setup-arduino-cli.sh                       # one-time: installs arduino-cli, the esp32 core, ArduinoJson
./scripts/build.sh compile                            # compile only
./scripts/build.sh upload /dev/cu.usbmodem2101        # compile + flash (use your board's port)
```

See `scripts/build.sh` for the exact FQBN and board options used, and why.
There is no dedicated M5UnitPoEP4 entry in the esp32 core's board list, but
this firmware has no M5Stack SDK dependency (no `M5Unified.h` / `M5.begin()`)
— it's built entirely on `ETH.h` / `Network.h` / `LittleFS` from the esp32
core — so the generic **ESP32P4 Dev Module** (`esp32:esp32:esp32p4`) FQBN is
the correct target.

### Option B — Arduino IDE

1. **Boards Manager** — install *esp32 by Espressif Systems*, **v3.1.0 or
   newer** (ESP32-P4 support and the `ETH.h` / `Network.h` APIs used here).
2. **Board** — select **ESP32P4 Dev Module** (see note above on why there's
   no M5-specific entry to pick instead).
3. **Library Manager** — install **ArduinoJson v7.x** (Benoit Blanchon). No
   other third-party libraries are needed; `LittleFS`, `Preferences`, `ETH`,
   `HTTPClient` and `NetworkClientSecure` all ship with the core.
4. **Partition scheme** — the retained log measures ~1.22 MB on flash for
   1 MiB of log text (LittleFS overhead is ~17%), so the filesystem partition
   needs to be comfortably above that. "No OTA (2MB APP/2MB SPIFFS)"
   (`no_ota`) is what `scripts/build.sh` uses: the app no longer fits the 1 MB
   slot of "No OTA (1MB APP/3MB SPIFFS)", and the board's own default only
   gives ~1.5 MB of filesystem. LittleFS mounts the SPIFFS-type partition; do
   not pick an esp_sr or FATFS scheme.
5. **USB CDC On Boot** — enable it, so the console appears on the native USB
   port and the device can tell when a terminal opens the port. Confirmed via
   hardware test: without this, `Serial` produces no output on the native USB
   port at all.
6. **USB Mode** — select **Hardware CDC and JTAG**. The P4's default (USB-OTG /
   TinyUSB) routes `Serial` to a controller the USB-C port is not wired to, and
   the console is silent.

Logs are written to `/logs` as rotating files; nothing is pre-allocated, so
first boot is not slow.

**Reading the serial console on macOS.** The USB-Serial-JTAG port resets the
chip whenever RTS is high while DTR is low (`rst:0x17 CHIP_USB_UART_RESET`), and
macOS raises both lines on open, so most ways of opening the port reset the
board, sometimes straight into ROM download mode (`boot:0x204 ... waiting for
download`). Plain `cat`/`screen` hit this. What works reliably is opening with
DTR high and RTS low, so the reset condition never occurs:

```python
import serial
s = serial.Serial(); s.port = "/dev/cu.usbmodem2201"; s.baudrate = 115200
s.dtr = True; s.rts = False   # set before open(): no reset, console attaches live
s.open()
```

If the board does land in download mode, `esptool --chip esp32p4 --port <port>
--after watchdog-reset chip-id` boots it back into the app without touching the
BOOT button. Reading NVS with `esptool read-flash 0x9000 0x5000` still works
when the console is unavailable.

---

## Wiring the button

G44 is configured `INPUT_PULLUP`, so wire the contact between **G44 and GND**.

- `config set button no` — normally open. Idle reads HIGH, pressing shorts to
  GND. This is the default.
- `config set button nc` — normally closed. Idle reads LOW, pressing opens the
  circuit. Use this if you want a cut wire to trigger a lockdown rather than go
  unnoticed.

**Changing the switch type is itself a trigger risk.** Between swapping the
switch and changing the mode, the wiring and the mode disagree, and that reads
as a press: a real lockdown. The console refuses a `config set button` that
would read as pressed with the switch as wired now, and refuses
`test_lockdown_clear` while a "released" simulation is masking a pressed
switch (`test_lockdown_clear force` overrides). The safe order:

1. `test_lockdown_lift` — the lockdown now follows a simulated "released".
2. Swap or rewire the switch.
3. `config set button nc` (or `no`).
4. `status` — check the button line shows the hardware **released**; pressing
   the switch should log `hardware button PRESSED` and do nothing else.
5. `test_lockdown_clear`.

The simulation lives in RAM: a power cut during steps 2–4 ends it, so do this
with the device on stable power.

Debounce is 50 ms (`BUTTON_DEBOUNCE_MS`). The state at boot is not taken from
a read at init, which has been seen to read LOW (pressed) after a USB or
watchdog reset; it settles after the first stable debounce window in `loop()`,
and the lockdown takes no action of either kind until then.

---

## Configuration

Over the serial console:

```
config set unifi_ip 192.0.2.10
config set unifi_api_key <token from the UniFi Access console>
config set lockdown_exempt_policy_ids 6b1f2c40-0e4a-4a11-9d0e-2f7a9c5b1234,9c0d11a2-3e55-4f00-8a21-77b1c2d3e4f5
```

| Parameter | Meaning |
| --- | --- |
| `button` | `no` (normally open, default) or `nc` (normally closed) |
| `unifi_ip` | Controller IPv4 address |
| `unifi_hostname` | Controller DNS name |
| `unifi_use_hostname` | `true` to address by hostname, `false` (default) to use the IP |
| `unifi_api_key` | UniFi Access API token, with Access Policy (edit) and Locations (edit) |
| `lockdown_exempt_policy_ids` | Comma-separated policies left in force during a lockdown |

Every policy that is *not* on the exempt list is cleared, so the list must name
each policy that has to keep working during a lockdown — typically the security
team's policy and an admin policy. Two things to check before go-live:

- **Schedules ride along.** An exempt policy still grants only what its own
  schedule allows. If the security team's policy is not on an *Always* schedule,
  a 2 AM lockdown locks them out too.
- **Built-in policies.** If the controller refuses API edits to a built-in
  policy that is not exempt, engage fails partway and sits in `PARTIAL`. The fix
  is to add that policy's ID to the exempt list.

Required set: `unifi_api_key`, `lockdown_exempt_policy_ids`, and **either**
`unifi_ip` **or** `unifi_hostname` depending on `unifi_use_hostname`. `button`
and `unifi_use_hostname` have defaults and are never "missing".

Until the required set is populated the device stays idle — it will not touch
the controller even if the button is pressed — and the LED runs the
unconfigured pattern.

`unifi_api_key` is marked secret. `config get unifi_api_key` reports
`<set, N characters, hidden>` and never the value; the token is likewise never
written to the log or echoed in an error. It is stored in NVS, which is **not
encrypted by default** — enable NVS encryption / flash encryption if the device
sits somewhere physically accessible.

---

## Console commands

| Command | Behaviour |
| --- | --- |
| `help`, `?` | Status + command list + parameter summary + whether config is complete |
| `status` | Status block only, including how many doors a lockdown is holding |
| `policies` | Lists every controller access policy: ID, name, door-binding count, and whether it is exempt |
| `getlogs` | Streams every retained log file, oldest line first |
| `clearlogs` | Deletes every retained log file |
| `config get` | Every parameter: description, sample, current value, required-ness |
| `config get <parameter>` | One parameter |
| `config set <parameter> <value>` | Validates, stores, then prints the same block a `get` would. `config set button` is refused if the switch as wired would read as pressed in the new mode (see Wiring the button) |
| `test_lockdown_set` | Simulates the button being **pressed** |
| `test_lockdown_lift` | Simulates the button being **released** |
| `test_lockdown_clear [force]` | Drops the simulation, follows G44 again. Refused while a "released" simulation masks a pressed switch, unless `force` |

`config set` with no parameter, or a parameter with no value, returns an error
followed by the help dialog. Unknown parameters and unknown commands do the
same.

The help dialog is also sent automatically when a terminal opens the serial
port. On native USB CDC this fires each time a client connects; on a plain UART
there is no connect signal, so it is sent once at boot.

**`test_lockdown_clear` is not in your original list.** Without it the device
stays stuck on the simulated state after a test, ignoring the real button, so I
added it as the way back. Drop it from `Console.cpp` if you would rather a
reboot be the only exit.

---

## LED patterns

| Situation | Pattern |
| --- | --- |
| Configured and active | 0.5 s on, 3 s off |
| Configuration incomplete | 0.25 s on, 0.25 s off, 0.25 s on, 1 s off |

The pattern player in `StatusLed.cpp` takes an arbitrary list of on/off steps,
so adding a third pattern (a fast error blink, say) is a two-line change. I left
only the two you specified wired up.

---

## What happens on a press

1. **Safety check.** `GET /access_policies` (filtered to `id`, `name`,
   `schedule_id` and `resources`), and every ID in `lockdown_exempt_policy_ids`
   must be among the results, with at least one listed. Otherwise **nothing is
   changed** — no door locked, no policy cleared — since a typo there would
   strip a policy meant to survive. The failure is logged and retried.
2. **Doors and policies, at the same time.** The policy list fetched for the
   safety check is written to `/policies.json` (temp file and rename), then
   every door and every non-exempt policy is handled on one pool of up to 8
   worker tasks (`UNIFI_DOOR_WORKERS`). Each in-flight call holds a TLS
   session of ~60 KB. The Arduino core builds mbedTLS to allocate from
   internal RAM only, where six sessions at once ran it out (2026-10-31), so
   at boot the firmware points mbedTLS at the board's 32 MB PSRAM
   (`unifiBegin`; the build sets `PSRAM=enabled`). Without PSRAM the pool
   falls back to four workers (`UNIFI_TLS_HEAP_BYTES`). Each failed attempt
   of a transition halves the pool again, and a call that could not connect
   is retried twice. The console's read-only `doors` command reads every
   door in parallel and prints the timings. Doors
   that were unlocked when the door list was last fetched go first, then the
   policies, then the remaining doors. Both sides only take access away, so
   running them together is safe and the press takes as long as the slower
   side rather than both.

   The hub-bound door list, with each door's relay state, is refreshed every
   60 s (`DOOR_CACHE_REFRESH_MS`) on a background task, so a press neither
   waits 2–6 s for `GET /doors` nor stalls behind a refresh. For each door:
   - `GET /doors/{id}/lock_rule`.
   - If the door is open (`schedule`, `custom` or `keep_unlock`), the door, that
     rule and when it was due to end go into the door snapshot in NVS
     **before** the door is touched. A `schedule` door also has its relay read
     (`GET /doors/{id}`): one still locked inside its window (a "first person
     in" schedule waiting for its badge) is not open and is left alone, so the
     lift never unlocks it. On the press itself that read is skipped for a
     door the door list showed unlocked less than 90 s ago
     (`DOOR_RELAY_TRUST_MS`).
   - `lock_now`, then the rule is read back. A door still open (what `lock_now`
     does to `keep_unlock` is undocumented) is `reset`, which drops its rule,
     and locked again.
   - A door whose rule cannot be read is locked anyway, with nothing recorded
     to reopen.

   Doors already locked are left alone: who can badge through them is now
   purely a matter of policy.
   - Each non-exempt policy is `PUT` back with an empty `resource` array.
3. **While the lockdown holds**, every door is re-read every 30 s
   (`LOCKDOWN_SUPERVISE_MS`). A release stops that re-check at once instead
   of waiting for it to finish. A door that has entered a new unlock window is
   locked again, and its reopen time moves to the end of that window. A
   `custom` or `keep_unlock` rule that a *person* sets during the lockdown, an
   admin letting responders in for instance, is left alone and logged once.

Past the safety check, a failure on one door stops neither the other doors
nor the policies. The
engage is retried with backoff (5 s, 10 s, 30 s, then 60 s) until everything
holds, and `status` reports `PARTIAL` meanwhile. Lock calls take 1–7 s each on
the live controller depending on the door hub; one at a time, 21 doors took
114 s (2026-10-25). With doors checked four at a time and policies cleared
afterwards, the 2026-10-31 press took 19 s, the last open door locked 11 s in.
The log's `LOCKDOWN ENGAGED in N ms` and `LOCKDOWN LIFTED in N ms` lines give
the time for each transition.

**On release**, the doors in the door snapshot and the policies in
`/policies.json` are put back together, on the same worker pool, door calls
first. The policies are then **read back**: the snapshot is deleted only once
every non-exempt policy's door bindings match it, since the controller has
acknowledged a write with SUCCESS while storing nothing. A mismatch keeps the
snapshot and the restore is retried. Each door is put back like this:

- a rule set during the lockdown (`keep_lock`, `custom`, `keep_unlock`) stands;
- a recorded `keep_unlock` is put back;
- a door whose unlock window, or timed unlock, is still running is reopened
  with `custom` for the minutes left, rounded down. It locks when its window
  would have ended, and later windows run as configured. If the controller
  refuses that long an unlock, 8 hours is tried instead
  (`UNIFI_CUSTOM_UNLOCK_FALLBACK_MIN`); the rule is read back and a shortened
  unlock is logged. A recorded window end more than 24 hours away
  (`UNIFI_REOPEN_MAX_MIN`) is not trusted, and the door stays locked;
- anything else is left locked, to its schedule.

If the device clock has not been set by SNTP a door is left locked rather than
reopened for a guessed time.

**Two snapshots are the source of truth for "this device has modified the
controller"**, and both persist across reboots: `/policies.json` on LittleFS,
and the door list under `lockdownst/doorsnap` in NVS. So:

- Power loss mid-lockdown, then reboot with the button still held → the
  snapshots are reused, not overwritten, and a door pass runs straight away.
- Power loss mid-lockdown, then reboot with the button released → the policies
  are restored and the doors put back once the link is up.
- A failed API call part-way through a transition leaves the snapshots in place
  and retries with backoff, so a controller reboot or a flapping link does not
  strand the doors.
- Releasing the button restores whenever *any* snapshot exists, even if the
  engage never finished.

If `/policies.json` becomes unreadable the device refuses to delete it and says
so; the policies then have to be restored by hand, e.g. with
`scripts/restore-policies.sh`. If the door snapshot becomes unreadable the
locked doors stay locked until their next window, which fails secure.

**Upgrading from 1.1.x mid-lockdown.** 1.1.x put every door on `keep_lock` and
kept no door snapshot. A policy snapshot without a door snapshot is taken to
mean exactly that, and on release every door on `keep_lock` is `reset`, as
1.1.x would have done. Flash only while `status` shows `NORMAL` all the same.

---

## What we learned about the UniFi Access API

Section numbers refer to the UniFi Access API reference (change log through
v4.2.16). "Observed" means seen on the live UDM-Pro.

| Finding | Source |
| --- | --- |
| The policy write body's field is `resource` (singular); GET returns `resources`. Sending `resources` stored the policy with **no doors** and still returned SUCCESS. | Observed 2026-09. §5.3 says an omitted field leaves a policy unchanged, which is not what happened |
| List endpoints answer chunked HTTP/1.1, which the streaming JSON parser cannot read, so they are requested as HTTP/1.0 | Observed |
| `keep_lock` holds a door locked and refuses **every** badge, exempt ones included | Observed 2026-10. §7.10 only says it sets "keep locked" |
| The emergency lockdown (`PUT /doors/settings/emergency`) covers every door and also refuses exempt badges; nobody can be exempted from it | Observed 2026-10; §7.12 |
| `lock_now` ends an active unlock window and any temporary unlock; `lock_early` ends only the window; `reset` ends a temporary unlock and does not apply to `lock_early`; `custom` unlocks for `interval` minutes | §7.10 |
| `GET /doors/{id}/lock_rule` returns the current rule (`schedule` meaning "in an unlock window now", `keep_lock`, `keep_unlock`, `custom`, `lock_early`) and its `ended_time` | §7.11 |
| No endpoint reads or writes door unlock schedules; the schedule endpoints are for access-policy schedules | §5.13–5.18 |
| A door can report `schedule` (in its unlock window) with its relay **locked**: Green Room and Stairs did, apparently "first person in" schedules | Observed 2026-10-31 |
| A door with no rule and no active window reports an empty `type` | Observed 2026-10-31 |
| `ended_time` on a `schedule` rule read as plausible window ends (12:15, 23:00, 23:59) | Observed 2026-10-31; to confirm against the configured schedules |
| No call sets a lock rule on several doors at once | §7.10 |
| Lock-rule PUTs took 6–7 s each against ~0.3 s for policy PUTs; 21 doors one at a time took 96 s | Observed |
| A token missing a permission got HTTP 401; the reference documents 403 | Observed |
| Tokens are 22 characters, and their permissions cannot be edited after creation | Observed; reference examples |

---

## Validating on the live controller

These are assumptions the firmware makes that the reference does not settle.
Test them with an empty building, on one door at a time with
`scripts/door-rule.sh`, an exempt badge and a non-exempt badge, before relying
on the button:

1. **`ended_time` on a `schedule` rule is the end of the current window.** The
   reopen time on release is computed from it. Read a door mid-window and
   compare with its configured schedule.
2. **After `lock_now` mid-window**, the door locks, the exempt badge opens it,
   the non-exempt badge is refused once its policy is cleared, and the next
   window still unlocks the door.
3. **`custom` reopens a door that `lock_now` locked**, and the door locks again
   when the interval runs out.
4. **`lock_now` on a `keep_unlock` door.** The firmware copes either way (it
   resets and retries), but the answer belongs in the table above.
5. **Parallel lock calls overlap on the controller.** Compare the `door pass:
   ... in N ms` log line with 6–7 s times the number of doors locked.
6. ~~What `GET lock_rule` returns for a door with no rule and no window.~~
   An empty `type` (observed 2026-10-31); treated as locked.
7. **The longest `custom` unlock the controller accepts.** The firmware asks
   for the whole rest of a window and falls back to 8 hours if refused; try
   `door-rule.sh <door> custom 600` and check the `ended_time` it reports.

"Back to normal" on release means: policies exactly as they were, schedules
never touched, and every door the lockdown locked behaving as its schedule
says. A reopened door shows `custom` rather than `schedule` in
`GET lock_rule` until its window would have ended, because the API has no way
to cancel the `lock_now` early-lock; after that it is back on its schedule.

Doors on a **"first person in"** schedule need a decision: reopening one with
`custom` on release skips waiting for the designated person to badge in.

---

## Tools and backups

All scripts read the token from `$UNIFI_TOKEN` and never put it on a command
line. Keeping it in the macOS Keychain avoids typing it, and keeps it out of
shell history:

```bash
security add-generic-password -U -a "$USER" -s unifi-access-token -w
export UNIFI_TOKEN=$(security find-generic-password -a "$USER" -s unifi-access-token -w)
```

Before any lockdown test, take both backups, then dry-run the restore against
the fresh policy backup. It should report `0 of N policies differ`, which
proves the token, the connection and the comparison all work:

```bash
./scripts/backup-policies.sh && ./scripts/backup-doors.sh
./scripts/restore-policies.sh policy-backup-YYYYMMDD.json
```

After the test, run the same dry run. Add `--commit` only if it shows
differences: it rewrites just the policies that differ and reads each one back,
because the controller has returned SUCCESS while storing nothing.

`scripts/set-device-token.sh` writes the Keychain token onto the device over a
console connection that does not reset the board, masking the console's echo.
Backup files hold the building's real door and policy IDs and are
git-ignored.

**If the device has link but never gets an address:** it sends DHCP Discovers
that reach the LAN, yet no offer comes back. This happened here because the
gateway was still filtering the factory MAC after a deliberate block, with no
trace of it in the UniFi client list. A build presenting a locally administered
MAC (branch `test/mac-override`) got an address at once.

---

## Logging

Every line goes to the serial port and into the newest file under `/logs`.
Lines carry a boot counter plus uptime until SNTP sets the clock, then a UTC
timestamp — so a dumped log tells you which power cycle a line came from.
Rotation happens on a flush boundary, so a line is never split across files.

Logged events: button edges (hardware and simulated), link up/down and DHCP
lease, every configuration change (parameter name only, for secrets), every
lockdown transition with policy counts, every door locked or put back and why,
and every API failure with the HTTP status.

Writes are staged in a 4 KB RAM buffer and flushed every 5 seconds or when the
buffer is half full, which keeps flash wear down; `getlogs` flushes first, so it
always shows everything. At most ~5 seconds of log is lost in a hard crash.

---

## Hardening notes

- **TLS is not verified.** UniFi controllers present a self-signed certificate,
  so `NetworkClientSecure::setInsecure()` is used. On a flat VLAN shared with
  the controller that is a reasonable trade; if this crosses any untrusted
  segment, pin the controller CA with `client.setCACert()` instead and add a
  parameter to carry it.
- **Least privilege.** Create the token with Access Policy (edit) and
  Locations (edit) only. Locations (edit) also allows unlocking any door
  remotely, and the token sits unencrypted in NVS (see Configuration), so
  physical access to the device is access to every door.
- **Blocking work.** Transitions run on the loop task; the door and policy
  calls are spread over worker tasks. The LED and the console pause for the
  length of a transition, and while a lockdown holds, for the door re-check
  every 30 s (21 reads over up to 8 workers). The button is still read during
  that re-check, and a release ends it early. The door-list refresh runs on
  its own task and pauses nothing.
- **USB serial.** With USB plugged into a computer that is not reading the
  port, a serial write blocks for about 2 s, which on 2026-10-31 made every log
  line cost ~6 s and stretched a release to almost 3 minutes. The log's serial
  echo is now skipped whenever it would block; the flash log keeps every
  line.
- No PHI or PII is stored on the device. The snapshot holds policy IDs, policy
  names and door/door-group IDs only — no user records. If your policy names
  embed personal information, treat `/policies.json` and `/logs` as
  sensitive.

---

# Initial Prompt for Claude

I'm programming an M5Stack M5UnitPoEP4 using the Arduino IDE. I want it to manage a UniFi Access policy at the press of a button. Here's a more specific requirement list:

## Functionality:

The button status, ethernet connection changes, and configuration changes should be logged on the serial port (as well as memory).
Logs and configuration should be in persistant memory, so they last between power cycles.
A `test_lockdown_set` message should simulate the button being pressed
A `test_lockdown_lift` message should simulate the button being released
The button will be connected via the G44 input.
When the device is active (and configured), a light should blink in a pattern: .5s on, 3s off
If not all required configuration parameters have been set, a light should blink in a pattern: .25s on, .25s off, .25s on, 1s off.
If not all required configuration parameters have been set, the device will wait until they have been set to activate.

## Button Behavior

When the button is pressed:
The current access policies of all doors/door groups are fetched and stored in memory
All current access policies except the configured `lockdown_access_policy_id` are removed from all doors/door groups

When the button is released:
The stored access policies are restored from memory and written to the appropriate doors/door groups

## Serial Port Interaction

A `getlogs` message should return a 1mb log stream. (logs should roll off when the size limit is reached)
A `help` message returns a list of commands and subcommands with descriptions. It should also inform the user whether the device has been appropriately configured
When a client connects to the serial port, the help dialog should automatically be sent

## Configuration

Configuration commands should be allowed to be sent over the serial port with this structure: `config set <parameter> <value>` or `config get <parameter>`
Calling `config get <parameter>` should return the value of the parameter, along with a description of what it does and a sample value.
Calling `config get` without a parameter should return the information for all parameters.
Calling `config set <parameter>` without a value, or calling `config set` without a parameter should return an error and the help dialog.
Calling `config set <parameter> <value>` should set the value then return the same information as a get on that parameter.

Available configuration parameters:

`button`: can be set to `nc` to assume the button is normally closed, or `no` to assume it's normally open
`unifi_ip`: the IP address to use for the unifi API calls
`unifi_hostname`: the hostname to use for the unifi API calls
`unifi_use_hostname`: set to `true` to use the hostname for the API calls. Otherwise the device will use the IP address.
`unifi_api_key`: The API key to authenticate on the UniFi Access API
`lockdown_access_policy_id`: the access policy ID to be set when the button is pressed
