# OTA commands

Look-up page for every `ota` command. For a walk-through see the [user guide](ota_user_guide.md), for the wire format
the [protocol document](ota_protocol.md).

- Send the commands on the USB console (115200 baud) or as remote admin, like any other
  [CLI command](cli_commands.md).
- They exist on repeaters, room servers and sensors built with OTA (ESP32, and nRF52 with this project's OTAFIX
  bootloader). A companion has none: update it over USB.
- A reply is at most 160 characters. A long one is cut at the end.
- Commands are lower case.
- `start ota` is something else: it opens the board's own Wi-Fi (ESP32) or Bluetooth (nRF52) update.

**What you fill in**

| Written as | Meaning |
|---|---|
| `<#>` | Row number in the last `ota ls`, e.g. `1` |
| `<mid8>` | Id of an update: 8 hex digits, e.g. `a1b2c3d4` |
| `<pubkey>` | Public key of a node: the first 12 hex digits or more |
| `<key>` | Public key of a signer: all 64 hex digits |
| `[...]` | Optional |

## Find a command

| I want to… | Command |
|---|---|
| **Look** | |
| See the firmware, download and state | [`ota`](#ota-status) |
| See updates nearby | [`ota ls`](#ota-ls) |
| See ids, hashes and what is served | [`ota stats`](#ota-stats) |
| See firmware hash, bootloader and largest delta | [`ota self`](#ota-self) |
| See all settings | [`ota config`](#settings) |
| **Update this node** | |
| Download an update from the list | [`ota get <#> flash`](#ota-get) |
| Install what was downloaded | [`ota install`](#ota-install) |
| Download and install in one go | [`ota update <mid8>`](#ota-update) |
| Stop and delete a download | [`ota cancel`](#ota-cancel) |
| Accept or undo an update on trial (ESP32) | [`ota boot ok`, `ota boot rollback`](#ota-boot) |
| Allow an update marked `[skipped: failed here]` again | [`ota boot clear`](#ota-boot) |
| **Update another node** | |
| Ask one node to update | [`ota nudge <pubkey> <mid8>`](#ota-nudge) |
| Serve updates from the computer | [`ota folder on`](#ota-folder) |
| Keep an update on this node for others | [`ota host <mid8>`](#ota-host) |
| Tell neighbours what this node offers | [`ota announce`](#ota-announce) |
| Stop offering the last installed delta | [`ota prev off`](#ota-prev) |
| **Let it happen by itself** | |
| Trust a signer | [`ota key add <key>`](#ota-key) |
| Download automatically | [`ota config autofetch signed`](#ota-config-autofetch) |
| Install automatically | [`ota config autoinstall trusted`](#ota-config-autoinstall) |
| Accept nudges | [`ota config push trusted`](#ota-config-push) |
| **Radio use** | |
| Limit the airtime | [`ota config airtime 10`](#ota-config-airtime) |
| Use a faster side channel | [`ota config fastlane 869.475 125 7 5`](#ota-config-fastlane) |
| Limit how far OTA travels | [`ota config hops 3`](#ota-config-hops) |
| Send in a region | [`ota config region <name>`](#ota-config-region) |

Got a reply you don't understand? See [Messages](#messages).

---

## Look

### ota status

**Usage:** `ota`, `ota status` · **Also:** `st`

Firmware hash and size, hardware, download, what is served, number of trusted keys, and target.

| Part of the reply | Meaning |
|---|---|
| `no download` | Nothing is being fetched |
| `download: downloading 12/55 (21%) id=… 340s` | Blocks received, share, id, seconds since the start |
| `download: ready to install` | Complete: run `ota install` |
| `paused (nobody offers it)` | Goes on by itself when someone offers it again |
| `install held (autoinstall off)` | A nudge asked to install: run `ota install` |
| `refused: …` | Why the update was not installed, see [Messages](#messages) |
| `shared:n` | Blocks picked up because another node asked for them |
| `hosting … for other nodes` | See [`ota host`](#ota-host) |
| `prev-delta:…` | The delta this node was updated with is offered to others |
| `serving:on (n)` | Number of updates offered |
| `bl:NONE` / `apply` / `apply+resume` | nRF52: the bootloader cannot install OTA / can / can, and survives a power cut |
| `+high` | nRF52: has the larger room for deltas |
| `blrc:XX` | nRF52: result of the last install, see [below](#nrf52-install-result-blrc) |
| `upd:…` | `ota update` or a nudge is pending. `+install` = will install, `(nudge)` = asked from outside |
| `nudges:n` | Nudges heard since boot. `(push off)` = they are ignored |
| `air:used up` | Waits for its [airtime share](#ota-config-airtime) to refill |

### ota ls

**Usage:** `ota ls` · **Also:** `neighbors`, `nbrs`, `updates`, `n`

Lists the updates heard nearby and asks around again. Run it once more after a few seconds for the new answers.

```
Updates nearby (2 src) — `ota get <#>` to download:
 1) v1.2.3 delta [yours] 3n 5s
 2) v1.2.0 full [hw 1A2B3C4D] 1n 12s
```

A row shows: number, version, kind (`full`, `delta`, `bootloader`), who it is for, how many nodes have it, seconds since
it was last heard, and a mark.

| Mark | Meaning |
|---|---|
| `[yours]` | For this board and role |
| `[your board]` | A bootloader for this board |
| `[hw XXXXXXXX]` | For another board or role: don't install it |
| `[?]` | The update does not say what it is for |
| `[downloading]` `[paused]` `[ready]` `[failed]` | State of this node's own download |
| `[skipped: older]` | Autofetch left it: lower version than this node runs |
| `[skipped: other base]` | A delta made from other firmware than this node runs |
| `[skipped: same fw]` | Already running it |
| `[skipped: same version]` | A full image of the version this node runs |
| `[skipped: full image]` | nRF52 cannot install full images |
| `[skipped: other one ready]` | A better one is downloaded and waits for `ota install` |
| `[skipped: no fit]` | Not for this node for another reason, e.g. unsigned with `autofetch signed` |
| `[skipped: failed here]` | Rolled back or refused here before: [`ota boot clear`](#ota-boot) |

`+n more` means that the rest did not fit in the reply.

### ota stats

**Usage:** `ota stats`

One dense line for the administrator: version, content id (`id=`), firmware hash (`body=`), blocks, size, number served and
its fingerprint (`dg=`), download, `autofetch` and `hops`.

### ota self

**Usage:** `ota self` · **Also:** `id`

Hash of the running firmware (`base_hash`). A delta must be built from exactly this firmware. On nRF52 also the bootloader
and `max delta`, the largest delta that can be installed.

### ota help

**Usage:** `ota help` · **Also:** `?`, `h`

Lists the commands.

---

## Update this node

### ota get

**Usage:** `ota get <#> flash`, `ota get <mid8> flash` · **Also:** `pull`, `download`

Downloads an update from `ota ls` in the background. It is not installed: follow with [`ota install`](#ota-install).

- `flash` must be written.
- A download that is already running is replaced.

Special builds with `-D OTA_FOLDER_PULL=1` also have `ota get <#> folder [validate]`, see the
[user guide](ota_user_guide.md#3-download-an-update).

### ota install

**Usage:** `ota install [force]` · **Also:** `apply`, `applydelta`

Checks the downloaded update, installs it and **restarts the node**. If the check fails nothing is installed, and
`ota status` says why.

- An unsigned update can be installed this way. A signed one needs its signer in [`ota key`](#ota-key).
- `force` (nRF52): also install a bootloader older than the one running. It skips no other check.

### ota update

**Usage:** `ota update <mid8> [fetch]` · **Also:** `upd`

Downloads this update and **installs it when it is verified**. With `fetch` it is only downloaded, and is not installed
automatically later either.

The update must be for this board and role. It does not have to be in `ota ls` yet.

### ota cancel

**Usage:** `ota cancel` · **Also:** `drop`, `stop`

Stops the download and deletes what was received, also a finished one. Ends [hosting](#ota-host) too.

### ota boot

**Also:** `guard`

| Command | |
|---|---|
| `ota boot` | Show the state (ESP32) |
| `ota boot ok` | ESP32: accept the new firmware now |
| `ota boot rollback` | ESP32: go back to the previous firmware. **Restarts the node** |
| `ota boot clear` | Forget that an update failed here, so autofetch may take it again |

On ESP32 new firmware is on trial after an update. It is accepted when it has run for 10 minutes and heard a packet. If it
keeps restarting, or hears nothing for 2 hours, the node goes back to the previous firmware. `ota get` and `ota update` are
refused during the trial.

On nRF52 `ota boot clear` also deletes the staged copy of the failed update.

---

## Update another node

### ota nudge

**Usage:** `ota nudge <pubkey> <mid8> [fetch]`

Asks one remote node to download and install an update. With `fetch` it only downloads.

The remote node acts only if it has [`push trusted`](#ota-config-push) and the update is signed by a key in its
[`ota key`](#ota-key). It installs by itself only with [`autoinstall trusted`](#ota-config-autoinstall). `OK nudged` means
that the request was sent, not that it arrived: check `nudges:` in `ota status` on the remote node.

### ota folder

**Also:** `fold`

| Command | |
|---|---|
| `ota folder` | Show `on`/`off` and list what is served, as id/target. `*` = this node's own firmware |
| `ota folder on` | Serve the updates of the computer on USB |
| `ota folder off` | Stop |

The [push page](../tools/mota/web/README.md) sends these itself.

### ota host

| Command | |
|---|---|
| `ota host` | Show what is hosted, and nudges sent per node |
| `ota host <mid8>` | Copy an update from the attached folder to this node and serve it, so the computer can be unplugged |
| `ota host nudge <pubkey> [fetch]` | Let this node nudge another one: up to 5 times, 2 minutes apart |
| `ota host nudge clear` | Forget all of those |
| `ota host drop` | Stop hosting. **Also:** `stop`, `off` |

- The update must be signed by a key in this node's own `ota key`, and have at most 512 blocks.
- Wait until `ota host` says `serving` before you unplug the computer.
- Hosting continues after a restart. The nudges do not.
- An update for the node itself replaces the hosted one.

### ota announce

**Usage:** `ota announce` · **Also:** `adv`

Tells the neighbours at once that this node has something to offer.

### ota prev

| Command | |
|---|---|
| `ota prev` | Show the delta this node was updated with, if it is offered to others |
| `ota prev off` | Stop offering it until the next restart |

---

## Trusted signers

### ota key

**Also:** `keys`

| Command | |
|---|---|
| `ota key` | List the trusted keys (first 16 digits of each) |
| `ota key add <key>` | Trust a signer |
| `ota key rm <key>` | Stop trusting it. **Also:** `remove` |

At most 4 keys. Give all 64 digits, also to remove one. Saved.

---

## Settings

`ota config` alone shows the settings. **Also:** `cfg`, `set`. All settings are saved.

A misspelt setting, or one of the first seven below without a value, also just shows the settings. Look for `OK` in the
reply to know that something was changed.

| Setting | Values | Default |
|---|---|---|
| [`autofetch`](#ota-config-autofetch) | `off`, `any`, `signed` | `off` |
| [`autoinstall`](#ota-config-autoinstall) | `off`, `trusted` | `off` |
| [`push`](#ota-config-push) | `off`, `trusted` | `off` |
| [`serve`](#ota-config-serve) | `delta`, `all` (ESP32 only) | `delta` |
| [`hops`](#ota-config-hops) | `0`–`8` | `3` |
| [`advert`](#ota-config-advert) | `0`–`10080` minutes | `1440` |
| [`checkpoint`](#ota-config-checkpoint) | `0`–`4096` blocks | `4` |
| [`airtime`](#ota-config-airtime) | `1`–`100` %, `off` | `10` |
| [`fastlane`](#ota-config-fastlane) | `<MHz> <kHz> <sf> <cr>`, `off` | `off` |
| [`fastlane airtime`](#ota-config-fastlane) | `1`–`100` % | `100` |
| [`region`](#ota-config-region) | a name, `*` | `*` |

### ota config autofetch

**Usage:** `ota config autofetch <off|any|signed>`

Download updates that fit this node by itself. `signed` takes only signed ones, no matter who signed them:
the signer is checked when installing. Downloading is not installing, see `autoinstall`.

### ota config autoinstall

**Usage:** `ota config autoinstall <off|trusted>`

`trusted`: install a downloaded update by itself if it is signed by a key in [`ota key`](#ota-key). A bootloader is never
installed by itself.

### ota config push

**Usage:** `ota config push <off|trusted>`

`trusted`: act on a [nudge](#ota-nudge) if the update is signed by a key in `ota key`.

### ota config serve

**Usage:** `ota config serve <delta|all>`

`all` also offers this node's own full firmware, about 1 MB. ESP32 only.

### ota config hops

**Usage:** `ota config hops <0..8>`

How many repeater hops OTA may travel. `0` = direct neighbours only: this node relays nothing, and no node relays
what this node sends. Packets from other nodes follow their own setting, so set `0` on both the sender and the
receiver to keep a transfer between them.

With `1` or more, each repeater uses its own `hops` to decide whether to relay.

### ota config advert

**Usage:** `ota config advert <minutes>`

How often the node tells what it offers. `0` = only after a restart, and when a neighbour has just started.

### ota config checkpoint

**Usage:** `ota config checkpoint <blocks>`

How often the progress of a download is saved, so it can go on after a restart. `0` = never. Rarely needs changing.

### ota config airtime

**Usage:** `ota config airtime [<1..100>|off]`

The share of the node's own airtime budget (`set dutycycle`) that OTA may use, relaying included. Without a value it shows
the share, what is left and what was used. `off` removes only this limit, the node's duty cycle still applies.

### ota config fastlane

| Command | |
|---|---|
| `ota config fastlane` | Show the setting, its short code, the last result and why it is not used right now |
| `ota config fastlane <MHz> <kHz> <sf 5-12> <cr 5-8>` | Set it |
| `ota config fastlane off` | Turn it off |
| `ota config fastlane log [page]` | Timeline of the last attempt |
| `ota config fastlane airtime [<1..100>]` | Share of the node's airtime budget to use there |

Examples for the EU: `869.475 125 7 5`, or `869.475 125 5 5` (faster, less range).

- Repeaters and room servers only. Both nodes need the same setting: compare the code, e.g. `[a3f1]`.
- Used between direct neighbours for a transfer you start (`ota get`, `ota update`, a nudge), never by autofetch.
- Interrupted, or the node restarted: it goes back there by itself, until three attempts in a row brought almost nothing.

### ota config region

**Usage:** `ota config region [<name>|*]`

Sends OTA in this region, for repeaters that only pass region traffic. `*` = no region. Set it on every node that sends or
fetches the update. Private (`$`) regions cannot be used. Without a value it shows the region.

---

## Messages

| Reply | What to do |
|---|---|
| `Unknown OTA command` | Misspelt, or older firmware: `ota help` |
| `ERR no such update` | The list has changed: run `ota ls` again |
| `ERR no complete update fetched` | Wait until `ota status` says `ready to install` |
| `ERR new firmware still on trial` | Wait about 10 minutes, or `ota boot ok` |
| `ERR that update is for another role or board` | Choose one marked `[yours]` |
| `ERR this node is hosting a .mota` / `the staged .mota is hosted` | `ota host drop` first |
| `ERR busy applying` | An install is running: the node restarts soon |
| `ERR not in the attached folder` | Check the id with `ota folder` |
| `ERR key` | Not 64 hex digits, or there are already 4 keys |
| `signer not in ota key` / `untrusted signer` | Add the signer's key with `ota key add` |
| `delta is for fw X, this fw is Y` / `base mismatch` | Build a delta from the firmware this node runs (`ota self`) |
| `update too large to install here` | Go via a version in between, or update over USB |
| `this bootloader has no OTA-apply support` | nRF52: install the OTAFIX bootloader first |
| `bootloader too old to apply this update` | nRF52: update the bootloader first |
| `bootloader update fetched: install it with ota install` | A bootloader is only installed by hand |
| `older than this bootloader` | `ota install force`, if you mean it |

Fastlane, under `last:` or `not used:`

| Text | Meaning |
|---|---|
| `neighbour's fastlane settings differ` | Set the same on both nodes |
| `neighbour has no fastlane` | It is off on the other node |
| `neighbour busy with another fastlane` | Tried again by itself |
| `no direct neighbour with this update answered` | Out of direct range, or the request was lost |
| `automatic download` | Autofetch does not use it |
| `too few blocks left` | Fewer than 4: not worth it |
| `no attempts left` | Tried 3 times: the rest goes on the normal channel |

### nRF52 install result (blrc)

| Code | Meaning |
|---|---|
| `B8` | Installed |
| `B9` | Installed, after a power cut in the middle |
| `B0` | No install was asked for at the last start. Also seen after a bootloader update that went well |
| `B2` | Nothing approved to install |
| `B3`, `BD` | A kind of update this bootloader cannot use |
| `B4` | The running firmware is not an OTA build |
| `B5` | The delta is for other firmware |
| `90`–`9F`, `B6`, `B7`, `BA`, `BB` | Failed while installing: the node waits for an update over Bluetooth or USB |
| `BC` | Too large |
| `C0`–`C4` | Bootloader update: handed over, damaged, wrong board, refused by the chip, already running |
