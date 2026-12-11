# Device Connect sync — handoff

Shared briefing for the two synchronized agents (ESP agent = mini display,
Android agent = phone). Read this and `PROTOCOL.md` fully before acting.
Everything here was verified on the real hardware unless marked HYPOTHESIS.

## Goal

Bring the Metrolist mini display (ESP32-S3) and the Metrolist Android app back
into a synchronized Device Connect state and prove it end to end:

1. both sides hold a pair for each other,
2. a live encrypted session exists,
3. a song playing on the phone is mirrored on the display
   (`/dcstate` shows `connected:true`, a non-empty `title`, `stateCount > 0`).

The wire protocol is stable and working. The two devices are out of sync in
their *pairing state*, and the firmware's session policy no longer matches
this phone. That is what the agents must fix, together.

## Devices and addresses

| What | Value |
| --- | --- |
| Mini display | ESP32-S3, id `esp32-36f13c`, `http://192.168.1.186` (port 80), 20x4 HD44780 LCD |
| Phone | Xiaomi M2006C3LII (Redmi 9i, Android 10), `192.168.1.142`, adb `192.168.1.142:5555` |
| App | `com.metrolist.music.v14test.debug`, activity `com.metrolist.android.MainActivityOriginal` |
| Phone device id | `dK-AImbUB_w2` (changed after the app data was cleared; re-read it from mDNS) |
| Phone app server port | advertised over mDNS `_metrolist-connect._tcp` (was 40875; it changes, never hardcode) |
| PC | `192.168.1.143` |

mDNS check from the PC (lists every `_metrolist-connect._tcp` service with TXT):

```
cd /tmp/opencode && timeout 8 /tmp/opencode/mock-venv/bin/python - <<'PY'
from zeroconf import Zeroconf, ServiceBrowser
import time, socket
zc = Zeroconf(); found = {}
class L:
    def add_service(self, zc, t, name):
        info = zc.get_service_info(t, name)
        s = lambda x: x.decode() if isinstance(x, bytes) else str(x)
        if info: found[s(info.server_key)] = ([socket.inet_ntoa(a) for a in info.addresses], info.port, {s(k): s(v) for k, v in info.properties.items()})
    def update_service(self, zc, t, name): pass
    def remove_service(self, zc, t, name): pass
ServiceBrowser(zc, "_metrolist-connect._tcp.local.", L()); time.sleep(5)
for k, v in found.items(): print(k, '->', v)
zc.close()
PY
```

A stale Python mock (`esp32-mock-esp32-display-001`, 192.168.31.250:8096) is
still advertised from the PC and shows up in the app as "FireArchBox". Ignore it.

## Current state (measured just before the agents started)

| Side | State |
| --- | --- |
| Display | up, `hasPair:false`, no pair stored, idle. Last session: phone dialed in, display showed pairing code `365033`, phone disconnected without sending `pair_request`. |
| Phone | app running, anonymous account (app data was cleared), Device Connect enabled, server advertised. Phone **has a saved pair** for the display (it reported `hasPair=1`). |

So: phone paired, display not. This is the desync to repair.

## Why the app drops the connection (read from the app source)

`DeviceConnectManager.PeerSession.onIdentity` in
`v14-source/shared/src/commonMain/kotlin/com/metrolist/shared/deviceconnect/DeviceConnectManager.kt`:

- Pairing path is `RECONNECT` only when **both** sides report `hasPair`; otherwise `NEW_PAIR`.
- For a `NEW_PAIR` session that the app dialed, it pairs only if
  `allowNewPairing` is true. That is true for a manual **Pair** tap or
  **Connect by IP address**, and false for *automatic* connections, which are
  closed immediately ("peer is not paired; skipping automatic connection.").
- A new pairing always needs the SAS code to be **approved** in the app dialog.
- Duplicate sessions for one peer: the app keeps the *incoming* (display-dialed)
  session only when `phoneId > displayId`, otherwise it keeps its own outgoing
  session. With the current ids `dK-AImbUB_w2 < esp32-36f13c`, so the app
  prefers sessions **it** dials.

Consequences:

1. The display can only be re-paired by a **manual** Pair from the app. Automatic
   connections will keep showing a code on the LCD and then dropping.
2. The firmware currently rejects every incoming connection once it has a pair.
   That rejects exactly the session type this phone prefers, so it must change.

## Protocol facts the firmware relies on (already implemented, keep intact)

- Frames: JSON envelope `{type,payload,version,encrypted,seq}`. Cleartext only for
  `hello_commit`/`hello`, where `payload` is an escaped JSON *string*.
