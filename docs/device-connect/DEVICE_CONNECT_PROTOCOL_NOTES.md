# Metrolist Device Connect v2 - protocol notes (for an ESP32 peer)

Source studied: `v14-source/shared/src/commonMain/kotlin/com/metrolist/shared/deviceconnect/`
(`DeviceConnectManager.kt`, `DeviceConnectPairing.kt`, `DeviceConnectProtocol.kt`,
`DeviceConnectPlayback.kt`, `DeviceConnectRemote.kt`, `DeviceConnectPeerPolicy.kt`,
`AccountIdentity.kt`) plus the JVM/Android actuals.

These notes are the reverse-engineering summary needed to implement a compatible
peer on an ESP32.

## 1. Discovery and transport

- mDNS service type: `_metrolist-connect._tcp.` (DNS-SD, protocol DNS-SD).
- TXT records (all optional for discovery to work, but read by the app):
  - `deviceId` - opaque device id, 1..128 chars of `[A-Za-z0-9_-]`.
  - `deviceName` - display name (sanitized, max 48 chars advertised).
  - `deviceType` - one of `android_phone`, `desktop`, `android_auto`, `wear_os`, `ios`, `unknown`.
- The app registers `metrolist-<deviceId>-<8 char uuid>` on an ephemeral port.
- WebSocket endpoint: `ws://<host>:<port>/connect` (path is always `/connect`).
- Max WebSocket frame: 64 KiB (`DEVICE_CONNECT_MAX_FRAME_BYTES`).
- Hosts accepted for direct connections: private IPv4 (10/8, 172.16/12, 192.168/16,
  100.64/10), IPv6 ULA (fc00::/7) or link-local (fe80::/10). Public IPs/hostnames
  are rejected.
- The app's server binds dual-stack (`::`) on port 0 (ephemeral) unless configured.

## 2. Envelope

Every WebSocket text frame is a JSON `DcWire`:

```json
{"type":"hello_commit","payload":"<string>","version":2,"encrypted":false,"seq":0}
```

- `version` must equal 2 (`DEVICE_CONNECT_PROTOCOL_VERSION`).
- `hello_commit` and `hello` are cleartext (`encrypted=false`, `seq=0`).
- Every other message must be `encrypted=true` with `seq > 0`, strictly increasing
  per sender. Replays / old sequence numbers are dropped.
- `payload` for encrypted messages is base64 of `12-byte IV || AES-GCM ciphertext`.
- AAD = UTF-8 of `metrolist-device-connect-v2:<type>:<seq>`.
- Base64 must be canonical (standard alphabet, padding) - the app rejects
  non-canonical encodings.

## 3. Identity

- Device id: random, generated once and persisted (9 random bytes base64url-ish,
  `+`/`/` replaced by `_`/`-`).
- Account identity (not required for code pairing):
  - `fingerprint = base64(SHA256("metrolist-device-connect-v2/account-scope/<dataSyncId>"))`
  - `accountProof = base64(HMAC-SHA256(credential, "metrolist-device-connect-v2/account-proof/<dataSyncId>"))`
- The fingerprint is only a discovery/UX filter - real authorization is the pair
  secret plus SAS approval.

## 4. Crypto primitives

- EC: NIST P-256 (secp256r1).
- Public keys on the wire: X.509 SubjectPublicKeyInfo DER, base64.
  Private keys (local only): PKCS#8.
- ECDH shared secret: 32 bytes.
- SHA-256, HMAC-SHA256, HKDF-SHA256 (single block, salt = transcript hash).
- AES-256-GCM, 12-byte random IV, 128-bit tag. Wire = IV || ciphertext+tag.
- All multi-part hashes use `length_prefixed`: for each part,
  `uint32 big-endian length || bytes`.

## 5. Handshake (roles)

Two roles: `initiator` (the side that opened the WebSocket) and `responder`
(the side that accepted it). Roles are declared in HELLO and validated
(`localRole != peerRole`).

### 5.1 HELLO commitment exchange

Initiator sends `hello_commit` first; responder replies with its own
`hello_commit`; then both send `hello`.

`HelloCommitPayload = {version, role, deviceId, commitment}`
`HelloPayload = {version, role, deviceId, nonce, publicKey}`

- `nonce`: 16 random bytes, base64.
- `commitment = base64(SHA256(length_prefixed(
    "metrolist-device-connect-v2/hello-commit",
    uint32(2),
    role,
    deviceId,
    nonce,
    publicKeyDER)))`

Validation: version 2, expected role, valid device id, device id != local,
commitment decodes to exactly 32 bytes and is canonical base64.

### 5.2 Transcript hash

After both HELLOs:

```
transcript = SHA256(length_prefixed(
    "metrolist-device-connect-v2",
    uint32(2),
    initiatorCommitment,
    responderCommitment,
    initiator.role, initiator.deviceId, initiator.nonce, initiator.publicKey,
    responder.role, responder.deviceId, responder.nonce, responder.publicKey))
```

Commitments are recomputed from the received HELLO material and must match the
earlier `hello_commit` (commitment mismatch aborts).

### 5.3 Key schedule

```
shared      = ECDH(localPriv, peerPub)                      // 32 bytes
outboundKey = HKDF-SHA256(ikm=shared, salt=transcript, info="metrolist-device-connect-v2/<localRole>")
inboundKey  = HKDF-SHA256(ikm=shared, salt=transcript, info="metrolist-device-connect-v2/<peerRole>")
pairSecret  = HKDF-SHA256(ikm=shared, salt=transcript, info="metrolist-device-connect-v2/pair-secret")
```

HKDF: `PRK = HMAC(salt, ikm)` (salt defaults to 32 zero bytes),
`OKM = HMAC(PRK, info || 0x01)`.

### 5.4 IDENTITY exchange (first encrypted messages, seq 1)

`IdentityPayload = {fingerprint, accountProof, anonymous, resolved, hasPair, supportsCodePairing}`

