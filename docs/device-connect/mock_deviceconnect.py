#!/usr/bin/env python3
"""
Mock DeviceConnect peer + controller for Metrolist v14.

Implements the DeviceConnect v2 wire protocol so an ESP32 (or this mock) shows
up as a pairable device in the Metrolist app, pairs with it, reconnects with the
saved pair secret, and controls playback (attach as controller + COMMAND).

Crypto: secp256r1 ECDH, HKDF-SHA256, AES-GCM (12-byte IV || ciphertext),
SHA-256 commitment, HMAC-SHA256 proofs.

Run:
  source /tmp/opencode/mock-venv/bin/activate
  python mock_deviceconnect.py [--port 8096]

Then in the app: Integrations -> Device Connect -> enable, tap the discovered
device, approve the pairing code on the phone.

Control playback once connected:
  curl "http://localhost:8096/ctl?a=pause"
  curl "http://localhost:8096/ctl?a=play"
  curl "http://localhost:8096/ctl?a=next"
  curl "http://localhost:8096/ctl?a=prev"
  curl "http://localhost:8096/ctl?a=seek&ms=30000"
  curl "http://localhost:8096/ctl?a=volume&v=0.5"
  curl "http://localhost:8096/state"
"""
import argparse
import asyncio
import base64
import hashlib
import hmac
import json
import os
import socket
import struct
import time
import uuid

from aiohttp import web, WSMsgType
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from zeroconf import ServiceInfo, Zeroconf

PROTOCOL_VERSION = 2
HELLO_NONCE_BYTES = 16
HELLO_COMMITMENT_BYTES = 32
TRANSCRIPT_LABEL = "metrolist-device-connect-v2"
HELLO_COMMITMENT_LABEL = f"{TRANSCRIPT_LABEL}/hello-commit"
HEARTBEAT_TIMEOUT = 20.0
DEVICE_ID = "mock-esp32-display-001"
DEVICE_NAME = "ESP32 Mini Display (mock)"
PAIR_SECRET_LABEL = f"{TRANSCRIPT_LABEL}/pair-secret"
SAS_LABEL = f"{TRANSCRIPT_LABEL}/sas"
SAS_MODULUS = 1000000
PAIR_STORE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "dc_pairing.json")
DEVICE_INFO = {
    "deviceId": DEVICE_ID,
    "deviceName": DEVICE_NAME,
    "model": DEVICE_NAME,
    "playbackVersion": 5,
    "supportsPlaybackClock": True,
    "supportsPlaybackPitch": True,
    "deviceType": "android_phone",
}

ui_clients = set()
current_sas = ""
control_queue = None  # asyncio.Queue of DcPlaybackCommand dicts
connection_state = {
    "connected": False,
    "sessionId": None,
    "revision": 0,
    "queueRevision": 0,
    "trackRevision": 0,
    "index": -1,
    "queueLength": 0,
    "playing": None,
    "title": None,
    "artist": None,
    "album": None,
    "songId": None,
    "thumbnail": None,
    "queueTitle": None,
    "positionMs": 0,
    "durationMs": 0,
    "speed": 1.0,
    "pitch": None,
    "volume": None,
    "repeatMode": None,
    "peerDeviceId": None,
    "peerDeviceName": None,
    "peerModel": None,
    "peerPlaybackVersion": None,
    "peerSupportsClock": None,
    "peerSupportsPitch": None,
    "lastUpdate": None,
}

# Incoming playback chunk assembly: messageId -> {header, chunks}
chunk_assemblies = {}

# Latest displayedItems from a STATE snapshot, so UPDATE index changes can be
# mapped back to the song that is now playing.
queue_items_cache = []


def song_summary(song):
    if not song:
        return {}
    artists = ", ".join(a.get("name", "") for a in (song.get("artists") or []) if a.get("name"))
    album = (song.get("album") or {}).get("name")
    return {
        "title": song.get("title"),
        "artist": artists or None,
        "album": album,
        "songId": song.get("id"),
        "thumbnail": song.get("thumbnail"),
    }


def b64e(data):
    return base64.b64encode(data).decode()


def b64d(s):
    return base64.b64decode(s)


def sha256(data):
    return hashlib.sha256(data).digest()


def hmac_sha256(key, data):
    return hmac.new(key, data, hashlib.sha256).digest()


def length_prefixed(*parts):
    out = bytearray()
    for part in parts:
        out += struct.pack(">I", len(part)) + part
    return bytes(out)


def hello_commitment(role, device_id, nonce, public_key):
    return sha256(length_prefixed(
        HELLO_COMMITMENT_LABEL.encode(),
        PROTOCOL_VERSION.to_bytes(4, "big"),
        role.encode(),
        device_id.encode(),
        nonce,
        public_key,
    ))


def hkdf_sha256(ikm, salt, info):
    prk = hmac_sha256(salt if salt else bytes(32), ikm)
    return hmac_sha256(prk, info + b"\x01")


def compute_proof(secret, phase, sender_role, sender_id, receiver_id, transcript_hash):
    return b64e(hmac_sha256(secret, length_prefixed(
        TRANSCRIPT_LABEL.encode(),
        phase.encode(),
        sender_role.encode(),
        sender_id.encode(),
        receiver_id.encode(),
        transcript_hash,
    )))


def proof_matches(secret, proof, phase, sender_role, sender_id, receiver_id, transcript_hash):
    expected = compute_proof(secret, phase, sender_role, sender_id, receiver_id, transcript_hash)
    return hmac.compare_digest(expected, proof)


def load_pair():
    try:
        with open(PAIR_STORE) as f:
            data = json.load(f)
        data["secret"] = b64d(data["secret"])
        return data
    except Exception:
        return None


def save_pair(peer_device_id, secret, fingerprint):
    with open(PAIR_STORE, "w") as f:
        json.dump({
            "peerDeviceId": peer_device_id,
            "secret": b64e(secret),
            "fingerprint": fingerprint,
            "savedAt": int(time.time()),
        }, f, indent=2)
    print(f"[pair] saved pairing with {peer_device_id} to {PAIR_STORE}")


