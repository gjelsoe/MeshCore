# Updating your node over the air (OTA) — user guide

This guide is for **node operators**: how to update your MeshCore device's firmware over the radio, in
plain language. No cables, no programmer — your node can download a new firmware from a neighbour and
install it. (For the technical wire format, see [the OTA protocol spec](ota_protocol.md).)

> **Credit.** OTA over LoRa is vk496's work (Valentin Kivachuk Burda): the `.mota` format, the protocol,
> the firmware side and the original host tooling come from his MeshCore branch
> [`feature/ota-lora`](https://github.com/vk496/MeshCore/tree/feature/ota-lora) and his pull request to
> MeshCore, and the nRF52 bootloader apply from his `feature/ota-delta-apply` bootloader branch. Everything
> here (format 3, the browser push page, the fixes) is built on that work. mikecarper has developed the
> bootloader side much further in his own branch ([`mikecarper/Adafruit_nRF52_Bootloader_OTAFIX` `feature/ota-delta-apply`](https://github.com/mikecarper/Adafruit_nRF52_Bootloader_OTAFIX/tree/feature/ota-delta-apply)); his bootloader is a separate development and does
> not work together with this firmware's advanced features (see the protocol document).

> **Is my node supported?** OTA works on **ESP32** boards (e.g. Heltec V3) and on the **RAK4631** (nRF52,
> which needs the special MeshCore bootloader). Other boards build fine but can't self-update yet.
> An nRF52 **companion** has no OTA: update it over USB.

---

## The important part first: it's safe

- **Nothing installs by itself.** Your node can *discover* and *download* an update in the background, but
  it only **installs** when you say so (unless you deliberately turn on auto-install — see below).
- **Bad downloads can't sneak in.** Every piece of the firmware is checked against a cryptographic
  fingerprint as it arrives, and the whole image is verified again before install. A corrupt or tampered
  download is rejected, not installed.
- **You choose who to trust.** Updates can be *signed* by their author. You can tell your node to only
  auto-install firmware signed by keys you've added.
- **It won't disrupt your mesh.** OTA traffic is always the **lowest priority** — your node only spends
  spare airtime on it. Messages and routing always come first; a busy node simply updates later. Think of
  it as *"eventually upgradable."*
- **It can recover.** If an install ever fails, the node falls back to a safe recovery mode (you can
  re-flash a known-good firmware over USB) — it won't be left bricked.

---

## How to talk to your node

Connect to your node's **console** — usually a USB serial terminal at **115200 baud** (or whatever tool
you already use to manage the node). You type `ota ...` commands and the node replies in plain words.

The commands have short, friendly names (and most accept aliases, so you don't have to remember exact
spelling): type **`ota help`** any time to see the list, or just **`ota`** for a status summary.

---

## Common tasks

### 1. See what I'm running and whether anything is going on

```
ota status
```

Shows your current firmware version, your node's update "target" (its hardware/role id), and whether a
download is in progress.

For a denser admin view — your firmware's content id (`mid`) **and** its body hash, the fingerprint of the
set you're serving, live download progress, and the current policy — use:

```
ota stats
```

On a remote node this is **admin-only** (the remote command console requires the admin password) — send it
from the app's repeater command screen, or the WiFi/serial OTA console.

### 2. Find updates available near me

```
ota ls
```

Your node asks around and lists the firmware updates other nodes nearby are offering, in plain words —
each with a **number**, its version, whether it's a full image or a small delta, how many nodes have it,
and how recently it was seen. For example:

```
Updates nearby (2 src) — `ota get <#>` to download:
 1) v1.2.3 delta [yours] 3n 5s
 2) v1.2.0 full [other hw] 1n 12s [downloading]
