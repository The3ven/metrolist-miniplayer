# Device Connect sync — agent protocol

The two agents cannot talk to each other directly. They synchronize through
files in this directory. Read `HANDOFF.md` first.

## Files and ownership

| File | Writer | Purpose |
| --- | --- | --- |
| `PROTOCOL.md`, `HANDOFF.md` | nobody (read-only) | rules and briefing |
| `esp.md` | ESP agent only | latest display status, one `KEY=VALUE` block |
| `android.md` | Android agent only | latest phone status, one `KEY=VALUE` block |
| `events.log` | both, append only | one line per event |
| `GOAL` | Android agent only | created when the goal is verified |

Rules:

- Never write the other agent's status file. Never edit `PROTOCOL.md` or `HANDOFF.md`.
- Rewrite your own status file atomically: write `esp.md.tmp` then `mv` it over.
- Append events with `>>`, one line, small. Format:
  `date -Is | who | EVENT | detail` (who is `esp` or `android`).
- Read the other side with `cat` before every action that depends on it.
- Refresh your status file every 3–5 s while in an active phase, and always
  right after anything changes.

## Status keys

```
STATUS=<idle|working|waiting|blocked|done>
PHASE=<BASELINE|READY|PAIRING|PAIRED|PLAYBACK|DONE|BLOCKED>
DETAIL=<one line, human readable>
```

Side-specific keys:

- `esp.md`: `HAS_PAIR=<yes|no>`, `PAIR_PEER=<id or empty>`, `CONNECTED=<yes|no>`,
  `SAS_ESP=<code>`, `TITLE=<title>`, `STATE_COUNT=<n>`, `FLASHING=<yes|no>`
- `android.md`: `PHONE_ID=<id>`, `DC_ENABLED=<yes|no>`, `PAIRED_ESP=<yes|no>`,
  `SAS_APP=<code>`, `SONG=<title>`, `APP_LOG=<path to a captured log file>`

## Sequence

### 1. BASELINE (both, immediately)

Collect your facts and publish them with `PHASE=BASELINE`.
Then check compatibility using the other side's file:

- The display's `PAIR_PEER` must be empty or equal to the phone's `PHONE_ID`.
  If it names another id, the ESP agent announces `EVENT=ESP_RESET` in
  `events.log`, calls `http://192.168.1.186/dcreset`, and republishes.
- Both move to `PHASE=READY` when their own facts are published.

### 2. Decide the path (both compute the same answer)

- Display `HAS_PAIR=yes` and phone `PAIRED_ESP=yes`: go to step 5.
- Otherwise pairing is required: continue with step 3.

### 3. PAIRING

1. ESP agent: confirm the display is idle and unpaired, publish
   `STATUS=waiting`, `PHASE=PAIRING`, `DETAIL=ready for manual pair`.
2. Android agent: only when the display file says `PHASE=PAIRING`, start a
   **manual** pair from the app (Pair on the display's row, or Advanced →
   Connect by IP address → `192.168.1.186:80`). Press Back so the pairing
   dialog on the main screen is reachable.
3. Android agent: read the code in the dialog → `SAS_APP=<code>`.
   ESP agent: poll `/dcstate` → `SAS_ESP=<code>`.
4. Android agent: when both files carry a code, compare them.
   - Equal: approve the dialog, append `EVENT=SAS_MATCH`.
   - Different: reject, append `EVENT=SAS_MISMATCH` with both codes, and both
     agents go to `PHASE=BLOCKED`.
5. ESP agent: watch `/dclog` for `pair saved` and `device_info from`.
   Publish `HAS_PAIR=yes`, `CONNECTED=yes`, `PHASE=PAIRED`.
6. Android agent: when the display file says `PHASE=PAIRED`, confirm the app
   shows the display as connected, publish `PAIRED_ESP=yes`, `PHASE=PAIRED`.

If the display file reports `app disconnected` before the pair is saved,
append `EVENT=PAIR_DROPPED`, attach the app log excerpt to `events.log`, both
agents publish what they saw, and retry from step 3.1 at most three times
before going to `PHASE=BLOCKED`.

### 4. Firmware changes (ESP agent only)

The ESP agent may need to change and flash firmware (see HANDOFF). Flashing
reboots the display and drops any session, so:

1. Publish `STATUS=working`, `FLASHING=yes`, `PHASE=BASELINE` with the reason.
2. Flash only while `android.md` shows `STATUS=idle` or a `PHASE` of
   `BASELINE`, `BLOCKED` or `DONE`. Never during `PAIRING`, `PAIRED`, `PLAYBACK`.
3. After the display is back, publish `FLASHING=no` and the new baseline.
   The Android agent resumes from the phase the display publishes.

### 5. CONNECTED (if already paired on both sides)

- ESP agent: publish the session state from `/dcstate`.
- Android agent: make sure Device Connect is enabled and the app is in the
  foreground, then wait for `CONNECTED=yes` (up to 90 s).
- If it does not connect, the ESP agent captures `/dclog`, the Android agent
  captures the app log, both publish `PHASE=BLOCKED` with the evidence and the
  ESP agent evaluates the session-policy change in HANDOFF.

### 6. PLAYBACK and DONE

1. Android agent: start a song in the app, publish `SONG=<title>`,
   `PHASE=PLAYBACK`.
2. ESP agent: confirm `/dcstate` has `connected:true`, a non-empty `title`
   matching `SONG` and `stateCount>0`; publish `TITLE=`, `STATE_COUNT=`.
3. Android agent: when the display file shows the same title, create the
   `GOAL` file containing one line with the title and the time, publish
   `PHASE=DONE`, `STATUS=done`, append `EVENT=GOAL`.
4. ESP agent: on seeing `PHASE=DONE`, publish `PHASE=DONE`, `STATUS=done`.

## Hard limits

- Do not clear the app data (`pm clear`) and do not call `/dcreset` outside the
  steps above. Unannounced resets are what caused the desync.
- Do not touch the other side: the ESP agent never taps the phone UI; the
  Android agent never builds or flashes firmware.
- No git commits or pushes anywhere.
- If blocked, publish `PHASE=BLOCKED` with concrete evidence (log excerpts,
  state values) and stop. Evidence beats guessing.