class CryptoSession:
    def __init__(self, is_initiator):
        self.is_initiator = is_initiator
        self.role = "initiator" if is_initiator else "responder"
        self.peer_role = "responder" if is_initiator else "initiator"
        self.private_key = ec.generate_private_key(ec.SECP256R1())
        self.public_key = self.private_key.public_key().public_bytes(
            serialization.Encoding.DER,
            serialization.PublicFormat.SubjectPublicKeyInfo,
        )
        self.nonce = os.urandom(HELLO_NONCE_BYTES)
        self.commitment = hello_commitment(self.role, DEVICE_ID, self.nonce, self.public_key)
        self.shared_secret = None
        self.outbound_key = None
        self.inbound_key = None
        self.seq_out = 0
        self.seq_in = 0
        self.peer_public_key = None
        self.peer_nonce = None
        self.transcript_hash = None
        self.pair_secret = None

    def derive_keys(self, peer_public_key_der, peer_nonce, transcript_hash):
        peer_pub = serialization.load_der_public_key(peer_public_key_der)
        shared = self.private_key.exchange(ec.ECDH(), peer_pub)
        self.shared_secret = shared
        self.peer_public_key = peer_public_key_der
        self.peer_nonce = peer_nonce
        self.transcript_hash = transcript_hash
        if self.is_initiator:
            self.outbound_key = hkdf_sha256(shared, transcript_hash, f"{TRANSCRIPT_LABEL}/initiator".encode())
            self.inbound_key = hkdf_sha256(shared, transcript_hash, f"{TRANSCRIPT_LABEL}/responder".encode())
        else:
            self.outbound_key = hkdf_sha256(shared, transcript_hash, f"{TRANSCRIPT_LABEL}/responder".encode())
            self.inbound_key = hkdf_sha256(shared, transcript_hash, f"{TRANSCRIPT_LABEL}/initiator".encode())
        self.pair_secret = hkdf_sha256(shared, transcript_hash, PAIR_SECRET_LABEL.encode())

    def encrypt(self, plaintext, msg_type, seq):
        aesgcm = AESGCM(self.outbound_key)
        iv = os.urandom(12)
        aad = f"{TRANSCRIPT_LABEL}:{msg_type}:{seq}".encode()
        ct = aesgcm.encrypt(iv, plaintext.encode(), aad)
        return b64e(iv + ct)

    def decrypt(self, data_b64, msg_type, seq):
        raw = b64d(data_b64)
        iv = raw[:12]
        ct = raw[12:]
        aad = f"{TRANSCRIPT_LABEL}:{msg_type}:{seq}".encode()
        aesgcm = AESGCM(self.inbound_key)
        return aesgcm.decrypt(iv, ct, aad).decode()


async def send_encrypted(ws, session, msg_type, payload):
    session.seq_out += 1
    enc = session.encrypt(json.dumps(payload), msg_type, session.seq_out)
    wire = {"type": msg_type, "payload": enc, "version": PROTOCOL_VERSION,
            "encrypted": True, "seq": session.seq_out}
    await ws.send_str(json.dumps(wire))
    print(f"[send] {msg_type} (seq={session.seq_out})")
    return session.seq_out


def chunk_sync_message(sync_msg):
    raw = json.dumps(sync_msg, separators=(",", ":")).encode()
    message_id = b64e(os.urandom(16))
    chunk_bytes = 24 * 1024
    count = (len(raw) + chunk_bytes - 1) // chunk_bytes
    chunks = []
    for index in range(count):
        start = index * chunk_bytes
        chunks.append({
            "messageId": message_id,
            "index": index,
            "count": count,
            "totalBytes": len(raw),
            "data": b64e(raw[start:start + chunk_bytes]),
        })
    return chunks


async def send_sync(ws, session, sync_msg):
    """Send a DcSyncMessage wrapped in PlaybackChunkPayload chunks."""
    for chunk in chunk_sync_message(sync_msg):
        await send_encrypted(ws, session, "playback", chunk)


def assemble_chunk(chunk):
    """Return the assembled DcSyncMessage dict when the last chunk arrives."""
    message_id = chunk.get("messageId", "")
    if message_id not in chunk_assemblies:
        total = chunk.get("totalBytes", 0)
        chunk_assemblies[message_id] = {"bytes": bytearray(total), "next": 0,
                                        "count": chunk.get("count", 0), "total": total}
    asm = chunk_assemblies[message_id]
    data = b64d(chunk.get("data", ""))
    index = chunk.get("index", 0)
    asm["bytes"][index * 24 * 1024:index * 24 * 1024 + len(data)] = data
    asm["next"] += 1
    if asm["next"] == asm["count"]:
        del chunk_assemblies[message_id]
        try:
            return json.loads(bytes(asm["bytes"]).decode())
        except Exception as e:
            print(f"[playback] assembly parse failed: {e}")
    return None


async def handle_sync_message(msg):
    global queue_items_cache
    t = msg.get("type")
    if t == "STATE":
        snapshot = msg.get("snapshot") or {}
        playback = snapshot.get("playback") or {}
        queue = playback.get("queue") or {}
        items = queue.get("displayedItems") or []
        index = queue.get("currentIndex", -1)
        queue_items_cache = items
        song = song_summary(items[index] if 0 <= index < len(items) else None)
        connection_state.update({
            "sessionId": msg.get("sessionId") or snapshot.get("sessionId"),
            "queueRevision": snapshot.get("queueRevision", 0),
            "trackRevision": snapshot.get("trackRevision", 0),
            "revision": snapshot.get("revision", 0),
            "index": index,
            "queueLength": len(items),
            # playback.title is the queue/mix name, not the song title.
            "queueTitle": playback.get("title"),
            "title": song.get("title") or playback.get("title"),
            "artist": song.get("artist"),
            "album": song.get("album"),
            "songId": song.get("songId"),
            "thumbnail": song.get("thumbnail"),
            # Defaults are omitted on the wire (kotlinx-serialization), so
            # apply the protocol defaults explicitly.
            "playing": playback.get("playing", False),
            "positionMs": playback.get("positionMs", 0),
            "durationMs": playback.get("durationMs", 0),
            "speed": playback.get("speed", 1.0),
            "pitch": playback.get("pitch"),
            "volume": playback.get("volume", 1.0),
            "repeatMode": playback.get("repeatMode", "OFF"),
            "lastUpdate": time.time(),
        })
        print(f"[state] session={connection_state['sessionId']} "
              f"playing={connection_state['playing']} song={connection_state['title']!r} "
              f"artist={connection_state['artist']!r} queue={connection_state['queueTitle']!r} "
              f"pos={connection_state['positionMs']} queueRev={connection_state['queueRevision']}")
    elif t == "UPDATE":
        index = msg.get("index", connection_state["index"])
        # kotlinx-serialization omits values equal to their defaults: a missing
        # "playing" means False, a missing speed means 1.0, and so on.
        connection_state.update({
            "revision": msg.get("revision", connection_state["revision"]),
            "queueRevision": msg.get("queueRevision", connection_state["queueRevision"]),
            "trackRevision": msg.get("trackRevision", connection_state["trackRevision"]),
            "index": index,
            "playing": msg.get("playing", False),
            "positionMs": msg.get("positionMs", 0),
            "durationMs": msg.get("durationMs", connection_state["durationMs"]),
            "speed": msg.get("speed", 1.0),
            "pitch": msg.get("pitch"),
            "volume": msg.get("volume", 1.0),
            "repeatMode": msg.get("repeatMode", "OFF"),
            "lastUpdate": time.time(),
        })
        if 0 <= index < len(queue_items_cache):
            song = song_summary(queue_items_cache[index])
            connection_state.update({
                "title": song.get("title"),
                "artist": song.get("artist"),
                "album": song.get("album"),
                "songId": song.get("songId"),
                "thumbnail": song.get("thumbnail"),
            })
        print(f"[update raw] {json.dumps(msg)}")
        print(f"[update] playing={connection_state['playing']} pos={connection_state['positionMs']} "
              f"song={connection_state['title']!r} "
              f"queueRev={connection_state['queueRevision']} trackRev={connection_state['trackRevision']}")
    elif t == "ERROR":
        print(f"[error] target error: {msg.get('error')}")
        await broadcast_ui({"event": "error", "error": msg.get("error"), "at": time.time()})
        return
    else:
        print(f"[sync] {t}: {json.dumps(msg)[:300]}")
    await broadcast_ui_state(t)


