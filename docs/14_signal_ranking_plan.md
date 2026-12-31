# Plan: setup mode fix (0.5.2) and strongest network first (0.6.0)

2026-12-31, revision 2 (after design review)

**Status: design proposal.** No code from this plan is released. The latest release is 0.5.1.

**Component:** `embedblocks/wifi-manager`, a Wi-Fi lifecycle manager for ESP-IDF 5.5 and later. Many kinds of apps use it, so the behaviour must make sense in general, not for one product.

## Releases

| Version | Content |
|---|---|
| **0.5.2** | Setup mode fix only |
| **0.6.0** | Strongest network first |
| 0.7.0 | Setup PIN set by the app at run time (not covered here) |
| 0.8.0 | Roaming while connected (not covered here) |

The two changes ship separately so that a regression can be traced to one of them. Apps that depend on `^0.5.0` get the fix automatically, but not the new connection order.

---

# Part 1: setup mode fix (0.5.2)

## Problem

`wifi_mgr_start_ble_provisioning()` runs on the caller's task while the manager task may be changing state or about to call the Wi-Fi driver. Two things can go wrong:

1. The manager overwrites the `PROVISIONING` state. In simulation, setup mode was lost in 1,343 of 8,000 runs on 0.5.0 and on 0.5.1 when setup started 0 to 3 ms after the link came up.
2. The manager starts its own connection after setup has taken over. Guarding only the state does not prevent this: a draft that did so still made such a call in 36 of 8,000 runs.

The simulator uses a fake driver and deliberately unlucky timing. These figures show that the races exist, not how often they happen on hardware.

## Design: the manager steps aside, the caller starts setup

1. The caller posts a setup request, as `wifi_mgr_disconnect()` does for a pause, and waits for confirmation.
2. The manager ends its current scan, attempt or link, sets `PROVISIONING`, and confirms. From then on it makes no Wi-Fi driver calls until setup ends.
3. The caller starts Bluetooth provisioning on its own task, as today, and returns the real result.

The function stays synchronous. Its signature and return values do not change.

### Why the manager does not start Bluetooth itself

It would deadlock when the function is called from an event handler. ESP-IDF 6.0.3 holds the event loop's lock while a handler runs. Starting provisioning registers event handlers, which waits for the same lock without a time limit. The handler would wait for the manager, and the manager for the handler. When the caller's own task does the registering, the lock is recursive and there is no problem. This comes from reading the IDF source; it has not been reproduced on hardware.

### Rules

- **Bounded wait.** The caller waits for a limited time, long enough for the manager's longest step. That includes the 800 ms wait for a disconnect event.
- **A timed-out request is cancelled.** The manager must not enter `PROVISIONING` later with nobody left to start Bluetooth. Confirming and cancelling are decided under the state lock, so exactly one of them wins. If the manager confirmed first, the caller carries on with setup.
- **`wifi_mgr_stop()` releases a waiting caller** with an error.
- **Setup already active or being started:** `ESP_ERR_INVALID_STATE`, as today. If the manager is about to enter setup by itself while a request is pending, it confirms the request instead.
- **A connection that completes at the same moment loses.** The manager drops the link and skips the whole success path: no `CONNECTED` event, no connected bit, no `use_count` increment. The app may still see ESP-IDF's own `IP_EVENT_STA_GOT_IP`.
- **If the board was connected,** the app gets one `DISCONNECTED` event, as today.

### Called from an event handler

The event loop is busy running the handler, so the driver's disconnect event cannot arrive during the call. The manager uses its full 800 ms wait, and the event is delivered after setup has started. It must be ignored there: it must not end setup, count as a failed credential attempt, or produce a second `DISCONNECTED`.

---

# Part 2: strongest network first (0.6.0)

## Problem

- **Signal strength is ignored.** Networks in range are ordered by `use_count`, the number of past successful connections. A network at -93 dBm is tried before one at -60 dBm if it was used more often.
- **A reconnect wastes most of its scan.** After a drop, the manager scans for about 2 s but only checks whether the last network is still there, and returns to it however weak it is.

## Ranking

After every scan made to find a network:

1. Keep the stored networks that are in range.
2. Sort them by signal, strongest first. If two are exactly equal, the higher `use_count` goes first.
3. **On a reconnect only:** if the last network is at most 5 dB weaker than the strongest, move it to the front.

A network's signal is that of the router its first attempt will use (see below).

The margin is a new setting, `CONFIG_WIFI_LAST_AP_MARGIN_DB` (default 5, range 0 to 20). **The default is a judgement, not a measurement.** It avoids changing networks, and possibly the IP address, for a small gain. It is not there to prevent ping-pong: after a drop there is no working link to leave.

| Situation | Last network | Other network | Tried first |
|---|---|---|---|
| Reconnect | -60 dBm | -56 dBm | Last one (4 dB weaker) |
| Reconnect | -60 dBm | -55 dBm | Last one (exactly 5 dB weaker) |
| Reconnect | -70 dBm | -50 dBm | Other one (20 dB stronger) |
| Reconnect | Not in range | -80 dBm | Other one |
| Start-up | -60 dBm | -58 dBm | Other one (no last network after a restart) |

