# Device Connect v2 - fields fetched from the Metrolist app

Every field the Android app has actually sent over the wire in our sessions
(Android, Metrolist 14.1.0). Grouped by message.

**Important:** payloads are encoded with kotlinx-serialization, which omits any
field equal to its default. A missing field means *default value*
(`playing=false`, `speed=1.0`, `volume=1.0`, `repeatMode=OFF`, ...) - never
"unchanged from the previous message".

## DcWire envelope (every frame)

| Field | Type | Notes |
|---|---|---|
| `type` | string | `hello_commit`, `hello`, `identity`, `pair_*`, `device_info`, `playback`, `ping`, `pong`, `bye`, ... |
| `payload` | string | JSON, or base64(IV‖AES-GCM ciphertext) when encrypted |
| `version` | int | `2` |
| `encrypted` | bool | omitted when `false` |
| `seq` | long | omitted when `0` |

## Handshake (cleartext)

`hello_commit`

| Field | Example |
|---|---|
| `version` | `2` |
| `role` | `initiator` |
| `deviceId` | `y2T5k4cG9wJC` |
| `commitment` | `BhSIntUtEJ8hvbyVa6aFhzhSvy8EcQdvYr2x+yESvg0=` |

`hello`

| Field | Example |
|---|---|
| `version` | `2` |
| `role` | `initiator` |
| `deviceId` | `y2T5k4cG9wJC` |
| `nonce` | base64, 16 bytes |
| `publicKey` | X.509 SubjectPublicKeyInfo DER, base64 |

## identity

| Field | Example |
|---|---|
| `fingerprint` | `xiYWBKB93rF8Y6kWqROYkWkVJjOHvyAKtJda2PUYRx8=` |
| `accountProof` | base64 HMAC (legacy peers only) |
| `anonymous` | `false` |
| `resolved` | `true` |
| `hasPair` | `true` |
| `supportsCodePairing` | `true` |

## Pairing

`pair_proof`, `pair_request`, `pair_approve`, `pair_commit`:

| Field | Notes |
|---|---|
| `deviceId` | sender device id |
| `proof` | base64 HMAC-SHA256 |

`auth_result`:

| Field | Notes |
|---|---|
| `accepted` | bool |
| `reason` | `account-mismatch`, `account-unresolved`, `not-paired`, `pairing-rejected`, `pairing-storage-failed` |

## device_info (sent by the app)

| Field | Observed value |
|---|---|
| `deviceId` | `y2T5k4cG9wJC` |
| `deviceName` | `Xiaomi M2006C3LII` |
| `model` | `Xiaomi M2006C3LII` |
| `playbackVersion` | `5` |
| `supportsPlaybackClock` | `true` |
| `supportsPlaybackPitch` | `true` |
| `deviceType` | `android_phone` |

## Keepalive and control

- `ping` / `pong`: `t` (long, milliseconds)
- `bye`: `reason` (omitted when empty)
- `playback` chunk: `messageId`, `index`, `count`, `totalBytes`, `data`

## DcSyncMessage

### UPDATE (real captured sample)

| Field | Example | Notes |
|---|---|---|
| `type` | `UPDATE` | |
| `sessionId` | `3125683:-3014a54dbe24672f` | |
| `revision` | `4` | |
| `queueRevision` | `1` | |
| `trackRevision` | `1` | |
| `index` | `2` | current queue index |
| `positionMs` | `92622` | |
| `durationMs` | `181521` | |
| `playing` | `true` | only sent when true |
| `speed` | | only sent when != 1 |
| `pitch` | `1.0` | |
| `volume` | | only sent when != 1 |
| `repeatMode` | | only sent when != OFF |
| `seek` | | only sent when true |
| `ready` | | only sent when false |
| `scrobbleSession` | see below | |
| `queueStateId` | `3125683:-653c2778a3e391b0` | |

### scrobbleSession

`songId`, `startedAtTimestamp`, `accumulatedPlayedMs`, `completed`, `pending`

### STATE

Top level: `type`, `sessionId`, `queueStateId`, `snapshot`

`snapshot` (DcPlaybackSnapshot): `sessionId`, `revision`, `queueRevision`,
`trackRevision`, `anchorTimeMs`, `queueStateId`, `playback`

### playback (DcLocalPlaybackState)

| Field | Notes |
|---|---|
| `queue` | see below |
| `title` | queue/mix name, NOT the song title |
| `repeatMode` | `OFF` / `ALL` / `ONE` |
| `playing` | bool |
| `positionMs` | long |
| `durationMs` | long |
| `speed` | float |
| `pitch` | float? |
| `ready` | bool |
| `finite` | bool |
| `scrobbleSession` | object? |
| `volume` | float |
| `explicitRadioQueue` | bool |
| `recommendationsLocked` | bool |

### queue (MusicQueueSnapshot)

| Field | Notes |
|---|---|
| `displayedItems` | list of SongItem |
| `originalItems` | list of SongItem |
| `currentIndex` | int, -1 when empty |
| `isShuffled` | bool |
| `originalIndices` | list of int |
| `recommendationsSongsOnly` | bool |

### SongItem (real sample)

| Field | Example |
|---|---|
| `id` | `0Y_bBV6EsBE` |
| `title` | `Proud Desi` |
| `thumbnail` | `https://yt3.googleusercontent.com/...=w544-h544-l90-rj` |
| `artists` | `[{"id":"UCjgM0_ZByyPPosFJq5wqJEA","name":"Eshan Bhati"}]` |
| `album` | `{"id":"MPREb_4xUSFtTPTAD","name":"Proud Desi"}` |
| `duration` | `176` (seconds) |
| `musicVideoType` | `MUSIC_VIDEO_TYPE_ATV` |
| `queueSourceTitle` | `metrolist:queue-source:auto-mix` |
| `explicitness` | `false` |
| `playCountText` | e.g. `1M plays` |

Additional SongItem fields are sent only when non-default: `thumbnail` variants,
`isLocal`, `isUploaded`, `podcastId`, `playlistSetVideoId`, `year`,
`trackNumber`, and others from the shared model.

## Artwork sources summary

| Source | Field | Practical? |
|---|---|---|
| Song cover | `SongItem.thumbnail` | yes - primary source |
| Artist image | `SongItem.artists[].thumbnail` | rarely present |
| Album | `SongItem.album` | no image field |
| Video-song fallback | derived from `id` + `musicVideoType` | app-side only |

googleusercontent URLs accept a size suffix after the last `=`
(`=s0` original, `=w120-h120-l90-rj` 10.6 KB, `=w60-h60-l90-rj` 3.9 KB).