async def broadcast_ui(msg):
    for c in list(ui_clients):
        try:
            await c.send_str(json.dumps(msg))
        except Exception:
            pass


def saved_pair_summary():
    pair = load_pair()
    if not pair:
        return None
    return {"peerDeviceId": pair.get("peerDeviceId"), "savedAt": pair.get("savedAt"),
            "fingerprint": pair.get("fingerprint")}


async def broadcast_ui_state(event="state"):
    await broadcast_ui({
        "event": event,
        "at": time.time(),
        "state": connection_state,
        "sas": current_sas,
        "savedPair": saved_pair_summary(),
    })


def command_from_action(action, ms=0, v=None):
    cmd = {"action": action}
    if action == "seek":
        cmd["action"] = "SEEK"
        cmd["positionMs"] = int(ms)
    elif action == "volume":
        cmd["action"] = "VOLUME"
        cmd["volume"] = float(v if v is not None else 0.5)
    elif action == "next":
        cmd["action"] = "NEXT"
    elif action == "prev":
        cmd["action"] = "PREVIOUS"
    elif action == "play":
        cmd["action"] = "PLAY"
    elif action == "pause":
        cmd["action"] = "PAUSE"
    else:
        cmd["action"] = action.upper()
    return cmd


async def handle_connection(ws, request):
    remote = request.remote if request else "unknown"
    print(f"[conn] new connection from {remote}")
    session = None
    try:
        # Phase 1: receive HELLO_COMMIT from app
        raw = await ws.receive()
        if raw.type != WSMsgType.TEXT:
            await ws.close()
            return
        print(f"[recv raw] {raw.data}")
        msg = json.loads(raw.data)
        print(f"[recv] {msg.get('type')}")
        if msg.get("type") != "hello_commit":
            print("[err] expected hello_commit")
            await ws.close()
            return

        commit_payload = json.loads(msg["payload"])
        peer_role_str = commit_payload["role"]
        peer_device_id = commit_payload["deviceId"]
        peer_commitment = commit_payload["commitment"]

        # We are responder (app is initiator)
        session = CryptoSession(is_initiator=False)

        # Send our HELLO_COMMIT
        our_commit = {
            "type": "hello_commit",
            "payload": json.dumps({
                "version": PROTOCOL_VERSION,
                "role": "responder",
                "deviceId": DEVICE_ID,
                "commitment": b64e(session.commitment),
            }),
            "version": PROTOCOL_VERSION,
            "encrypted": False,
        }
        await ws.send_str(json.dumps(our_commit))
        print("[send] hello_commit")

        # Phase 2: receive HELLO from app
        raw = await ws.receive()
        if raw.type != WSMsgType.TEXT:
            await ws.close()
            return
        print(f"[recv raw] {raw.data}")
        msg = json.loads(raw.data)
        print(f"[recv] {msg.get('type')}")
        if msg.get("type") != "hello":
            print("[err] expected hello")
            await ws.close()
            return

        hello_payload = json.loads(msg["payload"])
        peer_public_key = b64d(hello_payload["publicKey"])
        peer_nonce = b64d(hello_payload["nonce"])
        peer_device_id_hello = hello_payload["deviceId"]

        # Send our HELLO
        our_hello = {
            "type": "hello",
            "payload": json.dumps({
                "version": PROTOCOL_VERSION,
                "role": "responder",
                "deviceId": DEVICE_ID,
                "nonce": b64e(session.nonce),
                "publicKey": b64e(session.public_key),
            }),
            "version": PROTOCOL_VERSION,
            "encrypted": False,
        }
        await ws.send_str(json.dumps(our_hello))
        print("[send] hello")

        # Compute transcript hash
        initiator_material = (peer_role_str, peer_device_id_hello, peer_nonce, peer_public_key)
        responder_material = ("responder", DEVICE_ID, session.nonce, session.public_key)

        def make_commitment(role, device_id, nonce, pub_key):
            return hello_commitment(role, device_id, nonce, pub_key)

        initiator_commitment = make_commitment(*initiator_material)
        responder_commitment = make_commitment(*responder_material)

        transcript = length_prefixed(
            TRANSCRIPT_LABEL.encode(),
            PROTOCOL_VERSION.to_bytes(4, "big"),
            initiator_commitment,
            responder_commitment,
            initiator_material[0].encode(),
            initiator_material[1].encode(),
            initiator_material[2],
            initiator_material[3],
            responder_material[0].encode(),
            responder_material[1].encode(),
            responder_material[2],
            responder_material[3],
        )
        transcript_hash = sha256(transcript)
        session.derive_keys(peer_public_key, peer_nonce, transcript_hash)
        print("[crypto] keys derived")
        print(f"[crypto] shared_secret={session.shared_secret.hex()}")
        print(f"[crypto] transcript_hash={transcript_hash.hex()}")
        print(f"[crypto] outbound_key={session.outbound_key.hex()}")
        print(f"[crypto] inbound_key={session.inbound_key.hex()}")
        print(f"[crypto] pair_secret={session.pair_secret.hex()}")

        saved_pair = load_pair()
        if saved_pair and saved_pair.get("peerDeviceId") != peer_device_id_hello:
            print(f"[pair] saved pair is for {saved_pair.get('peerDeviceId')}, not {peer_device_id_hello}; ignoring")
            saved_pair = None
        has_pair = saved_pair is not None

        # Phase 3: IDENTITY
        raw = await ws.receive()
        if raw.type != WSMsgType.TEXT:
            await ws.close()
            return
        print(f"[recv raw] {raw.data}")
        msg = json.loads(raw.data)
        print(f"[recv] {msg.get('type')} (encrypted={msg.get('encrypted')})")
        identity = {}
        peer_fingerprint = ""
        if msg.get("encrypted"):
            payload_str = session.decrypt(msg["payload"], msg.get("type", ""), msg.get("seq", 0))
            identity = json.loads(payload_str)
            print(f"[identity] peer: {identity}")
            peer_fingerprint = identity.get("fingerprint", "")

        # Send our identity (use peer's fingerprint to pass sameFingerprint check)
        our_identity = {
            "fingerprint": peer_fingerprint if peer_fingerprint else "mock-fingerprint",
            "accountProof": "",
            "anonymous": identity.get("anonymous", False),
            "resolved": True,
            "hasPair": has_pair,
            "supportsCodePairing": True,
        }
        await send_encrypted(ws, session, "identity", our_identity)
        print(f"[send] identity (encrypted): {json.dumps(our_identity)}")

        # Compute code pairing transcript (app is initiator, mock is responder)
        if our_identity.get("supportsCodePairing") and identity.get("supportsCodePairing"):
            initiator_identity = identity  # app is initiator
            responder_identity = our_identity  # mock is responder

            def make_metadata(ident):
                anon = 1 if ident.get("anonymous") else 0
                res = 1 if ident.get("resolved") else 0
                hp = 1 if ident.get("hasPair") else 0
                scp = 1 if ident.get("supportsCodePairing") else 0
                return length_prefixed(
                    ident.get("fingerprint", "").encode(),
                    bytes([anon, res, hp, scp]),
                )

            meta_initiator = make_metadata(initiator_identity)
            meta_responder = make_metadata(responder_identity)

            new_transcript = sha256(length_prefixed(
                f"{TRANSCRIPT_LABEL}/mutual-code-pairing".encode(),
                transcript_hash,
                meta_initiator,
                meta_responder,
            ))

            session.pair_secret = hkdf_sha256(session.pair_secret, new_transcript, PAIR_SECRET_LABEL.encode())
            transcript_hash = new_transcript
            session.transcript_hash = new_transcript
            print("[crypto] code pairing transcript computed")
            print(f"[crypto] new_transcript={new_transcript.hex()}")
            print(f"[crypto] pair_secret={session.pair_secret.hex()}")

        # Compute SAS code (after code pairing transcript)
        sas_bytes = hmac_sha256(session.pair_secret, SAS_LABEL.encode())
        sas_value = ((sas_bytes[0] & 0xff) << 24) | ((sas_bytes[1] & 0xff) << 16) | ((sas_bytes[2] & 0xff) << 8) | (sas_bytes[3] & 0xff)
        sas_code = str(sas_value % SAS_MODULUS).zfill(6)
        print(f"\n*** PAIRING CODE: {sas_code} ***")
        print("Verify this matches the code shown in the app!\n")
        global current_sas
        current_sas = sas_code
        await broadcast_ui_state("reconnecting" if has_pair else "pairing")

        # Phase 4: pairing / reconnect loop
        peer_device_id = peer_device_id_hello
        paired = False
        our_proof_sent = False
        peer_proof_verified = False
        our_commit_sent = False
        peer_approved = False

        while not paired:
            try:
                raw = await asyncio.wait_for(ws.receive(), timeout=60.0)
            except asyncio.TimeoutError:
                print("[timeout] waiting for pair message")
                break
            if raw.type != WSMsgType.TEXT:
                continue
            print(f"[recv raw] {raw.data}")
            msg = json.loads(raw.data)
            msg_type = msg.get("type", "")
            print(f"[recv] {msg_type}")

            if msg.get("encrypted"):
                try:
                    payload_str = session.decrypt(msg["payload"], msg_type, msg.get("seq", 0))
                    data = json.loads(payload_str)
                    print(f"[decrypted] {data}")
                except Exception as e:
                    print(f"[err] decrypt failed: {e}")
                    continue
            else:
                data = json.loads(msg.get("payload", "{}"))
                print(f"[plain] {data}")

            if msg_type == "pair_proof":
                peer_device_id = data.get("deviceId", peer_device_id)
                print(f"[pair] received PAIR_PROOF from {peer_device_id}")
                if not has_pair:
                    print("[pair] unexpected pair_proof without a saved pair; ignoring")
                    continue
                ok = proof_matches(saved_pair["secret"], data.get("proof", ""), "reconnect",
                                   "initiator", peer_device_id, DEVICE_ID, transcript_hash)
                print(f"[pair] reconnect proof verified={ok}")
                if not ok:
                    continue
                peer_proof_verified = True
                if not our_proof_sent:
                    proof = compute_proof(saved_pair["secret"], "reconnect", "responder",
                                          DEVICE_ID, peer_device_id, transcript_hash)
                    await send_encrypted(ws, session, "pair_proof", {"deviceId": DEVICE_ID, "proof": proof})
                    our_proof_sent = True
                    print("[send] pair_proof (reconnect)")
                # Keep looping until the app's device_info confirms CONNECTED.

            elif msg_type == "pair_request":
                peer_device_id = data.get("deviceId", "")
                print(f"[pair] received PAIR_REQUEST from {peer_device_id}")
                # Auto-approve on this side.
                proof = compute_proof(session.pair_secret, "pair-approve", "responder", DEVICE_ID,
                                      peer_device_id, transcript_hash)
                await send_encrypted(ws, session, "pair_approve", {"deviceId": DEVICE_ID, "proof": proof})

            elif msg_type == "pair_approve":
                peer_device_id = data.get("deviceId", peer_device_id)
                print(f"[pair] received PAIR_APPROVE from {peer_device_id}")
                peer_approved = True
                if not our_commit_sent:
                    save_pair(peer_device_id, session.pair_secret, peer_fingerprint)
                    proof = compute_proof(session.pair_secret, "pair-commit", "responder", DEVICE_ID,
                                          peer_device_id, transcript_hash)
                    await send_encrypted(ws, session, "pair_commit", {"deviceId": DEVICE_ID, "proof": proof})
                    our_commit_sent = True

            elif msg_type == "pair_commit":
                peer_device_id = data.get("deviceId", peer_device_id)
                print(f"[pair] received PAIR_COMMIT from {peer_device_id}")
                # The app saved and committed; we already saved on approve.
                # Wait for its device_info to confirm the session is CONNECTED.

            elif msg_type == "device_info":
                print(f"[device_info] {data}")
                connection_state.update({
                    "peerDeviceId": data.get("deviceId", peer_device_id),
                    "peerDeviceName": data.get("deviceName"),
                    "peerModel": data.get("model"),
                    "peerPlaybackVersion": data.get("playbackVersion"),
                    "peerSupportsClock": data.get("supportsPlaybackClock"),
                    "peerSupportsPitch": data.get("supportsPlaybackPitch"),
                })
                paired = True

            elif msg_type == "ping":
                await send_encrypted(ws, session, "pong", {"t": data.get("t", 0)})

            elif msg_type == "bye":
                print("[info] received bye")
                break

            else:
                print(f"[recv] unhandled: {msg_type}")

        if not paired:
            print("[pair] pairing did not complete")
            return

        print("[pair] PAIRING COMPLETE!")
        connection_state["connected"] = True
        await broadcast_ui_state("paired")

        # Phase 5: announce capabilities, then attach as controller.
        # The app ignores playback until it received our device_info.
        await send_encrypted(ws, session, "device_info", DEVICE_INFO)
        await asyncio.sleep(0.4)
        await send_sync(ws, session, {"type": "ATTACH"})

        last_heartbeat = time.time()
        last_ping = 0.0
        while True:
            # Drain queued control commands first.
            while control_queue is not None and not control_queue.empty():
                cmd = control_queue.get_nowait()
                if not connection_state.get("sessionId"):
                    print(f"[ctl] no session yet; dropping {cmd}")
                    continue
                sync = {
                    "type": "COMMAND",
                    "sessionId": connection_state["sessionId"],
                    "command": cmd,
                    "queueRevision": connection_state.get("queueRevision", 0),
                }
                await send_sync(ws, session, sync)
                print(f"[ctl] sent COMMAND {cmd}")

            try:
                raw = await asyncio.wait_for(ws.receive(), timeout=1.0)
            except asyncio.TimeoutError:
                now = time.time()
                if now - last_ping >= 5.0:
                    await send_encrypted(ws, session, "ping", {"t": int(now * 1000)})
                    last_ping = now
                if now - last_heartbeat > HEARTBEAT_TIMEOUT:
                    print("[warn] heartbeat timeout, closing")
                    break
                continue

            if raw.type != WSMsgType.TEXT:
                continue
            msg = json.loads(raw.data)
            msg_type = msg.get("type", "")
            if msg.get("encrypted"):
                try:
                    payload = session.decrypt(msg["payload"], msg_type, msg.get("seq", 0))
                    data = json.loads(payload)
                except Exception as e:
                    print(f"[err] decrypt failed: {e}")
                    continue
            else:
                data = json.loads(msg.get("payload", "{}"))

            last_heartbeat = time.time()
            if msg_type == "ping":
                await send_encrypted(ws, session, "pong", {"t": data.get("t", 0)})
            elif msg_type == "pong":
                pass
            elif msg_type == "playback":
                sync = assemble_chunk(data)
                if sync is not None:
                    await handle_sync_message(sync)
            elif msg_type == "bye":
                print("[info] received bye")
                break
            elif msg_type == "device_info":
                print(f"[device_info] {data}")
                connection_state.update({
                    "peerDeviceId": data.get("deviceId"),
                    "peerDeviceName": data.get("deviceName"),
                    "peerModel": data.get("model"),
                    "peerPlaybackVersion": data.get("playbackVersion"),
                    "peerSupportsClock": data.get("supportsPlaybackClock"),
                    "peerSupportsPitch": data.get("supportsPlaybackPitch"),
                })
                await broadcast_ui_state("device_info")
            else:
                print(f"[recv] {msg_type}: {str(data)[:300]}")

    except Exception as e:
        print(f"[error] {type(e).__name__}: {e}")
        import traceback
        traceback.print_exc()
    finally:
        connection_state.update({"connected": False, "playing": None})
        try:
            await ws.close()
        except Exception:
            pass
        await broadcast_ui_state("disconnected")
        print("[conn] closed")