```

Each row shows the version, full-vs-delta, **whether it fits your node**, how many nodes have it, and how
long ago it was seen. The fit marker:

- **[yours]** — built for your exact hardware **and** role; safe to install.
- **[other hw]** — a different board or role (e.g. a companion image, or another board). Don't install it.
- **[?]** — can't tell (a build with no target id set, e.g. a bare IDE build rather than a release build).

If the automatic download looked at an update and left it, the row says why, e.g. `[skipped: older]`,
`[skipped: other base]` (a small update made from other firmware than this node runs) or `[skipped: failed here]`
(it was tried on this node and did not work), `[skipped: full image]` (an nRF52 node only installs small updates) or
`[skipped: other one ready]` (a better one is downloaded and waits for `ota install`: a higher version, or signed by a
key in `ota key`). You can still choose it yourself with `ota get`.

Run it again after a few seconds — discovery happens in the background, so the list fills in. Nothing is
downloaded yet; this is just looking around. (`ota neighbors` / `ota updates` also work.)

### 3. Download an update

Pick one from the list by its **number**, and say **where** to put it:

```
ota pull 1 flash            # stage it in this node's flash, to install here
ota pull 1 folder           # capture it onto a connected host folder as <id>.mota (don't install here)
ota pull 1 folder validate  # same capture, warm-started from a seed build on the host (much faster; below)
```

The destination is required — `ota pull 1` on its own just shows the choices. **`flash`** is always
available (stage here, then `ota install`). **`folder`** appears only while a host folder link is
attached (it shows the link, e.g. `folder: tcp 192.168.4.5`); it streams the firmware straight onto the
host folder — nothing is staged on this node. That's how you grab an **exact copy of another device's
firmware** off the mesh (to a `.mota` file) so you can later build a *delta* against firmware you don't
otherwise have. (`ota get` is an alias.) The other device must offer its own firmware for this: run
`ota config serve all` on it first (`ota config serve delta` afterwards).

> **Host needed for `folder`:** the host must answer the capture requests (`OP_STAT`/`BEGIN`/`WRITE`/`SREAD`/`FIN`,
> see [the protocol spec §10.2](ota_protocol.md)). The browser push page does not (it only serves), and the
> standalone `motatool` still writes and reads format 2, which this firmware refuses. So there is currently no
> ready-made host for `folder` / `validate` with this firmware; use `flash`.

**`validate` (warm-start, advanced).** Capturing a full image over the radio is slow. If you have a
*similar* build on the computer (e.g. a fresh recompile of the same firmware), give the host that file as
its seed and add **`validate`**: the node fetches just the target's block fingerprints, keeps
every block your seed already matches, and pulls over the radio only the handful that actually differ —
turning a ~30-minute capture into seconds. The result is still a byte-exact, verified copy of the target.

*Where the seed comes from:* it is the one seed file configured on the host — **not** a file you
drop into the capture folder, which is only the destination and starts empty. When you run
`... folder validate`, the node asks the host to begin the capture and the host stamps that seed's payload into the fresh `.part` in the same step — so it is always the file you named, with
no guessing. **`validate` is the switch:** a plain `folder` pull ignores any seed and fetches from scratch;
re-running a `validate` pull re-begins fresh (it never resumes a stale partial). Nothing about the seed is
trusted — every kept block is checked against the target's own fingerprints, so a mismatched or missing seed
just means those blocks are fetched over the radio (correct result, only slower).

The node fetches in the background, **at low priority**, a piece at a time — possibly from several
neighbours at once. Check progress with `ota status`. You can keep using your node normally meanwhile.

If the node that offers the update disappears, the download asks for about an hour and is then **paused** (`ota status`:
`paused (nobody offers it)`). What was downloaded is kept, and it goes on by itself when someone offers the update again.
Meanwhile the node can fetch a newer one. An `ota get` or `ota update` for something that nobody has is dropped after an
hour. On ESP32, `ota get` and `ota update` answer `new firmware still on trial` for about 10 minutes after an update: the
download would overwrite the old firmware that the node may have to go back to. `ota boot ok` ends the trial at once.

If a `folder` pull loses its link mid-transfer, `ota status` shows **paused** — the host keeps the
partial and the pull resumes (filling only what's missing) the moment you reconnect the host; it never
falls back to flash. To **stop** a download you no longer want:

```
ota cancel
```

### 4. Install a downloaded update

Once `ota status` shows the download is **ready to install**:

```
ota install
```

The node verifies the firmware one last time, and if everything checks out it installs it and **reboots
into the new version**. If the check fails, it tells you why and does **not** install. (If you haven't
added the signer's key, an unsigned/untrusted image will only install with this explicit command — never
automatically.)

> **nRF52: how big an update can be.** An nRF52 node installs a *delta* (the difference from the firmware it
> runs) and must store it before installing. With the current MeshCore bootloader the delta can be
> LZMA-compressed, about half the size (`ota self` shows `codecs=0x14` or `0x34`). A **repeater or sensor** with
> the current MeshCore bootloader has room for 155,648 B (`ota` shows `bl:apply+resume+high`). Other nodes, such as a
> room server or a node with an older bootloader, have room for 53,248 B. Boards with SoftDevice 7 have 4 KB less.
> `ota self` shows the limit as `max delta` (firmware from before this change shows a larger number, for packages
> made with the old 608 KB work area; the new packages use 640 KB). A bigger delta is refused with "update too large to install here". Then
> update in two steps via a version in between, or once over USB/Bluetooth.

After it reboots, run `ota status` to confirm the new version.

> **nRF52 repeater or sensor: updating the bootloader.** With the current MeshCore bootloader (`ota self`
> shows `bootloader 0.9.2 heltec_t096 …`, or `0.9.2-mota3.2.4` from that release on, and `codecs=0x34`) a repeater or sensor can also receive a new
> bootloader over the air. Build the package in the push page from the bootloader's `.hex` or `update-*.uf2`;
> it must be signed by a key the node trusts. The node downloads it like any update (`ota ls` shows it as
> `bootloader [your board]`) but never installs it by itself, also not with `autoinstall trusted` or an install
> request from the push page: run `ota install` (locally or as remote admin). Before rebooting, the node checks
> that the new bootloader is for the same board and SoftDevice and can still install OTA updates; the bootloader
> checks again and then the chip's own copy routine replaces it (power-cut safe). The firmware is not touched.
> Afterwards `ota self` shows the new version. Try a new bootloader on a node you can reach by USB first: a
> bootloader that starts but behaves wrongly can only be fixed by USB or SWD.

### 5. If something goes wrong

- A download that stalls or gets interrupted just **resumes** later, or you can `ota cancel` and try again.
- If an **install** fails, the node won't boot a broken image — it lands in **recovery mode**:
  - **RAK4631 / nRF52:** if power is lost *during* an install, a power-safe bootloader (`ota status` shows
    `bl:apply+resume`) simply continues the install at the next power-up. If an install genuinely fails, the
    node waits in Bluetooth update mode (update it from the nRF DFU phone app) or, after a double-press of
    reset, appears as a USB drive; drag a known-good firmware `.uf2` onto it to recover.
  - **ESP32:** it keeps the previous firmware in the other slot and rolls back.
- When in doubt, you can always re-flash over USB the normal way.

---

## Optional: let it update automatically

By default your node only *discovers* updates — it won't download or install on its own. If you want more
automation (e.g. for a remote node you can't easily reach), you can opt in. These settings are saved.

```
ota config autofetch any        # auto-DOWNLOAD any compatible update for this node (still won't install)
ota config autofetch signed     # auto-download only signed updates
ota config autofetch off        # back to manual (default)
                                # (switching it on also looks again at the updates already found)

