# MeshCore Repeater Report Engine

The report engine allows a repeater node to automatically send messages to a channel based on sensor readings or a fixed schedule — without any user interaction. Rules are stored in JSON format on SPIFFS/LittleFS and survive reboots.

> **Note:** The node name is automatically prepended to all outgoing messages — e.g. `DK-REP-01: 3742mV`. No template token is needed for this.

---

## Command Reference

### `report add`

Adds a new rule. Rules are evaluated every 60 seconds.

```
report add <trigger> /<interval> @<channel> [at:HH:MM] [@scope:<region>] [@zerohop] ["message"]
```

| Field | Description |
|---|---|
| `<trigger>` | What causes the rule to fire — see [Triggers](#triggers) |
| `/<interval>` | Minimum seconds between sends — `1800` (30 min) to `31536000` (one year) |
| `@<channel>` | Destination channel — see [Channels](#channels) |
| `at:HH:MM` | Optional time of day to fire (UTC) — see [Time of Day](#time-of-day) |
| `@scope:<region>` | Optional region scope name (e.g. `denmark`). The region must exist on the node |
| `@zerohop` | Optional — send to direct neighbors only, no flood — see [Zero-Hop](#zero-hop) |
| `["message"]` | Optional message template in double quotes — see [Template Tokens](#template-tokens). Defaults to `{value}{unit}` if omitted |

The `at:`, `@scope:` and `@zerohop` tokens are optional and can appear in any order after the channel. `at:` may also be placed before the channel. Anything that is not recognised, such as a misspelled option or a message without quotes, is rejected with an error.

---

### `report list`

Lists rules in a compact paged format. Due to the 160-byte remote CLI limit, a maximum of 2 rules are shown per page.

```
report list          — page 1
report list 2        — page 2
report list d<n>     — full detail for rule n
```

Compact output example (2 rules per page):
```
p1/2:
1:on report:bat/3600 @h:alertchan
2:off bat<3400/1800 @p:b8da.. 08:00 @s:denmar
```

Detail output example (`report list d1`):
```
1:on report:bat/3600s at:08:00 @private:b8da52900c881c97aea2ca8327681411 @scope:denmark "Bat: {value}{unit}"
```

In compact view: `@h:` = hash channel, `@p:` = first 4 chars of private key + `..`, `@s:` = first 6 chars of scope name, `@zh` = zero-hop.

> **Note:** When connected via serial, full output is shown without paging. Builds with Ethernet always use the paged format.

---

### `report del <n>`

Deletes the rule at index `n` (1-based). Subsequent rules are renumbered.

```
report del 1
```

---

### `report clear`

Deletes all rules. The boot message (`report boot`) and the `batt_fwd` setting are not affected — use `report boot clear` and `report batt_fwd off` for those.

```
report clear
```

---

### `report test <n>`

Sends rule `n` immediately, regardless of whether it is enabled, its trigger condition, interval or `at:` time. Only that rule is sent; other rules are not evaluated. The message contains the current measured value. The normal schedule of the rule is not affected. If there is no valid reading for the rule (sensor missing, battery reads 0 mV, or noise floor not calibrated yet), an error is returned and nothing is sent. Useful for verifying channel setup and message formatting.

```
report test 1
```

---

### `report enable <n>` / `report disable <n>`

Enables or disables rule `n` without deleting it.

```
report enable 2
report disable 2
```

---

## Triggers

### Condition triggers

Fire as long as the measured value is below/above the threshold, at most once per interval. Built-in triggers take whole numbers as thresholds. A rule is skipped while there is no valid reading: a battery reading of 0 mV, a noise floor of 0, or no temperature sensor.

| Trigger | Description | Unit |
|---|---|---|
| `bat<XXXX` | Battery voltage below threshold | mV |
| `bat>XXXX` | Battery voltage above threshold | mV |
| `temp<XX` | Temperature below threshold | °C (integer) |
| `temp>XX` | Temperature above threshold | °C (integer) |
| `noise>XX` | Noise floor above threshold | dBm (negative integer) |
| `noise<XX` | Noise floor below threshold | dBm (negative integer) |

Examples:
```
bat<3400      fires if battery is below 3400 mV
bat>4250      fires if battery is above 4250 mV
temp<-10      fires if temperature is below -10°C
temp>60       fires if temperature is above 60°C
noise>-90     fires if noise floor is above -90 dBm
noise<-110    fires if noise floor drops below -110 dBm
```

### Periodic triggers

Fire unconditionally on every interval, regardless of value.

| Trigger | Description |
|---|---|
| `report:bat` | Report current battery voltage |
| `report:temp` | Report current temperature |
| `report:noise` | Report current noise floor |

Examples:
```
report:bat      send battery voltage every interval
report:temp     send temperature every interval
report:noise    send noise floor every interval
```

---

## Attached Sensors

Any sensor that the node includes in its telemetry (CayenneLPP) can be used in rules, both as a condition and as a periodic report.

### `report sensors [page]`

Lists the current readings, as `<channel>:<type>=<value><unit>`:

```
report sensors
  →  1:volt=3.90V 2:temp=21.5C 2:hum=48.5% 3:volt=11.40V 3:curr=0.120A 1:temp=31.0C
```

Long lists are split into pages; the last line shows the command for the next page.

### Using a sensor in a rule

| Trigger | Description |
|---|---|
| `report:lpp<n>.<type>` | Report the reading every interval |
| `lpp<n>.<type><X` | Reading below threshold |
| `lpp<n>.<type>>X` | Reading above threshold |

`<n>` is the channel shown by `report sensors`. Leave it out (`lpp.hum`) to use the first sensor that has the given type. Thresholds may have decimals.

```
report add report:lpp2.hum /3600 @hash:alertchan "Humidity: {value}{unit}"
report add lpp3.volt<11.5 /1800 @hash:alertchan "Solar battery low: {value}{unit}"
report add lpp.pres<980 /3600 @hash:alertchan "Low pressure: {value}{unit}"
```

| Type | Reading | Unit | Resolution |
|---|---|---|---|
| `temp` | Temperature | C | 0.1 |
| `hum` | Relative humidity | % | 0.5 |
| `pres` | Barometric pressure | hPa | 0.1 |
| `volt` | Voltage | V | 0.01 |
| `curr` | Current | A | 0.001 |
| `power` | Power | W | 1 |
| `energy` | Energy | kWh | 0.001 |
| `lux` | Luminosity | lux | 1 |
| `dist` | Distance | m | 0.001 |
| `alt` | Altitude | m | 1 |
| `conc` | Concentration | ppm | 1 |
| `pct` | Percentage | % | 1 |
| `dir` | Direction | deg | 1 |
| `freq` | Frequency | Hz | 1 |
| `ain` / `aout` | Analog input / output | — | 0.01 |
| `din` / `dout` | Digital input / output | — | 1 |
| `presence` / `switch` | Presence / switch (0 or 1) | — | 1 |
| `gen` | Generic sensor | — | 1 |

GPS, accelerometer, gyrometer, colour and time readings cannot be used in rules.

> **Note:** Channel numbers are assigned in the order sensors are detected at boot. If a sensor is added, removed or fails, the numbers of the others may change. Check `report sensors` after changing hardware. If a rule's sensor is missing, the rule sends nothing.

---

## Time of Day

The optional `at:HH:MM` token restricts a rule to fire only at a specific time of day. Without it, the rule fires whenever the trigger condition is met and the interval has elapsed.

```
at:08:00      fire at 08:00 UTC
at:23:30      fire at 23:30 UTC
```

> **Note:** All times are UTC. Account for your local timezone offset when setting the time.

When using `at:`, set the interval to `86400` (24 hours) to fire once per day:

```
report add report:bat /86400 at:08:00 @hash:alertchan "Bat: {value}{unit}"
```

The rule engine evaluates every 60 seconds, so the message is normally sent within about a minute after the specified time, and at most 2 minutes after. It is sent at most once per day. An invalid time such as `at:25:00` is rejected.

`at:` can be combined with condition triggers to create a daily check at a specific time:

```
report add bat<3400 /86400 at:06:00 @hash:alertchan "battery low {value}{unit}"
```

---

## Channels

Two channel types are supported.

### Hash channel (`@hash:name`)

Sends to a public hashtag channel. The channel name must be entered **without** the `#` prefix — the `#` is added internally when deriving the channel key.

```
@hash:alertchan      sends to #alertchan
@hash:denmark        sends to #denmark
```

### Private channel (`@private:hexkey`)

Sends to a key-protected private channel. The key is a 32-character hex string (16 raw bytes), as shown in the companion app channel settings. Keys of any other length, or with non-hex characters, are rejected.

```
@private:b8da52900c881c97aea2ca8327681411
```

Since CLI commands are encrypted peer-to-peer, the key can be safely sent over LoRa via the CLI.

---

## Scope (optional)

If a region scope is specified, the packet is sent with a transport code matching that region. If omitted, `default_scope` is used as-is (which may be null, resulting in a plain unscoped flood).

```
@scope:denmark
@scope:sweden
```

The scope name must match a region name configured in the node's region map, otherwise the command is rejected. If the region is removed later, the message is sent with `default_scope`. `@scope:` and `@zerohop` are mutually exclusive — if `@zerohop` is set, scope is ignored.

---

## Zero-Hop

The optional `@zerohop` token sends the message only to direct neighbors — no flooding, no multi-hop routing. This saves duty cycle when the destination is always within direct range (e.g. a base station that is always a direct neighbor).

```
report add report:bat /3600 @hash:alertchan @zerohop "Bat: {value}{unit}"
```

> **Note:** Zero-hop provides no delivery guarantee — only neighbors that are actively listening at the moment of transmission will receive the message. No ACK, no retry.

`@zerohop` and `@scope:` are mutually exclusive. When `@zerohop` is set, scope is ignored.

---

## Template Tokens

The message field supports the following tokens, which are replaced at send time:

| Token | Replaced with | Example |
|---|---|---|
| `{value}` | The measured value (integer, or with decimals for attached sensors) | `3742`, `-103` or `48.5` |
| `{unit}` | The unit for the measured value | `mV`, `C`, `dBm`, or the unit of the attached sensor |

The node name is always prepended automatically — there is no `{node}` token.

Temperature is always reported in °C.

If no message is provided, the default template `{value}{unit}` is used.

Example messages and resulting output (node name = `DK-REP-01`):
```
"Bat: {value}{unit}"          →  "DK-REP-01: Bat: 3742mV"
"battery low {value}{unit}"   →  "DK-REP-01: battery low 3312mV"
"noise {value}{unit}"         →  "DK-REP-01: noise -103dBm"
"temp {value}{unit}"          →  "DK-REP-01: temp 42C"
```

---

## Storage

Rules, the boot message and the `batt_fwd` setting are all stored in one JSON file, `/report_rules.json`, on the filesystem. Changes made from the CLI are saved shortly afterwards from the main loop, not instantly. The format is human-readable and backward compatible — new fields added in future versions will default to safe values when loading older files.

If the file cannot be read (for example after a format change), all rules are dropped and must be added again; the boot message is restored if it could be read.

The old binary format (`/report_rules`, used before the JSON format) is no longer supported. Such a file is ignored, and the rules must be added again.

---

## Limits

| Parameter | Value |
|---|---|
| Maximum rules | 8 |
| Minimum interval | 1800 seconds (30 minutes) |
| Rules per list page | 2 (remote CLI) |
| Remote CLI reply limit | 160 bytes |
| Message template length | 63 bytes (letters such as æ, ø and å use 2) |
| Channel name length | 35 bytes (private key: exactly 32 hex characters) |
| Scope name length | 31 bytes |

---

## Examples

```
# Report battery every hour on #alertchan
report add report:bat /3600 @hash:alertchan "Bat: {value}{unit}"

# Report battery every day at 08:00 UTC
report add report:bat /86400 at:08:00 @hash:alertchan "Bat: {value}{unit}"

# Report battery to direct neighbors only (zero-hop)
report add report:bat /3600 @hash:alertchan @zerohop "Bat: {value}{unit}"

# Report noise floor every day at 06:00 UTC with region scope
report add report:noise /86400 at:06:00 @hash:alertchan @scope:denmark "Noise: {value}{unit}"

# Alert if battery drops below 3.4V (check every 30 min)
report add bat<3400 /1800 @hash:alertchan "battery low {value}{unit}"

# Daily battery check at 07:00 UTC — only alert if low
report add bat<3400 /86400 at:07:00 @hash:alertchan "battery low {value}{unit}"

# Alert if temperature exceeds 60°C
report add temp>60 /1800 @hash:alertchan "temp high {value}{unit}"

# Alert if noise floor drops below -110 dBm (possible radio issue)
report add noise<-110 /1800 @hash:alertchan "noise low {value}{unit}"

# Report noise floor every 2 hours on a private channel
report add report:noise /7200 @private:b8da52900c881c97aea2ca8327681411 "Noise: {value}{unit}"

# List rules — page 1
report list

# List rules — page 2
report list 2

# Show full detail for rule 1
report list d1

# Force rule 1 to fire immediately for testing
report test 1

# Disable rule 2 temporarily
report disable 2

# Delete rule 1
report del 1
```

---

## Boot Message

The boot message is sent once after startup (after a 15-second delay to allow the radio to be ready). It uses the same channel options as rules — hash channel, private channel, scope and zero-hop are all supported.

### `report boot set`

```
report boot set @<channel> [@scope:<region>] [@zerohop] [message]
```

If no message is provided, defaults to `"Rebooted"`. The options must come before the message if it is written without quotes.

Examples:
```
report boot set @hash:alertchan "Rebooted"
report boot set @hash:alertchan @scope:denmark "Rebooted"
report boot set @hash:alertchan @zerohop "Rebooted"
report boot set @private:b8da52900c881c97aea2ca8327681411 "Rebooted"
```

### `report boot clear`

Disables and clears the boot message.

```
report boot clear
```

### `report boot show`

Shows the current boot message configuration.

```
report boot show
```

Example output:
```
Boot: @hash:alertchan @scope:denmark "Rebooted"
```

> **Note:** The node name is automatically prepended — e.g. `DK-REP-01: Rebooted`. The boot message does not support `{value}` or `{unit}` tokens.

### Boot message template tokens

| Token | Replaced with | Example |
|---|---|---|
| `{reason}` | Reset reason from the board | `Power-on reset`, `Panic / exception reset` |

If `{reason}` is not in the message, the reset reason is not appended. Examples:

```
report boot set @hash:alertchan "Rebooted: {reason}"
  →  "DK-REP-01: Rebooted: Power-on reset"

report boot set @hash:alertchan "Boot OK"
  →  "DK-REP-01: Boot OK"

report boot set @hash:alertchan "{reason}"
  →  "DK-REP-01: Panic / exception reset"
```

---

## Battery Forwarding State Reporting

The report engine can monitor the battery forwarding state and automatically send a message whenever it changes — i.e. when packet forwarding is suspended or resumed due to low battery.

The message is sent on the boot channel (`report boot set` must be configured). No separate channel is configured for this feature.

### `report batt_fwd on`

Enables battery forwarding state reporting. When enabled, a message is sent each time the state changes:

```
DK-REP-01: Bat fwd SUSPENDED (3312mV)
DK-REP-01: Bat fwd RESUMED (3851mV)
```

The current state is sampled at the moment reporting is enabled, to avoid a false trigger on the next evaluation cycle.

### `report batt_fwd off`

Disables battery forwarding state reporting.

### `report batt_fwd`

Shows whether battery forwarding state reporting is currently enabled:

```
batt_fwd report: on
batt_fwd report: off
```

### Persistence

The `batt_fwd` on/off setting is persisted in `/report_rules.json` along with the other rules and boot config. It survives reboots.

### Example

```
# Enable battery forwarding state reporting
report batt_fwd on

# Check current state
report batt_fwd

# Disable
report batt_fwd off
```

---

## Channel Type Summary

| Token | Type | Description |
|---|---|---|
| `@hash:name` | Hash channel | Public hashtag channel — `#name` |
| `@private:hexkey` | Private channel | Key-protected channel (32 hex chars) |

Both channel types support `@scope:` and `@zerohop`. `at:HH:MM` can only be used in rules, not in the boot message.