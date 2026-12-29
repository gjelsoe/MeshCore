# `fltest` — LoRa link margin bench test (repeater)

A test tool for one question: **how much link margin does a LoRa setting have on a real link?** It is mainly
used to check that the OTA fastlane preset (e.g. SF5/125 kHz) holds up between two neighbour repeaters before
relying on it. It is not meant for normal operation.

**Not in a normal build.** Add `-D RADIO_MODE_TEST=1` to the repeater's `build_flags` on both nodes; without it the
repeater does not know the command (it takes about 4 KB of flash).

One repeater receives, the other sends a *power staircase*: 20 packets of 64 bytes at the node's configured TX
power, then 3 dB lower, and so on down to −9 dBm (the SX1262 minimum). The receiver counts the packets that got
through at each step and averages their RSSI and SNR. The step where packets start to go missing shows the
margin on that link. Comparing settings on the **same link** gives the difference in dB, whatever the distance
or the walls between the nodes.

The radio is only retuned (frequency, bandwidth, SF, CR), like the OTA fastlane does, so it works on every
radio the repeater supports.

## Commands

| Command | |
|---|---|
| `fltest rx <mode> [MHz]` | listen for up to 5 minutes for the first packet |
| `fltest tx <mode> [MHz]` | send the staircase, then 3 end markers at full power |
| `fltest stop` | abort and return to the mesh settings |
| `fltest` | last result: packets per step, e.g. `lane 869.475 rx: +17:20 +14:20 +11:19 +8:7 +5:0 …` |
| `fltest rssi` | last result: average RSSI per step |

Modes:

| Mode | Settings |
|---|---|
| `lane` | the fastlane preset (`ota config fastlane`) — both nodes must have the same preset |
| `mesh` | the node's own bandwidth / SF / CR |
| `lora7` | 125 kHz, SF7, CR 4/5 |

The test packets carry only the mode name, not the radio settings: if the two nodes' settings differ, the
receiver hears nothing. The frequency defaults to the fastlane preset's frequency; without a preset, give it
(`fltest tx lora7 869.475`). Don't test on the mesh frequency (the reply warns if you do).

## Running a test

1. On the receiving node: `fltest rx lane`
2. On the sending node: `fltest tx lane`. The reply estimates how long it takes (11 steps at SF5/125 kHz take
   roughly 35 s, at SF7/125 kHz roughly 1 minute).
3. The receiver prints one line per step on its console, then a summary. Read it later with `fltest` and
   `fltest rssi` (also over remote CLI).
4. To compare, change the preset on both nodes (e.g. SF5 → SF7) and run `lane` again, or run `mesh`.

Both commands start after 2 s, so a reply over LoRa still goes out. Then **the node is deaf to the mesh** until
the test ends. It always goes back to its mesh settings: after the end markers, 20 s after the last packet, after
7 minutes at most, or on `fltest stop`. `tempradio` stops a running test, and the OTA fastlane is refused
meanwhile (and the other way round).

## Reading the result

```
                    +17  +14  +11   +8   +5   +2   -1   -4   -7
lane (SF5/125)       20   20   20   20   20   19   14    3    0
lane (SF7/125)       20   20   20   20   20   20   20   17    9
```

(Example numbers.) Here SF5 drops to about half (10/20) around −1 dBm, SF7 around −7 dBm: SF5 has about 6 dB
less margin on this link. Rules of thumb: 6 dB is half the distance in free space; in real terrain 6 dB is closer
to a factor 1.5.

Notes:

- The steps are the radio chip's output power. Boards with an external PA (V4, T096) amplify it; near the top
  the PA may compress, so the first steps can be less than 3 dB apart.
- The two nodes must be far enough apart (or behind enough walls) that the lowest steps actually lose packets;
  nodes in the same room saturate the receiver (everything 20/20, RSSI near 0 dBm).
- Airtime: a staircase is well within the 10 % per hour of the 869.4–869.65 MHz sub-band, but don't run many
  in a row on slow settings.

## Implementation

- `src/helpers/RadioModeTest.{h,cpp}`: the staircase, counting and timeouts; portable, tested natively
  (`test/test_radio_mode`).
- Repeater (`examples/simple_repeater/MyMesh.cpp`): while the test owns the radio, `MyMesh::loop()` skips the
  mesh (and the node doesn't sleep). Retuning uses the same path as the OTA fastlane; on the way back it
  re-applies frequency/bw/SF/CR, RX power saving and TX power from its prefs.
- An earlier version also compared GFSK (9.6/19.2/50 kbps, SX1262 modem switch). It was removed once LoRa SF5
  on the fastlane proved fast enough (~1 s per 1 KB block) with more margin than GFSK by calculation.