ota config autoinstall trusted  # auto-INSTALL a downloaded update IF it's signed by a key you trust
ota config autoinstall off      # never auto-install (default)

ota config advert 1440          # re-advertise this node every N minutes (default 1440 = 24h)
ota config advert 0             # disable periodic re-advertise (still advertises briefly at boot, and answers
                                # a neighbour that has just booted)

ota config hops 3               # how far OTA travels: accept from / relay up to N repeater hops (default 3)
ota config hops 0               # only exchange OTA with directly-connected nodes (never relay)

ota config push trusted         # let an operator push ONE update to this node by name (see below)
ota config push off             # ignore such requests (default)

ota config serve delta          # only offer small updates (deltas), never this node's full firmware (default)
ota config serve all            # also offer this node's own full firmware (about 1 MB on ESP32)

ota config airtime 10           # OTA may use 10 % of this node's airtime budget (`set af`) (default)
ota config airtime off          # no OTA limit, e.g. during a planned update on its own frequency
ota config airtime              # show the share, seconds per hour, what is left and OTA airtime used

ota config region dk            # send OTA scoped to region "dk" (for repeaters that only pass region traffic)
ota config region *             # send OTA unscoped (default)

ota config                      # show the current settings
```

**Airtime.** Updates always come after normal traffic, and by default a node uses at most 10 % of its own
airtime budget for OTA (own packets and passing on other nodes' OTA). A small update hardly notices; a large one
is spread out over hours (roughly 25 blocks per hour with the default `af 1`, 5 per hour with `af 9`, at SF8 /
62.5 kHz). `ota` shows `air:used up` while a node waits for its share to refill. Commands you type yourself
(`ota nudge`, `ota get`, …) always send their own packet. A node never uses more than about a minute of saved-up
airtime for updates in one go.

**Fastlane.** A transfer you start yourself (`ota update`, a nudge from the push page, `ota get`) between two
nodes that hear each other directly can move to a faster side channel and come back when it is done. Set the
**same** fastlane on both nodes (repeater or room server):

```
ota config fastlane 869.475 125 5 5   # EU, fastest: ~1 s per 1 KB block (measured, Heltec V4 pair)
ota config fastlane 869.475 125 7 5   # EU, more range: ~4x faster than the mesh channel
ota config fastlane                   # show it, with a short code [a3f1] that must match on both nodes
ota config fastlane off               # turn it off (default)
ota config fastlane log               # what happened in the last attempt (run it on both nodes)
ota config fastlane airtime 50        # use at most 50 % of the node's airtime budget there (default 100)
```

Both sit next to the 869.618 MHz mesh channel without overlapping it. SF5 has less range than SF7; check the
link between the two nodes with `fltest rx lane` / `fltest tx lane` (see `docs/fltest.md`).

The nodes check with each other before they move (the short code must match), and again on the new channel
before the transfer continues there. If anything does not fit — not set up on the other node, different
settings, no contact on the new channel — the transfer simply carries on on the normal channel, and
`ota config fastlane` shows why under `last:`. A lost packet on the fastlane is asked for again after about a
second (then 2, 4 and 6 s if it keeps failing); after 30 s without a new block the node gives up and goes back.
If it stalled, lost contact or found no neighbour that was ready, the node tries the fastlane again after 20 s (up to 3 times per update). Both nodes are back on the normal channel when the download is
done, after 30 s without progress, and after 10 minutes at the latest. While they are on the fastlane they
do not repeat normal mesh traffic, so update one node at a time. Downloads that start by themselves
(autofetch) never use the fastlane.

**Regions.** If repeaters in your area only pass traffic for a region (`region deny *`), set the same
`ota config region <name>` on every node that sends or fetches the update. Repeaters in between need no OTA
setting, only the region allowed in their normal `region` list.

Recommended for most people: leave both **off** and update by hand. Use `autoinstall trusted` only once
you've added the signer's key (next section) and you trust them to push updates unattended.

---

## Optional: only trust updates from specific people

If you'll use auto-install, tell your node which signing keys to trust. The firmware author shares their
**public** key (a hex string); you add it:

```
ota key add <public-key-hex>    # trust this signer
ota key list                    # show trusted signers
ota key rm <public-key-hex>     # stop trusting one
```

Only updates signed by a trusted key are eligible for auto-install. Manual `ota install` still lets you
install anything yourself, on your own responsibility.

---

## Let someone update this node remotely ("push")

If you look after a node you can't easily reach (a repeater on a mast), you can let it accept an update that
is aimed at it specifically. On the node, once:

```
ota key add <your signing public key>   # who may push updates
ota config push trusted
ota config autoinstall trusted          # also install a pushed update by itself (else: download only)
```

From your computer, with any of your nodes on USB: open `tools/mota/web/mota_push.html` in Chrome or Edge.
It builds the signed update (also a small delta) in the browser, serves it through your USB node and sends the
update request to the remote node — see [its README](../tools/mota/web/README.md).

Only that node reacts, and only to an update signed by a key it trusts — it checks the signature before it
downloads anything, so nobody can push it an update you didn't sign, and no password is sent over the air.
It then downloads and verifies it, and installs it by itself if `autoinstall` is `trusted`. With
`autoinstall off` (the default) it keeps the update and waits for `ota install` (`ota status` says
`install held (autoinstall off)`). Or by hand on the USB node: `ota nudge <pubkey> <mid>`.
If the remote node restarts in the middle, just nudge it again; it carries on where it stopped.

Don't want to leave the computer running? On the page, click **Hand over to the USB node** instead (or
`ota host <mid>` on the USB node while the folder is attached). The USB node copies the update into its own
memory, checks it, serves it to the mesh and sends the update requests itself (`ota host nudge <pubkey>`),
so you can unplug the computer. The USB node must trust your signing key too (`ota key add`), and it keeps one
update at a time; if it gets an update for itself, that one wins. `ota host` shows what it is doing.

A node that was updated with a small update keeps offering that update afterwards (`ota status` shows
`prev-delta:`), so neighbours that still run the old firmware can get it from this node. On nRF52 this lasts
until the node downloads something new (the update lives in the same flash area). `ota prev off` stops it until
the next reboot.

Several nodes that download the same update help each other: a node keeps the parts it hears others ask for.
`ota status` counts them as `shared:n`. If all your nodes hear each other directly, `ota config hops 0` on each of
them stops them from repeating every update packet, which roughly halves the airtime (`ota config hops 3` = default).

`[skipped: failed here]` in `ota ls` means that this update was rolled back or refused on this node, so it is not
downloaded automatically again. This also happens when you put the node back to the old version yourself (`ota boot
rollback`, or an nRF52 flashed over USB). `ota boot clear` forgets it, and the node may download it again.

To update *this* node to a specific update you can see in `ota ls`: `ota update <mid>` (add `fetch` to only
download it).

---

## Sharing updates with others (advanced)

### Relay a folder of firmware from a computer

If your node is connected to a computer (e.g. a gateway on a Raspberry Pi), it can **hand out** a whole
folder of firmware files to the mesh — without storing them itself. Useful for seeding a new release to a
remote area.

1. Put the firmware files (`.mota` files — see below) in a folder on the computer.
2. Open `tools/mota/web/mota_push.html` in Chrome or Edge, connect the node over **USB serial** and click
   *Start serving* (the page sends `ota folder on`). The page answers the node's requests; your node then
   advertises those updates to neighbours, who can `ota get` them like any other.

To stop, click *Disconnect* (the page sends `ota folder off`), or run `ota folder off` on the node. If the page is
closed or the cable is pulled, the node stops offering the folder by itself within about a minute. `ota folder` on its own lists what your node is offering.

### Everyone helps share

You don't have to be a gateway to help. Once **any** node finishes downloading an update, it automatically
offers it to *its* neighbours too. So a new firmware spreads outward node-to-node, instead of everyone
hammering the one node that had it first — and no node is ever overloaded, because all of this stays
lowest-priority and within each node's airtime share (`ota config airtime`).

A node that installed a small update (delta) keeps offering that same delta after its restart, so
neighbours still on the old firmware can fetch it there (`ota` shows `prev-delta:<id>`) — on ESP32 and, until it
downloads something else, on nRF52.

---

## Where firmware files come from

OTA distributes **`.mota`** files — a packaged, verifiable firmware image (full image or a small "delta"
that only contains what changed). You get them by:

- **Downloading a build.** This fork publishes a rolling **`dev-latest`** release on GitHub with the
  current firmware for many boards, each accompanied by a `.full.mota` and a tiny `.delta.mota`. Grab the
  one for your board to test.
- **Building your own** with the browser push page `tools/mota/web/mota_push.html` — it packages and signs a
  `.mota` from your build (see [its README](../tools/mota/web/README.md)). This is for people distributing
  updates, not everyday operators. (The standalone `motatool` CLI still makes format 2, which this firmware
  refuses.)

---

## Quick reference

| I want to… | Command |
|---|---|
| List all commands | `ota help` |
| See my firmware + any download | `ota status` (or just `ota`) |
| Admin: ids/hashes + serving + policy | `ota stats` (admin-only remotely) |
| Find updates nearby | `ota ls` |
| Download update #1 | `ota get 1` |
| Cancel a download | `ota cancel` |
| Install a finished download | `ota install` |
| Install an older bootloader on purpose (nRF52) | `ota install force` |
| Stop offering the update this node was updated with (until reboot) | `ota prev off` |
| Turn on auto-download | `ota config autofetch any` |
| (auto-download never takes a full image of the version the node already runs — use `ota get` for that) | |
| Turn on auto-install (trusted only) | `ota config autoinstall trusted` |
| Also offer this node's own full firmware, e.g. so someone can copy it | `ota config serve all` (default: `delta`) |
| Limit how much airtime OTA may use (share of the node's duty cycle, `set af`) | `ota config airtime 10` (default; `off` = no OTA limit) |
| Move a transfer you start to a faster side channel (both nodes) | `ota config fastlane 869.475 125 7 5` (EU) |
| Send OTA in a region, so repeaters that only pass scoped floods relay it | `ota config region <name>` (`*` = unscoped) — set it on every node that sends or fetches |
| Trust a signer | `ota key add <hex>` |
| Update this node to one update (download + install) | `ota update <mid>` |
| Allow signed updates to be pushed to this node | `ota config push trusted` |
| Push an update to one remote node | `ota nudge <pubkey> <mid>` (or the push page) |
| Keep an update on this node for others (no computer needed) | `ota host <mid>` (then `ota host nudge <pubkey>`) |
| Relay a folder (gateway) | `ota folder on` + the push page (*Start serving*) |
| List what I'm offering | `ota folder` |

(Older names still work too: `neighbors`/`updates` = `ls`, `pull` = `get`, `applydelta`/`apply` = `install`, `drop`/`stop` = `cancel`.)

---

## A few terms

- **Firmware** — the software running your node. Updating it can add features or fix bugs.
- **`.mota`** — a packaged firmware update file, with built-in integrity checks.
- **Target** — your node's hardware + role identity. Your node only auto-fetches updates built for the
  same target, so it won't grab firmware meant for a different board.
- **Delta** — a small update containing only the changes from your current firmware (faster to send than a
  full image). Your node rebuilds the complete firmware from it and verifies the result before installing.
- **Signed** — the update carries the author's cryptographic signature, so you can verify who made it.

For the full technical details (the file format and the radio protocol), see
[the OTA protocol spec](ota_protocol.md).