- Roles follow whoever opened the connection: the dialer is `initiator`. Role
  strings, transcript order and key derivation must use the local role.
- The responder sends its `identity` only after receiving the app's, echoing the
  app's `fingerprint` and `anonymous` (the display cannot know them otherwise).
- The display auto-approves a `pair_request`, saves the pair when the app's
  `pair_approve` arrives, and commits.
- Base64 from the app does not re-encode canonically on the ESP: decode with a
  lenient fallback (`unb64Lenient`), never reject on the canonical check.
- `ESPAsyncWebServer` delivers `WS_EVT_DATA` once per TCP fragment: accumulate
  until `info->final`. Large `STATE` snapshots are streamed through
  `DcJsonScanner` (incremental, no DOM).
- After pairing the display is a playback controller: `ATTACH` → `STATE`/`UPDATE`
  → `COMMAND`. `playback` frames sent before the app processed the display's
  `device_info` are a protocol violation, hence the 600–800 ms attach delay.

## Hardware and tooling facts

- The board has **no PSRAM**. Never add `-DBOARD_HAS_PSRAM` (it boot-loops in
  `tlsf_realloc`).
- `Serial` goes to USB-CDC and is not visible on `/dev/ttyUSB0`. Use
  `http://192.168.1.186/dclog` (ring buffer). The UART bridge does show boot and
  crash output: `stty -F /dev/ttyUSB0 115200 raw -echo; timeout 10 cat /dev/ttyUSB0`.
- Display endpoints: `/dcstate` (JSON state), `/dclog` (text), `/dcreset`
  (forgets the pair), `/np` (now-playing snapshot for the LCD/portal).
- Flash: about 40 s, then about 25 s until the HTTP server answers.
- Phone UI: resolve every tap from a fresh `uiautomator dump` by text or
  content-desc. Coordinates change between runs. The pairing dialog is drawn on
  the main screen, behind the settings sheet, so press Back after tapping Pair.
- Phone logs: the video encoder floods logcat. Run `adb logcat -G 32M` first and
  read with `adb logcat -d -s DeviceConnect:V`.
- Installing an APK needs confirmation on the phone
  (`INSTALL_FAILED_USER_RESTRICTED` otherwise).

## Code locations

| What | Path | State |
| --- | --- | --- |
| Firmware build tree | `/tmp/opencode/metrolist-miniplayer` | uncommitted: `src/DeviceConnect.*`, `src/DcWsClient.*`, `src/DcJsonScanner.*`, `src/NetworkModule.*` |
| Firmware synced copy | `/home/FireArch/Documents/v14-mock-workspace/metrolist-miniplayer-src` | keep in sync after every successful flash |
| Firmware transport/protocol | `src/DeviceConnect.cpp`, `src/DeviceConnect.h` | session policy lives in `onWsEvent` (WS_EVT_CONNECT) and `initiatorMain` |
| App repo | `/home/FireArch/Documents/v14-mock-workspace/v14-source` | branch `feat/v13-port-nearby-share`; one uncommitted change: `MetrolistApp.kt` calls `restoreIfEnabled` at startup |
| Protocol notes | `DEVICE_CONNECT_PROTOCOL_NOTES.md`, `DEVICE_CONNECT_FIELDS.md`, `ESP32_DEVICE_CONNECT_GUIDE.md` | in the workspace root |
| Python reference peer | `mock_deviceconnect.py` | working responder reference |

Repo rules (app): never commit, push or open PRs; no commits in the firmware
tree either. Both trees stay uncommitted; report changes instead.

## Open items for the ESP agent

1. Session policy: accept an incoming app connection whenever no session is
   live, and close it only if a session is already live. Drop the
   "reject when paired" rule.
2. Dial out only when it cannot cause a duplicate: no live session, and either
   the phone's id sorts after the display's id (the app then prefers
   display-dialed sessions) or no app connection has arrived for a grace period
   (the app's discovery is unreliable). Dialing still requires a stored pair,
   because the stored fingerprint is needed to speak first.
3. Keep `/dcstate` and `/dclog` truthful; they are the ESP agent's eyes.

## Open items for the Android agent

1. Get the app's DeviceConnect log readable and capture it around each attempt.
2. Perform a **manual** Pair when the board says the display is ready, compare
   the code shown by the app with the code on the display (`/dcstate` → `sas`,
   posted by the ESP agent), and approve only when they match.
3. Start playback and post the song title so the ESP agent can confirm the mirror.