There is no minimum signal. Weak networks already come last, and skipping them could leave a board offline when a weak one is all there is.

## Attempts go in rounds

Today each network gets all its attempts (3 by default) before the next one is tried. Instead, **every network gets one attempt before any gets a second.** The same rule applies at start-up and on reconnect, using the list from the scan already made. After the last round, the manager scans again.

This matters most when a strong network accepts the board but gives no IP address, while the previous network still works. Simulated time to get back online after a drop:

| Design | Median | Slowest |
|---|---|---|
| 0.5.1 | 2.8 s | 3.8 s |
| First version of this plan | 36.7 s | 38.3 s |
| Whole list once before rescanning | 10.7 s | 11.8 s |

## Which router each round uses

Several routers can share one name: mesh nodes, extenders, dual-band routers, or a neighbour's router with the same default name. Signal alone cannot tell them apart.

| Round | Router |
|---|---|
| 1 | The strongest one with this name |
| 2 | The saved one. If it is not in the scan, or was already used in round 1: name only |
| 3 and later | Name only; the driver chooses |

**With `CONFIG_WIFI_MAX_CONNECT_ATTEMPTS` set to 1** there is no second round, so the choice stays as it is today: the saved router if it is in the scan, otherwise name only. Otherwise a neighbour's stronger router could block the right one for good.

## Saving the router

Today only Bluetooth setup saves which router was used. Networks added with `wifi_mgr_add_ap()` have none, so round 2 could not protect them. After a successful connection, save the router if:

- none is saved for this network, or
- the saved one was not in the scan (for example, because it was replaced).

Write it to flash at once, not on the `use_count` schedule. In normal use this is one extra write per network.

## Events

`WIFI_MGR_EVENT_CONNECTING` is still sent once per network per scan, as the header promises ("once per AP, not once per retry"). In later rounds, the last `CONNECTING` event can therefore name a different network from the one being tried. The header will say so. The log shows every attempt.

## Effect on existing apps

- **No API change.** Functions, events and states stay the same.
- **The connection order changes** for every app with more than one stored network.
- **A newly added network is no longer tried first after a restart.** Today it gets the highest `use_count`. With this change, a stronger stored network wins. The first connection is not affected, because setup makes it.
- **A reconnect can land on a different network**, with a different IP address, more often than today.

## Accepted costs

1. **One chance failure can move the board to a weaker network.** If a strong, good network fails its first attempt, the next one is tried, and the board stays there until the link drops. Roaming (0.8.0) is the answer to this.
2. **A strong but broken network costs about 8 s** on every start-up and reconnect.
3. **One scan is one sample.** A brief dip can put a good network lower in the list.

## To confirm while coding

The reconnect path will hold a full candidate list on the manager task's stack. Check that the existing compile-time stack guard covers it.

---

# Test plan

## Simulator: 0.5.2

| Test | Pass if |
|---|---|
| Setup started at random moments: during a scan, just before a connect call, as a connection completes, while paused | State stays `PROVISIONING`, and the manager makes no connect or scan call after confirming |
| A connection completes as setup starts | No `CONNECTED`, no connected bit, no `use_count` increment |
| Setup started from a Wi-Fi manager event handler | Returns within the time limit, no deadlock (needs the event loop lock to be modelled) |
| Late disconnect event after setup started from a handler | Ignored; setup stays active |
| Request times out | Cancelled; the manager never enters `PROVISIONING` for it |
| `wifi_mgr_stop()` while a caller waits | The caller returns with an error; stop succeeds |
| All 0.5.1 tests | Still pass |

## Simulator: 0.6.0

| Test | Pass if |
|---|---|
| Start-up, strong network with low `use_count`, weak one with high | Strong one is tried first |
| Equal signals | Higher `use_count` is tried first |
| Reconnect, last network 4, 5 and 6 dB weaker | Kept at 4 and 5, not at 6 |
| Margin set to 0 | Any stronger network wins |
| Drop; strongest network gives no IP, previous one works | Back online within 20 s |
| Start-up; strongest network gives no IP | On the next network within 20 s |
| Neighbour's stronger router with the same name | Round 2 uses the saved router and connects |
| Same, with 1 connect attempt | The only attempt uses the saved router |
| Network added by the app, first connection | Router saved to flash at once |
| Saved router missing from the scan, connection succeeds | Saved router is updated |
| `CONNECTING` over three rounds | Sent once per network |

## Build

ESP32 and ESP32-S3 on ESP-IDF 6.0.3, with no warnings.

## Hardware: 0.5.2

1. Start setup while the board is connecting. Setup stays active and the phone can finish it.
2. Start setup from an event handler. The board does not hang.

## Hardware: 0.6.0

1. Store two networks, place the board clearly closer to one, and restart. It joins the closer one.
2. Turn that network off. The board moves to the other one.
3. Turn it back on. The board stays where it is, as intended in this version.
4. While connected to the weaker network, turn off DHCP on the stronger one, then disconnect and reconnect. The board is back on the weaker one within 20 s.