async def handle_index(request):
    return web.Response(text=PORTAL_HTML, content_type="text/html")


async def handle_state(request):
    return web.json_response({**connection_state, "sas": current_sas, "savedPair": saved_pair_summary()})


async def handle_queue(request):
    return web.json_response({
        "index": connection_state.get("index"),
        "count": len(queue_items_cache),
        "items": queue_items_cache,
    })


async def handle_forget(request):
    try:
        os.remove(PAIR_STORE)
    except FileNotFoundError:
        pass
    await broadcast_ui_state("pair_forgotten")
    return web.json_response({"ok": True})


async def handle_ctl(request):
    action = request.query.get("a", "")
    if not action:
        return web.json_response({"ok": False, "error": "missing a=action"}, status=400)
    ms = int(request.query.get("ms", "0") or 0)
    v = request.query.get("v")
    cmd = command_from_action(action, ms, float(v) if v is not None else None)
    if control_queue is not None:
        await control_queue.put(cmd)
    return web.json_response({"ok": True, "queued": cmd,
                              "connected": connection_state.get("connected", False)})


async def handle_ui_ws(request):
    ws = web.WebSocketResponse()
    await ws.prepare(request)
    ui_clients.add(ws)
    await ws.send_str(json.dumps({
        "event": "snapshot",
        "at": time.time(),
        "state": connection_state,
        "sas": current_sas,
        "savedPair": saved_pair_summary(),
    }))
    try:
        async for msg in ws:
            if msg.type == WSMsgType.TEXT:
                data = json.loads(msg.data)
                if data.get("action") and control_queue is not None:
                    await control_queue.put(command_from_action(
                        data["action"], data.get("ms", 0), data.get("v")))
    except Exception:
        pass
    finally:
        ui_clients.discard(ws)
    return ws