- Both sides send IDENTITY, encrypted with seq=1.
- If both declare `supportsCodePairing=true` (or both anonymous), the app enters
  mutual code pairing; then identity accountProof is not checked, but:
  - `anonymous` must match on both sides,
  - `fingerprint` must match on both sides (a mock can echo the peer's fingerprint),
  - both must be `resolved`.
- Otherwise (legacy account pairing) the accountProof HMAC is verified.
- Unresolved identities (no dataSyncId) are rejected with `account-unresolved`.

### 5.5 Code pairing transcript and SAS

If both support code pairing:

```
metadata(identity) = length_prefixed(fingerprint,
    bytes[anonymous, resolved, hasPair, supportsCodePairing])  // 1/0 each
pairingTranscript = SHA256(length_prefixed(
    "metrolist-device-connect-v2/mutual-code-pairing",
    transcript,
    metadata(initiatorIdentity),
    metadata(responderIdentity)))
pairSecret = HKDF-SHA256(ikm=pairSecret, salt=pairingTranscript,
    info="metrolist-device-connect-v2/pair-secret")
transcript = pairingTranscript   // used by all later proofs
```

SAS (the 6-digit code shown on both screens):

```
sasBytes = HMAC-SHA256(pairSecret, "metrolist-device-connect-v2/sas")
value    = (b0 << 24) | (b1 << 16) | (b2 << 8) | b3   // unsigned
code     = zero-padded 6 digits of (value % 1_000_000)
```

### 5.6 Proofs

```
proof = base64(HMAC-SHA256(secret, length_prefixed(
    "metrolist-device-connect-v2",
    phase,
    senderRole,
    senderDeviceId,
    receiverDeviceId,
    transcript)))
```

Phases: `pair-request`, `pair-approve`, `pair-commit`, `reconnect`,
`identity` (legacy account proof only).

The receiver recomputes the proof with the mirrored roles/ids.

## 6. Pairing flows

### 6.1 New pair (either side has no saved pair)

1. Initiator sends `pair_request {deviceId, proof}` (secret = current pairSecret).
2. The responder shows "Pair with ...?" with the SAS and (after user approval)
   sends `pair_approve {deviceId, proof}`. The initiator also shows the dialog;
   after approval it sends its `pair_approve`.
3. When both approved, each side saves the pair and sends
   `pair_commit {deviceId, proof}`.
4. On receiving the peer's commit (after local save+commit), the session
   becomes CONNECTED and both send `device_info`.

If one side already has a pair but the other does not, the path is NEW_PAIR and
the SAS must be compared by the user. Pairing deadline: 5 minutes (monotonic).

### 6.2 Reconnect (both have the saved pair)

After IDENTITY, both sides send `pair_proof {deviceId, proof}` with phase
`reconnect` and the *saved* 32-byte pair secret. The transcript is the fresh
session transcript (so the proof is bound to the new keys). When both proofs are
verified the session becomes CONNECTED.

The saved pair record is keyed by `(peerDeviceId, accountFingerprint, anonymous)`
and stores the 32-byte secret (base64) - on the ESP32 put it in NVS.

## 7. Post-auth messages

- `device_info`: `{deviceId, deviceName, model, playbackVersion, supportsPlaybackClock, supportsPlaybackPitch, deviceType}`.
  Playback requires `playbackVersion == 5` on both sides.
- `ping {t}` / `pong {t}`: heartbeat. App pings every 5 s; 20 s without
  traffic closes the link. HANDSHAKE_TIMEOUT is 10 s.
- `bye {reason}`: graceful close.
- `auth_result {accepted, reason}`: pairing rejection
  (`account-mismatch`, `account-unresolved`, `not-paired`, `pairing-rejected`,
  `pairing-storage-failed`).
- Max 8 concurrent connections; incoming unauthenticated connections are
  limited (2 per source IP, 4 total).

## 8. Playback sync (after pairing)

A `PLAYBACK` encrypted message carries a `PlaybackChunkPayload`:

```json
{"messageId":"<base64 16B>","index":0,"count":1,"totalBytes":123,"data":"<base64 slice>"}
```

- Chunks are 24 KiB of the UTF-8 JSON `DcSyncMessage`, in order, same
  messageId/count/totalBytes; assembly times out after 10 s.
- `DcSyncMessage` fields (all optional except type):
  `{type, sessionId, snapshot, command, revision, queueRevision, trackRevision,
    index, positionMs, durationMs, playing, speed, pitch, repeatMode, seek,
    ready, scrobbleSession, volume, auto, pause, error, queueStateId}`
- Types: `ATTACH`, `TRANSFER`, `PULL`, `STATE`, `UPDATE`, `COMMAND`, `RELEASE`, `ERROR`.
- Roles: the *target* owns audio and sends STATE/UPDATE snapshots; *controllers*
  send ATTACH then COMMAND with the target's sessionId.

`DcPlaybackCommand.action` values: `PLAY, PAUSE, SEEK, NEXT, PREVIOUS, SELECT,
REPLACE_QUEUE, ADD, PLAY_NEXT, REMOVE, MOVE, REORDER, CLEAR, SHUFFLE, REPEAT,
SPEED, PITCH, VOLUME, RESTORE_QUEUE, REPLACE_CURRENT`.

Minimal controller flow:

1. `{"type":"ATTACH"}` - the target starts a session from its local playback
   and replies `STATE` with `sessionId`, `snapshot` (queue, playing, position...),
   `queueRevision`, `trackRevision`, `queueStateId`.
2. `{"type":"COMMAND","sessionId":"<id>","command":{"action":"PAUSE"},"queueRevision":<rev>}`
   - queue-indexed commands (NEXT, PREVIOUS, SELECT...) must carry the current
     `queueRevision`; scalar ones (PLAY, PAUSE, SEEK, VOLUME) are not checked.
3. The target applies the command, publishes STATE/UPDATE to all controllers.

A target with an empty queue answers `ERROR {error:"unavailable"}` - the phone
must have something loaded in the player for attach to succeed.

## 9. Artwork sources (album art)

Every artwork-bearing field that can reach the wire, checked against the
Android source and a live session (51-item queue, Dec 2026).

Artwork travels inside the queue snapshot of `STATE` messages
(`DcSyncMessage.snapshot.playback.queue`), not as a separate message.
`UPDATE` carries no artwork; map its `index` onto the last `STATE` queue.

| # | Source | Wire field | Live sample | When present | When to skip on the ESP32 |
|---|--------|-----------|-------------|--------------|---------------------------|
| 1 | Song cover (primary) | `displayedItems[i].thumbnail` (also `originalItems[i].thumbnail`) | `https://yt3.googleusercontent.com/...=w544-h544-l90-rj`, 51/51 items | When the app has a cover for the track | Skip if null/blank, if not `http(s)`, or if the decoded size does not fit your framebuffer/heap |
| 2 | Artist image | `displayedItems[i].artists[].thumbnail` | never set (0/87 artist entries) | Rarely | Usually skip: it is an artist photo, not album art |
| 3 | Album | `displayedItems[i].album` = `{id, name}` | no image field | Always | Always: `AlbumTiny` carries no thumbnail |
| 4 | Video-song fallback (app-side, not on the wire) | song `id` + `musicVideoType` | not exercised (all `MUSIC_VIDEO_TYPE_ATV`) | When `thumbnail` is null and the song is a video song | Only if you replicate the app's `previewThumbnailUrl`: `https://i.ytimg.com/vi/<id>/mqdefault.jpg` |

Notes:

- `DcLocalPlaybackState.title` is the queue/mix name (for example
  "Green Flag Mix"), not the song. Song title, artists and cover live in the
  queue item at `currentIndex`.
- The app sends the queue through `forDeviceConnect()`, which only strips
  `libraryAddToken`/`libraryRemoveToken`; thumbnails are preserved.
- googleusercontent URLs accept a size suffix. Measured on one cover:
  `=s0` 463,495 B, `=w544-h544-l90-rj` 142,625 B, `=w120-h120-l90-rj`
  10,618 B, `=s120` 10,618 B, `=w60-h60-l90-rj` 3,856 B - all `image/jpeg`.
  Rewrite the suffix after the last `=` to request a smaller image.
- Local files (`isLocal=true` or id starting with `local_`) may carry
  `content://` or file-path thumbnails that an ESP32 cannot fetch: skip and
  show a placeholder.
- The phone's artwork cache directory is not exposed on the wire.

## 10. Fields fetched from the app (observed on the wire)

Every field the Android app has actually sent in our sessions, by message.
Remember: kotlinx-serialization omits fields equal to their default, so a
missing field means "default", never "unchanged".

**DcWire envelope (every frame):** `type`, `payload`, `version`, `encrypted`, `seq`

**hello_commit (cleartext):** `version`, `role`, `deviceId`, `commitment`

**hello (cleartext):** `version`, `role`, `deviceId`, `nonce`, `publicKey`

**identity:** `fingerprint`, `accountProof`, `anonymous`, `resolved`, `hasPair`,
`supportsCodePairing`

**pair_proof / pair_request / pair_approve / pair_commit:** `deviceId`, `proof`

**auth_result:** `accepted`, `reason`

**device_info (app):** `deviceId`, `deviceName`, `model`, `playbackVersion`,
`supportsPlaybackClock`, `supportsPlaybackPitch`, `deviceType`
(observed: `y2T5k4cG9wJC`, `Xiaomi M2006C3LII`, `Xiaomi M2006C3LII`, 5, true,
true, `android_phone`)

**ping / pong:** `t`

**bye:** `reason` (omitted when empty)

**playback chunk:** `messageId`, `index`, `count`, `totalBytes`, `data`

**UPDATE (real sample):** `type`, `sessionId`, `revision`, `queueRevision`,
`trackRevision`, `index`, `positionMs`, `durationMs`, `playing` (only when
true), `speed` (only when != 1), `pitch`, `volume` (only when != 1),
`repeatMode` (only when != OFF), `seek` (only when true), `ready` (only when
false), `scrobbleSession`, `queueStateId`

**scrobbleSession:** `songId`, `startedAtTimestamp`, `accumulatedPlayedMs`,
`completed`, `pending`

**STATE:** `type`, `sessionId`, `queueStateId`, `snapshot`:
`DcPlaybackSnapshot{sessionId, revision, queueRevision, trackRevision,
anchorTimeMs, queueStateId, playback}`
`playback` (`DcLocalPlaybackState`): `queue`, `title`, `repeatMode`, `playing`,
`positionMs`, `durationMs`, `speed`, `pitch`, `ready`, `finite`,
`scrobbleSession`, `volume`, `explicitRadioQueue`, `recommendationsLocked`

**queue (`MusicQueueSnapshot`):** `displayedItems`, `originalItems`,
`currentIndex`, `isShuffled`, `originalIndices`, `recommendationsSongsOnly`

**SongItem (real sample):** `id`, `title`, `thumbnail`, `artists`:
`[{id, name, thumbnail?}]`, `album`: `{id, name}`, `duration`, `musicVideoType`,
`queueSourceTitle` (for example `metrolist:queue-source:auto-mix`),
`explicitness`, `playCountText`; other fields such as `isLocal`, `isUploaded`,
`podcastId` are sent only when non-default.

## 11. ESP32 implementation notes

- Crypto: mbedTLS (esp-idf) has P-256 ECDH (`mbedtls_ecdh`), SHA-256,
  HMAC, HKDF (implement 40-line HKDF yourself), AES-256-GCM
  (`mbedtls_gcm_*`). Public key import needs SPKI DER parsing - the simplest is
  `mbedtls_pk_parse_subpubkey` on the DER, and export local pubkey via
  `mbedtls_pk_write_pubkey_der` (SPKI).
- JSON: ArduinoJson (filter to the fields you need; DcWire frames can be 64 KiB).
- WebSocket: `esp_websocket_client` (ws:// is fine - no TLS in this protocol).
- mDNS: `mdns` component - service `_metrolist-connect`, `_tcp`, TXT records
  `deviceId`, `deviceName`, `deviceType`, port = your WS port, path `/connect`.
- Store in NVS: deviceId, pair secret(s), peer device id.
- Watch out: sequence numbers must never repeat per direction; the pair secret
  is only 32 bytes; the transcript changes every session so proofs must be
  computed per connection; SAS must match exactly on both screens before the
  user approves.
- The app only pairs after the user approves on the phone - the ESP32 can
  auto-approve its side, but the phone dialog needs a human tap (or adb input
  automation during development).
