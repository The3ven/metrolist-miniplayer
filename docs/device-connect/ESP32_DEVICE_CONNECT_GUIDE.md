# ESP32 Device Connect guide

How to build an ESP32 that pairs with the Metrolist Android app, reconnects
later, mirrors playback and sends transport commands.

Reference implementation: `mock_deviceconnect.py` in this workspace (works,
verified against a real phone) and the notes in
`DEVICE_CONNECT_PROTOCOL_NOTES.md` / `DEVICE_CONNECT_FIELDS.md`.
This guide is the implementation path.

## 1. Choose your role

Device Connect has two roles per session:

- **initiator** - the side that opened the WebSocket.
- **responder** - the side that accepted it.

Separately, playback has a **target** (owns audio, sends STATE/UPDATE) and
**controllers** (attach, send COMMAND). For a display/remote gadget you want:

- WebSocket: run a server on the ESP32 and let the app connect to you
  (ESP = responder), like the Python mock. Or discover the app's service and
  connect out (ESP = initiator). Both are symmetric; this guide assumes the
  server side (responder) because it matches the mock.
- Playback: controller. Send `ATTACH` after pairing, receive `STATE`/`UPDATE`,
  send `COMMAND`.

## 2. Hardware/software stack

| Need | Arduino-ESP32 2.0.x suggestion |
|---|---|
| WebSocket | `WebSocketsServer` (links2004) or `esp_websocket_client` |
| JSON | ArduinoJson 7 (`JsonDocument`, filters) |
| mDNS | `ESPmDNS.h` (`MDNS.begin`, `MDNS.addService`, `MDNS.queryService`) |
| Crypto | mbedTLS (bundled): P-256 ECDH, SHA-256, HMAC, AES-256-GCM, HKDF |
| Storage | `Preferences` (NVS): deviceId, pair secret, peer device id |
| Display | your LCD/OLED/TFT driver |

Constants: max frame 64 KiB, playback chunks 24 KiB, protocol version 2.

## 3. Discovery

Advertise yourself (or find the app) via DNS-SD:

- Service type: `_metrolist-connect._tcp.`
- TXT records: `deviceId`, `deviceName`, `deviceType`
  (`android_phone`, `desktop`, `android_auto`, `wear_os`, `ios`, `unknown`)
- The app's instance name looks like `metrolist-<deviceId>-<8 hex chars>`.
- WebSocket path: `/connect`.

`deviceId`: 1..128 chars of `[A-Za-z0-9_-]`. Generate once and store in NVS.

## 4. Envelope

Every WebSocket text frame:

```json
{"type":"hello_commit","payload":"...","version":2,"encrypted":false,"seq":0}
```

Rules:

- `version` must be 2.
- `hello_commit`/`hello`: cleartext, `seq=0`.
- Everything else: `encrypted=true`, `seq>0`, strictly increasing per sender.
  Drop replays/old sequence numbers.
- Encrypted `payload` = base64(12-byte IV || AES-256-GCM ciphertext+tag).
- AAD = UTF-8 `metrolist-device-connect-v2:<type>:<seq>`.
- Base64 must be canonical (decode then re-encode must match). Reject otherwise.

## 5. Hello exchange

1. You (responder) wait for the app's `hello_commit`, then send yours.
2. Both send `hello` after receiving the peer commit.

```
hello_commit payload: {version, role, deviceId, commitment}
hello payload:        {version, role, deviceId, nonce, publicKey}
```