PORTAL_HTML = """<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>ESP32 Device Connect</title>
<style>
:root{--bg:#0b0f14;--card:#121821;--border:#1f2937;--text:#e5e7eb;--muted:#9ca3af;
--accent:#4ade80;--accent-dim:#166534;--danger:#f87171;--warn:#fbbf24}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--text);font-family:'Segoe UI',system-ui,sans-serif;
padding:24px 16px;display:flex;justify-content:center}
.wrap{width:100%;max-width:960px}
header{display:flex;align-items:center;justify-content:space-between;flex-wrap:wrap;gap:12px;margin-bottom:18px}
h1{font-size:20px;margin:0;font-weight:600;display:flex;align-items:center;gap:10px}
.dot{width:10px;height:10px;border-radius:50%;background:var(--muted);box-shadow:0 0 10px transparent;transition:.3s}
.dot.on{background:var(--accent);box-shadow:0 0 10px var(--accent)}
.dot.pair{background:var(--warn);box-shadow:0 0 10px var(--warn);animation:pulse 1.2s infinite}
@keyframes pulse{50%{opacity:.35}}
.grid{display:grid;grid-template-columns:1.2fr 1fr;gap:16px}
@media(max-width:760px){.grid{grid-template-columns:1fr}}
.card{background:var(--card);border:1px solid var(--border);border-radius:14px;padding:16px 18px}
.card h2{font-size:11px;text-transform:uppercase;letter-spacing:.12em;color:var(--muted);
margin:0 0 12px;font-weight:600}
.sas{font-size:44px;font-weight:700;letter-spacing:.18em;color:var(--warn);font-variant-numeric:tabular-nums;line-height:1.1}
.sas.none{color:var(--muted)}
.status{color:var(--muted);font-size:13px;margin-top:4px}
.np{display:flex;gap:16px;align-items:center}
.art{width:88px;height:88px;border-radius:14px;object-fit:cover;background:#1b2431;flex:none;
box-shadow:0 6px 20px rgba(0,0,0,.45);transition:opacity .2s}
.art.empty{opacity:.25}
.title{font-size:19px;font-weight:600;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;min-height:26px}
.sub{color:var(--muted);font-size:12.5px;margin-top:2px}
.badge{display:inline-block;font-size:11px;padding:2px 9px;border-radius:999px;border:1px solid var(--border);
color:var(--muted);margin-left:8px;vertical-align:middle}
.badge.playing{color:var(--accent);border-color:var(--accent-dim);background:rgba(74,222,128,.08)}
.badge.paused{color:var(--warn);border-color:#78350f;background:rgba(251,191,36,.08)}
.progress{height:10px;border-radius:6px;background:#1b2431;margin:16px 0 6px;position:relative;
cursor:pointer;overflow:visible}
.progress:hover .knob{opacity:1}
.fill{height:100%;border-radius:6px;background:var(--accent);width:0%;transition:width .15s linear}
.knob{position:absolute;top:50%;width:16px;height:16px;border-radius:50%;background:var(--accent);
transform:translate(-50%,-50%);left:0%;opacity:0;transition:opacity .15s;box-shadow:0 0 12px rgba(74,222,128,.5)}
.times{display:flex;justify-content:space-between;color:var(--muted);font-size:12px;font-variant-numeric:tabular-nums}
.controls{display:flex;align-items:center;justify-content:center;gap:14px;margin-top:18px}
button{background:transparent;border:1px solid var(--border);color:var(--text);border-radius:12px;
width:48px;height:48px;display:flex;align-items:center;justify-content:center;cursor:pointer;transition:.15s}
button:hover:not(:disabled){border-color:var(--accent);color:var(--accent)}
button:disabled{opacity:.35;cursor:not-allowed}
button.big{width:64px;height:64px;border-radius:50%;background:var(--accent);border-color:var(--accent);color:#06210f}
button.big:hover:not(:disabled){filter:brightness(1.1);color:#06210f}
button.primary{width:auto;padding:0 18px;height:38px;border-radius:10px;font-size:13px}
button.danger:hover{border-color:var(--danger);color:var(--danger)}
button svg{width:22px;height:22px;fill:currentColor}
button.big svg{width:28px;height:28px}
.vol{display:flex;align-items:center;gap:10px;margin-top:16px;color:var(--muted)}
.vol input[type=range]{flex:1;accent-color:var(--accent)}
.kv{display:grid;grid-template-columns:auto 1fr;gap:7px 14px;font-size:12.5px}
.kv .k{color:var(--muted)}
.kv .v{text-align:right;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;
font-family:ui-monospace,'Cascadia Mono',monospace;font-size:12px}
.kv .v.good{color:var(--accent)}
.pill{display:inline-flex;align-items:center;gap:6px;font-size:12px;color:var(--muted);
border:1px solid var(--border);border-radius:999px;padding:4px 12px}
#log{height:210px;overflow-y:auto;font-family:ui-monospace,'Cascadia Mono',monospace;
font-size:11.5px;line-height:1.7;color:var(--muted);margin-top:10px}
#log .t{color:#4b5563;margin-right:8px}
#log .hi{color:var(--accent)}
#log .err{color:var(--danger)}
#log .warn{color:var(--warn)}
.mt{margin-top:16px}
.pairrow{display:flex;align-items:center;justify-content:space-between;gap:10px;font-size:12.5px;color:var(--muted)}
.mono{font-family:ui-monospace,'Cascadia Mono',monospace}
</style></head>
<body><div class="wrap">
<header>
  <h1><span class="dot" id="dot"></span>ESP32 Device Connect <span class="badge" id="modeBadge">mock</span></h1>
  <span class="pill" id="peerPill">no peer</span>
</header>
<div class="grid">
  <div>
    <div class="card">
      <h2>Pairing code</h2>
      <div class="sas none" id="sas">------</div>
      <div class="status" id="status">Waiting for the app to connect…</div>
    </div>
    <div class="card mt">
      <h2>Now playing</h2>
      <div class="np">
        <img id="art" class="art empty" alt="album art">
        <div style="min-width:0">
          <div class="title" id="title">-</div>
          <div class="sub"><span id="trackInfo">-</span><span class="badge" id="playBadge">unknown</span></div>
        </div>
      </div>
      <div class="progress" id="progress"><div class="fill" id="fill"></div><div class="knob" id="knob"></div></div>
      <div class="times"><span id="pos">0:00</span><span id="dur">0:00</span></div>
      <div class="controls">
        <button id="prev" disabled title="Previous" onclick="ctl('prev')">
          <svg viewBox="0 0 24 24"><path d="M6 6h2v12H6zm3.5 6 8.5 6V6z"/></svg></button>
        <button id="playpause" class="big" disabled title="Play/Pause" onclick="toggle()">
          <svg viewBox="0 0 24 24" id="playIcon"><path d="M8 5v14l11-7z"/></svg></button>
        <button id="next" disabled title="Next" onclick="ctl('next')">
          <svg viewBox="0 0 24 24"><path d="M16 6h2v12h-2zM6 18l8.5-6L6 6z"/></svg></button>
        <button id="repeat" disabled title="Repeat" onclick="ctl('repeat')">
          <svg viewBox="0 0 24 24"><path d="M7 7h10v3l4-4-4-4v3H5v6h2V7zm10 10H7v-3l-4 4 4 4v-3h12v-6h-2v4z"/></svg></button>
      </div>
      <div class="vol">
        <svg viewBox="0 0 24 24" width="18" height="18" fill="currentColor"><path d="M3 9v6h4l5 5V4L7 9H3zm13.5 3A4.5 4.5 0 0 0 14 7.97v8.05a4.47 4.47 0 0 0 2.5-4.02zM14 3.23v2.06a7 7 0 0 1 0 13.42v2.06a9 9 0 0 0 0-17.54z"/></svg>
        <input type="range" id="volume" min="0" max="100" value="100" disabled onchange="setVolume(this.value)">
        <span id="volLabel" class="mono">--</span>
      </div>
    </div>
  </div>
  <div>
    <div class="card">
      <h2>Session</h2>
      <div class="kv" id="sessionKv">
        <span class="k">Peer</span><span class="v" id="kvPeer">-</span>
        <span class="k">Session</span><span class="v" id="kvSession">-</span>
        <span class="k">Revision</span><span class="v" id="kvRevision">-</span>
        <span class="k">Queue rev</span><span class="v" id="kvQueue">-</span>
        <span class="k">Track rev</span><span class="v" id="kvTrack">-</span>
        <span class="k">Index / length</span><span class="v" id="kvIndex">-</span>
        <span class="k">Speed</span><span class="v" id="kvSpeed">-</span>
        <span class="k">Pitch</span><span class="v" id="kvPitch">-</span>
        <span class="k">Repeat</span><span class="v" id="kvRepeat">-</span>
        <span class="k">Volume</span><span class="v" id="kvVolume">-</span>
        <span class="k">Playback ver</span><span class="v" id="kvPver">-</span>
        <span class="k">Clock / pitch</span><span class="v" id="kvCaps">-</span>
        <span class="k">Last update</span><span class="v" id="kvUpdated">-</span>
      </div>
    </div>
    <div class="card mt">
      <h2>Saved pairing</h2>
      <div class="pairrow">
        <span class="mono" id="pairText">none</span>
        <button class="danger primary" id="forget" onclick="forget()" disabled>Forget</button>
      </div>
    </div>
    <div class="card mt">
      <h2>Event log</h2>
      <div id="log"></div>
    </div>
  </div>
</div>
</div>
<script>
const $ = id => document.getElementById(id);
let state = {}, connected = false, anchor = null, dragging = false;

function fmt(ms){
  ms = Math.max(0, Math.round(ms||0));
  const s = Math.floor(ms/1000), m = Math.floor(s/60);
  return m + ':' + String(s%60).padStart(2,'0');
}
function logLine(text, cls){
  const box = $('log');
  const t = new Date().toLocaleTimeString([], {hour12:false});
  const div = document.createElement('div');
  div.innerHTML = '<span class="t">' + t + '</span>' +
    (cls ? '<span class="' + cls + '">' + text + '</span>' : text);
  box.prepend(div);
  while (box.childNodes.length > 250) box.removeChild(box.lastChild);
}
function send(obj){
  if (ws.readyState === 1) ws.send(JSON.stringify(obj));
}
function ctl(action, extra){
  send(Object.assign({action}, extra || {}));
  logLine('cmd → ' + action + (extra ? ' ' + JSON.stringify(extra) : ''), 'hi');
}
function toggle(){
  if (state.playing) ctl('pause'); else ctl('play');
}
function setVolume(v){
  $('volLabel').textContent = v + '%';
  ctl('volume', {v: v/100});
}
async function forget(){
  if (!confirm('Delete the saved pair secret? The phone must be paired again.')) return;
  const r = await fetch('/forget', {method:'POST'});
  const d = await r.json();
  logLine('pairing forgotten ' + JSON.stringify(d), 'warn');
}
$('progress').addEventListener('click', e => {
  const d = state.durationMs || 0;
  if (!connected || !d) return;
  const r = e.currentTarget.getBoundingClientRect();
  const ms = Math.round(Math.min(1, Math.max(0, (e.clientX - r.left)/r.width)) * d);
  ctl('seek', {ms});
});

function applyState(st, sas, savedPair, event){
  const prev = state;
  state = st || {};
  connected = !!state.connected;
  $('dot').className = 'dot ' + (connected ? 'on' : (sas ? 'pair' : ''));
  if (sas) { $('sas').textContent = sas; $('sas').className = 'sas'; }
  $('status').textContent = connected
    ? 'Connected to the app · controller attached'
    : (sas ? 'Pairing in progress · compare the code on both devices'
           : 'Waiting for the app to connect…');
  $('peerPill').textContent = state.peerDeviceName
    ? state.peerDeviceName + ' · ' + (state.peerDeviceId || '')
    : 'no peer';
  $('pairText').textContent = savedPair
    ? savedPair.peerDeviceId + ' · saved ' + new Date((savedPair.savedAt||0)*1000).toLocaleString()
    : 'none';
  $('forget').disabled = !savedPair;

  if (prev.title !== state.title || prev.playing !== state.playing || event === 'STATE'){
    logLine((event || 'sync') + ' · ' + (state.title || '?') +
      ' · ' + (state.playing ? 'playing' : 'paused') + ' @ ' + fmt(state.positionMs),
      event === 'error' ? 'err' : '');
  }
  if (prev.playing !== state.playing && state.playing !== null)
    logLine(state.playing ? '▶ playback started' : '⏸ playback paused', 'hi');
  if (prev.title !== state.title && state.title)
    logLine('track: ' + state.title, 'hi');

  anchor = { pos: state.positionMs || 0, at: performance.now(), playing: !!state.playing,
             speed: state.speed || 1 };
  render();
}

function render(){
  $('title').textContent = state.title || '-';
  const art = $('art');
  if (state.thumbnail) {
    if (art.getAttribute('src') !== state.thumbnail) {
      art.onerror = () => art.classList.add('empty');
      art.onload = () => art.classList.remove('empty');
      art.src = state.thumbnail;
    }
  } else {
    art.removeAttribute('src');
    art.classList.add('empty');
  }
  const bits = [];
  if (state.artist) bits.push(state.artist);
  if (state.index != null && state.index >= 0)
    bits.push('#' + (state.index + 1) + '/' + (state.queueLength || '?'));
  if (state.queueTitle) bits.push(state.queueTitle);
  $('trackInfo').textContent = bits.join(' · ') || '-';
  const b = $('playBadge');
  b.textContent = state.playing == null ? 'unknown' : (state.playing ? 'playing' : 'paused');
  b.className = 'badge ' + (state.playing ? 'playing' : 'paused');
  $('playIcon').innerHTML = state.playing
    ? '<path d="M6 5h4v14H6zm8 0h4v14h-4z"/>'
    : '<path d="M8 5v14l11-7z"/>';
  ['prev','playpause','next','repeat'].forEach(id => $(id).disabled = !connected);
  $('volume').disabled = !connected;
  if (state.volume != null && !dragging){
    $('volume').value = Math.round(state.volume * 100);
    $('volLabel').textContent = Math.round(state.volume * 100) + '%';
  }
  $('kvPeer').textContent = state.peerDeviceName ? state.peerDeviceName + ' (' + (state.peerModel||'?') + ')' : '-';
  $('kvSession').textContent = state.sessionId || '-';
  $('kvRevision').textContent = state.revision ?? '-';
  $('kvQueue').textContent = state.queueRevision ?? '-';
  $('kvTrack').textContent = state.trackRevision ?? '-';
  $('kvIndex').textContent = (state.index ?? -1) + ' / ' + (state.queueLength || 0);
  $('kvSpeed').textContent = (state.speed ?? 1) + 'x';
  $('kvPitch').textContent = state.pitch == null ? 'default' : state.pitch;
  $('kvRepeat').textContent = state.repeatMode || '-';
  $('kvVolume').textContent = state.volume == null ? '-' : Math.round(state.volume*100) + '%';
  $('kvPver').textContent = state.peerPlaybackVersion ?? '-';
  $('kvCaps').textContent = state.peerSupportsClock == null ? '-'
    : ((state.peerSupportsClock ? 'clock' : 'no clock') + ' / ' + (state.peerSupportsPitch ? 'pitch' : 'no pitch'));
  $('kvUpdated').textContent = state.lastUpdate
    ? new Date(state.lastUpdate * 1000).toLocaleTimeString() : '-';
}

function tick(){
  if (anchor && state.durationMs){
    let pos = anchor.pos;
    if (anchor.playing) pos += (performance.now() - anchor.at) * anchor.speed;
    pos = Math.min(pos, state.durationMs);
    const pct = state.durationMs > 0 ? 100 * pos / state.durationMs : 0;
    $('fill').style.width = pct + '%';
    $('knob').style.left = pct + '%';
    $('pos').textContent = fmt(pos);
  }
  $('dur').textContent = fmt(state.durationMs);
  requestAnimationFrame(tick);
}

let ws;
function connect(){
  ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/ui');
  ws.onopen = () => logLine('web UI connected', 'hi');
  ws.onclose = () => { logLine('web UI disconnected · reconnecting…', 'err'); setTimeout(connect, 1500); };
  ws.onmessage = e => {
    const d = JSON.parse(e.data);
    if (d.event === 'error') { logMsg(d); return; }
    if (d.state !== undefined) applyState(d.state, d.sas, d.savedPair, d.event);
    if (d.event === 'paired') logLine('★ pairing complete', 'hi');
    if (d.event === 'disconnected') logLine('peer disconnected', 'warn');
    if (d.event === 'pair_forgotten') logLine('pairing data deleted', 'warn');
    if (d.event === 'device_info') logLine('device info received', 'hi');
  };
}
function logMsg(d){ logLine('target error: ' + d.error, 'err'); }
connect();
requestAnimationFrame(tick);
</script>
</body></html>"""


