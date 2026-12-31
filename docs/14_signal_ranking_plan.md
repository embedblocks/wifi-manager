# wifi-manager 0.5.2 plan: strongest network first

2026-12-31

**Status: proposal for review.** Nothing from 0.5.2 is committed or released. The latest release is 0.5.1.

**Component:** `embedblocks/wifi-manager`, a Wi-Fi lifecycle manager for ESP-IDF 5.5 and later. It scans, connects to stored networks, reconnects after a drop, and runs setup over Bluetooth. Many kinds of apps use it, so the behaviour must make sense in general, not for one product.

## The change in short

1. Try stored networks from the strongest signal to the weakest.
2. On a reconnect, keep the last network if it is within 3 dB of the strongest one.
3. Fix a bug where setup mode can be lost if it starts at an unlucky moment.

## Problem

**Signal strength is ignored.** After a scan, networks in range are ordered by `use_count`, the number of past successful connections. A network at -93 dBm is tried before one at -60 dBm if it was used more often. With default settings, a network that accepts the board but gives no IP address costs about 24 s (3 attempts of 8 s) before the next one is tried.

**A reconnect mostly wastes its scan.** After a drop, the manager does a full scan of about 2 s, but only checks whether the last network is still there. If it is, it goes back to it, however weak it is and however strong the others are.

**Setup mode can be lost.** `wifi_mgr_start_ble_provisioning()` can be called from any task. If the manager task changes state at the same moment, it can overwrite the `PROVISIONING` state. In simulation, 0.5.0 lost setup mode in 1,343 of 8,000 runs when setup was started 0 to 3 ms after the link came up. The code in question did not change in 0.5.1.

## Proposed behaviour

### Ranking rule

After every scan made to find a network:

1. Keep the stored networks that are in range.
2. For each one, use its strongest radio. Mesh nodes, extenders and dual-band routers often share one name.
3. Sort by signal, strongest first. If two are exactly equal, the higher `use_count` goes first.
4. **On a reconnect only:** if the last network is at most 3 dB weaker than the strongest, move it to the front.

The margin is a new setting, `CONFIG_WIFI_LAST_AP_MARGIN_DB` (default 3, range 0 to 20). At 0, the last network goes first only if its signal equals the strongest.

### Examples

| Situation | Last network | Other network | Tried first |
| --- | --- | --- | --- |
| Reconnect | -60 dBm | -58 dBm | Last one (2 dB weaker) |
| Reconnect | -60 dBm | -57 dBm | Last one (exactly 3 dB weaker) |
| Reconnect | -70 dBm | -50 dBm | Other one (20 dB stronger) |
| Reconnect | Not in range | -80 dBm | Other one |
| Start-up | -60 dBm | -58 dBm | Other one (no last network after a restart) |

### When each step applies

| Event | What happens |
| --- | --- |
| Start-up | Scan, rank, then try the list in order, up to 3 attempts per network |
| Link drops | Scan, rank with the last-network rule, then make one attempt at the first network. If it fails, start a normal scan and try the full list |
| `wifi_mgr_reconnect()` | Same as a link drop if the board was connected when it was paused; otherwise same as start-up |
| Already connected | Nothing. The board stays on its network even if a stronger one appears |

## Why these choices

**Why keep the last network at all?** Signal readings vary by a few dB from scan to scan. Without the margin, a board could change networks after a drop for no real gain, and get a new IP address.

**Why only 3 dB?** The margin is not there to prevent ping-pong. After a drop there is no working link to leave, so choosing the strongest network cannot start a switching loop. The margin only avoids pointless changes, so it can be small.

**Why no minimum signal?** Weak networks already end up last. Skipping them could leave a board offline when a weak network is the only one.

**Why not reconnect without scanning?** That could save about 2 s, but the board would be choosing blind and could return to a weak or dead network.

## Setup mode fix

Add a guarded state change for the manager task: it checks for `PROVISIONING` and writes the new state inside one lock, and gives way if setup mode has started. Use it for every change to scanning, connecting or connected that the manager makes on its own. Leaving setup mode on purpose keeps the unguarded version.

If a connection completes just as setup starts, setup wins: the manager drops the link and does not report `CONNECTED`. The app may still see ESP-IDF’s own `IP_EVENT_STA_GOT_IP`.

`wifi_mgr_start_ble_provisioning()` will also cancel a reconnect attempt in progress. Today it only does so during normal connecting.

## Effect on existing apps

- **No API change.** Functions, events and states stay the same.
- **Connection order changes for every app** with more than one stored network.
- **A newly added network is no longer tried first.** Today it gets the highest `use_count` and goes to the front. After this change, its signal decides.
- **A reconnect can land on a different network**, with a different IP address, more often than today.
- **Logs:** each ranked network is printed with its signal strength.

## Not in this version

- **Roaming**, meaning a switch to a stronger network while connected. Planned for 0.7.0, with proper hysteresis: weak for a set time, a clearly stronger candidate, and a minimum time between switches.
- **Setup PIN set by the app at run time.** Planned for 0.6.0.
- **Remembering networks that recently failed.** See the first risk below.

## Known risks

1. **A strong but broken network is tried first every time.** If it gives no IP address, it costs about 24 s at each start-up. After a drop it costs about 34 s: one attempt of 8 s, a second scan, then 3 more attempts.
2. **Retries may pick a weaker radio.** The first attempt is locked to the strongest radio. Later attempts use only the network name, and the driver’s default fast scan may join the first match it finds.
3. **One scan is one sample.** A brief dip can put a good network lower in the list.
4. **Memory:** the reconnect path will hold a full candidate list on the manager task’s stack. The existing compile-time stack check should already cover it, but this needs confirming.

## Test plan

### Simulator (real manager code, fake Wi-Fi driver)

| Test | Pass if |
| --- | --- |
| Start-up, strong network with low `use_count`, weak one with high | Strong one is tried first |
| Equal signals | Higher `use_count` is tried first |
| Reconnect, last network 2, 3 and 4 dB weaker | Kept at 2 and 3, not at 4 |
| Margin set to 0 | Any stronger network wins |
| Last network gone after a drop | Joins the strongest one left, without a second scan |
| Several radios with one name | First attempt goes to the strongest radio |
| Strongest network gives no IP address | Board reaches the next network within 45 s at start-up and 60 s after a drop |
| Setup started at random moments, including as a connection completes | State is always `PROVISIONING` afterwards |
| All 0.5.1 tests | Still pass |

### Build

ESP32 and ESP32-S3 on ESP-IDF 6.0.3, with no warnings.

### Hardware

1. Store two networks, place the board clearly closer to one, and restart. It joins the closer one.
2. Turn that network off. The board moves to the other one.
3. Turn it back on. The board stays where it is, as intended in this version.
4. Pause and reconnect. The board joins the stronger network, or keeps the last one if the two are about equal.
5. Start setup mode while the board is connecting. Setup stays active.

## Questions for the reviewer

1. Is 3 dB a sensible default, given how much ESP32 signal readings vary between scans?
2. Should networks be tried **one attempt each, then a second round**, instead of 3 attempts in a row? That would cut the cost of a strong but broken network from about 24 s to about 8 s, but it is a bigger change.
3. Should retries use a full scan sorted by signal, so they also find the strongest radio? It would use part of the 8 s attempt time.
4. Should a newly added network still get priority for its first connection after setup?
5. Is a patch version right for a change in connection order, or should this be 0.6.0?
6. Should the setup mode fix ship separately, so that a regression can be traced to one change?
7. Is there a case where giving way to setup mode leaves the manager stuck or the app without an expected event?