- `role`: `initiator` or `responder` (must differ from the peer's).
- `nonce`: 16 random bytes, base64.
- `publicKey`: X.509 SubjectPublicKeyInfo DER, base64.
- `commitment = SHA256(length_prefixed("metrolist-device-connect-v2/hello-commit",
   uint32_be(2), role, deviceId, nonce, publicKeyDer))`

`length_prefixed(a,b,...)` = for each part `uint32 big-endian length || bytes`.

Validate the peer commit: version 2, expected role, valid deviceId, != your id,
commitment decodes to 32 bytes and is canonical base64. After receiving the
peer `hello`, recompute its commitment and compare.

## 6. Transcript and keys

```
transcript = SHA256(length_prefixed(
    "metrolist-device-connect-v2", uint32_be(2),
    initiatorCommitment, responderCommitment,
    initiator.role, initiator.deviceId, initiator.nonce, initiator.publicKey,
    responder.role, responder.deviceId, responder.nonce, responder.publicKey))

shared      = ECDH-P256(yourPrivate, peerPublic)      // 32 bytes
outboundKey = HKDF-SHA256(ikm=shared, salt=transcript, info="metrolist-device-connect-v2/<yourRole>")
inboundKey  = HKDF-SHA256(ikm=shared, salt=transcript, info="metrolist-device-connect-v2/<peerRole>")
pairSecret  = HKDF-SHA256(ikm=shared, salt=transcript, info="metrolist-device-connect-v2/pair-secret")
```

HKDF (single block): `PRK = HMAC-SHA256(salt or 32 zero bytes, ikm)`;
`OKM = HMAC-SHA256(PRK, info || 0x01)`.

mbedTLS sketch:

```cpp
// Peer key is SPKI DER:
mbedtls_pk_context pk; mbedtls_pk_init(&pk);
const unsigned char *p = peerDer;
mbedtls_pk_parse_subpubkey(&len, &p, &pk);
mbedtls_ecp_keypair *peer = mbedtls_pk_ec(pk);

// Shared secret:
mbedtls_mpi shared;
mbedtls_ecdh_compute_shared(&peer->grp, &shared, &peer->Q,
                           &ownKey.privateKey(), rng, nullptr);
mbedtls_mpi_write_binary(&shared, out, 32);

// AES-GCM:
mbedtls_gcm_context gcm; mbedtls_gcm_init(&gcm);
mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, len, iv, 12,
                         aad, aadLen, in, out, 16, tag);
```

Export your own public key with `mbedtls_pk_write_pubkey_der`.

## 7. Identity

After keys are derived, both sides send `IDENTITY` (first encrypted message,
`seq=1`):

```
{fingerprint, accountProof, anonymous, resolved, hasPair, supportsCodePairing}
```

For a code-pairing ESP (recommended):

- `supportsCodePairing = true`
- `anonymous` = must equal the peer's `anonymous`
- `resolved = true`
- `fingerprint` = echo the peer's fingerprint (the app requires equality)
- `accountProof` = `""`
- `hasPair` = whether you have a saved pair for this peer

If both support code pairing the app shows a 6-digit SAS and waits for
approval. Compute:

```
pairingTranscript = SHA256(length_prefixed(
    "metrolist-device-connect-v2/mutual-code-pairing", transcript,
    metadata(initiatorIdentity), metadata(responderIdentity)))
// metadata = length_prefixed(fingerprint, bytes[anonymous, resolved, hasPair, supportsCodePairing])
pairSecret = HKDF-SHA256(ikm=pairSecret, salt=pairingTranscript, info="metrolist-device-connect-v2/pair-secret")
transcript = pairingTranscript   // use this for all later proofs
```

SAS code (show it on your display so the user can compare with the phone):

```
bytes = HMAC-SHA256(pairSecret, "metrolist-device-connect-v2/sas")
value = (b0<<24)|(b1<<16)|(b2<<8)|b3
code  = 6 digits of value % 1000000
```

## 8. Pairing and reconnect

Proof format:

```
proof = base64(HMAC-SHA256(secret, length_prefixed(
    "metrolist-device-connect-v2", phase, senderRole,
    senderDeviceId, receiverDeviceId, transcript)))
```

Phases: `pair-request`, `pair-approve`, `pair-commit`, `reconnect`.

### New pair (either side has no saved pair)

1. App sends `pair_request {deviceId, proof}` (secret = pairSecret).
2. You verify, then send `pair_approve {deviceId, proof}`.
3. The user approves on the phone with the SAS visible. The phone sends
   `pair_approve` and `pair_commit`.
4. On the peer's approve: save the pair secret to NVS, send your own
   `pair_commit`.
5. Wait for the app's `device_info`, then send yours.

Pairing deadline: 5 minutes.

### Reconnect (both saved the pair)

After IDENTITY both sides send `pair_proof {deviceId, proof}` with phase
`reconnect` and the saved 32-byte secret (the transcript changes per session,
so proofs are always recomputed). Verify the peer proof, send yours, then wait
for `device_info`.

Store the pair keyed by (peerDeviceId, accountFingerprint, anonymous). The
fingerprint comes from the identity payload.

## 9. Post-auth

`device_info {deviceId, deviceName, model, playbackVersion, supportsPlaybackClock, supportsPlaybackPitch, deviceType}`

Playback requires `playbackVersion = 5` on both sides. Send yours only after
the session is CONNECTED (the app rejects it earlier), then `ATTACH`.

Heartbeat: send `ping {t}` every 5 s, answer `ping` with `pong {t}`. Close and
reconnect after 20 s without traffic. Handshake timeout is 10 s; reconnect
backoff 30 s..10 min.

## 10. Controller playback

Playback messages are `playback` chunks:

```
{"messageId":"<16B base64>","index":0,"count":1,"totalBytes":123,"data":"<base64>"}
```

Reassemble in order (24 KiB per chunk, 10 s deadline), then parse the UTF-8
JSON `DcSyncMessage`.

```
ATTACH:  {"type":"ATTACH"}
COMMAND: {"type":"COMMAND","sessionId":"<from STATE>","queueRevision":N,
          "command":{"action":"PAUSE"}}
```

Command examples: `{"action":"PLAY"}`, `{"action":"PAUSE"}`,
`{"action":"NEXT"}`, `{"action":"PREVIOUS"}`,
`{"action":"SEEK","positionMs":30000}`,
`{"action":"VOLUME","volume":0.5}`, `{"action":"REPEAT"}`.
Queue-indexed commands (NEXT/SELECT/...) must carry the current
`queueRevision`; scalar ones (PLAY/PAUSE/SEEK/VOLUME) don't.

`ATTACH` succeeds only when the phone has a queue loaded; otherwise the app
answers `ERROR {"error":"unavailable"}`.

The app replies with `STATE` (full snapshot, first attach) then `UPDATE`
(scalars) or `STATE` (queue changes). Parse only what you need with an
ArduinoJson filter - a full queue can be tens of KiB.

## 11. Album art

Sources, skip rules and sizing: `DEVICE_CONNECT_PROTOCOL_NOTES.md` §9.
Short version:

- Use `SongItem.thumbnail` (present on every item we saw).
- Skip null/blank, non-http(s) (local files), or images too big for your heap.
- Rewrite the suffix after the last `=` for a smaller image:
  `=w60-h60-l90-rj` ~4 KB, `=w120-h120-l90-rj` ~10 KB, `=s0` ~460 KB.
- `playback.title` is the mix name, not the song. Song metadata lives in
  `queue.displayedItems[currentIndex]`.
- `UPDATE` has no artwork: map its `index` onto the cached queue.

## 12. Pitfalls (learned the hard way)

1. **Defaults are omitted.** A missing `playing` means `false`, missing
   `speed` means `1.0`, missing `volume` means `1.0`, missing `repeatMode`
   means `OFF`. Never keep the previous value for a missing field.
2. **Canonical base64.** The app rejects non-canonical encodings.
3. **Sequence numbers** are per direction; never reuse, never go backwards.
4. **AAD includes the type and seq.** A decryption failure is usually a wrong
   seq or type.
5. **Transcript hash changes** after code pairing - use the pairing transcript
   for every later proof.
6. **Role validation**: the peer role must be the opposite of yours.
7. **Pairing needs a human on the phone** - the app shows the SAS dialog. You
   can auto-approve on the ESP side only.
8. **Wait for device_info before ATTACH**, otherwise the app closes the
   session with "playback before capability negotiation".
9. **AES-GCM IV is 12 random bytes prepended to the ciphertext** on the wire.

## 13. Milestones

- [ ] mDNS discovery + WebSocket connect + `hello_commit`/`hello`
- [ ] transcript + keys derived (compare with the mock's logs)
- [ ] IDENTITY exchanged, SAS displayed
- [ ] Pairing completes and the secret is saved to NVS
- [ ] Reconnect with `pair_proof` after reboot
- [ ] `device_info` + `ATTACH`, STATE parsed
- [ ] COMMANDs (play/pause/next/prev/seek/volume) work from the ESP
- [ ] Display and web portal

## 14. Debugging

- Run `mock_deviceconnect.py` as a reference peer and compare your frames with
  its log (`mock_deviceconnect.py --port 8096`, portal on the same port).
- `adb logcat -s DeviceConnect` shows the app side, including protocol
  violations.
- The app's Device Connect page (Integrations) shows the pairing dialog, the
  SAS and the peer list.