async def main(port):
    global control_queue
    control_queue = asyncio.Queue()

    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        ip = s.getsockname()[0]
    finally:
        s.close()

    print(f"Mock DeviceConnect starting on {ip}:{port}")
    print(f"Device ID: {DEVICE_ID}")
    print(f"Device Name: {DEVICE_NAME}")
    saved = load_pair()
    if saved:
        print(f"Loaded saved pair with {saved.get('peerDeviceId')} from {PAIR_STORE}")

    zc = Zeroconf()
    info = ServiceInfo(
        "_metrolist-connect._tcp.local.",
        f"ESP32-{DEVICE_ID}._metrolist-connect._tcp.local.",
        addresses=[socket.inet_aton(ip)],
        port=port,
        properties={"deviceId": DEVICE_ID, "deviceName": DEVICE_NAME, "deviceType": "android_phone"},
        server=f"ESP32-{DEVICE_ID}.local.",
    )
    try:
        await zc.async_register_service(info, strict=False)
        print("mDNS service registered", flush=True)
    except Exception as e:
        print(f"mDNS registration failed: {e}")

    async def handle_ws_route(request):
        ws = web.WebSocketResponse()
        await ws.prepare(request)
        await handle_connection(ws, request)
        return ws

    app = web.Application()
    app.router.add_get("/", handle_index)
    app.router.add_get("/ui", handle_ui_ws)
    app.router.add_get("/state", handle_state)
    app.router.add_get("/queue", handle_queue)
    app.router.add_get("/ctl", handle_ctl)
    app.router.add_post("/forget", handle_forget)
    app.router.add_route("GET", "/connect", handle_ws_route)

    runner = web.AppRunner(app)
    await runner.setup()
    site = web.TCPSite(runner, "0.0.0.0", port)
    await site.start()
    print(f"Server running on {ip}:{port}. Press Ctrl+C to stop.")

    try:
        await asyncio.Event().wait()
    finally:
        try:
            await zc.async_unregister_service(info, strict=False)
        except Exception:
            pass
        zc.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=8096)
    args = parser.parse_args()
    try:
        asyncio.run(main(args.port))
    except KeyboardInterrupt:
        print("\nShutting down.")
