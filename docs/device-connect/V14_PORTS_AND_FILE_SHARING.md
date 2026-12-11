# v14 ports and AirDrop-style sharing

Branch: `feat/v13-port-nearby-share` in `v14-source` (from upstream `main`
`6c15a8239`).

## 1. Shake to send logs

- `androidApp/.../utils/ShakeDetector.kt` - accelerometer shake detection with
  hysteresis (ported unchanged from v13).
- `androidApp/.../utils/LogCollector.kt` - reads this process' logcat
  (`logcat -d --pid`), writes it to the cache and opens the share sheet through
  the existing `.fileprovider`.
- `androidApp/.../ui/component/ShakeToSendLogs.kt` - root host composable,
  enabled by the new `shakeToSendLogs` setting, active only while resumed.
- `MainActivity` calls `ShakeToSendLogs()`.
- Toggle: Settings -> Devtools -> "Shake to send logs".

## 2. Music file exporter

- `androidApp/.../utils/MusicFileExporter.kt` - copies a downloaded song from
  the audio cache to `Music/Metrolist/` via MediaStore (API 29+) or a direct
  file (pre-Q).
- Hooked into `SongDownloadManager.processNext`: after a download completes,
  when `autoExportDownloads` is enabled, the file is exported. Export failures
  never affect the download result.
- Toggle: Settings -> Storage -> "Export downloads to Music folder".

## 3. Instagram story share

- `androidApp/.../share/StoryPoster.kt` - renders the 1440x2560 gradient (or
  blurred-art) background and the sticker card (cover, title, artist, QR).
  Self-contained: art is fetched by URL, palette and blur are computed locally.
- `androidApp/.../share/QrEncoder.kt` - QR via zxing (`com.google.zxing:core`).
- `androidApp/.../share/StoryShareModels.kt` - background style, typefaces and
  system font choices.
- `androidApp/.../share/InstagramStoryShare.kt` - Instagram "add to story"
  handoff with a chooser fallback, cache pruning.
- `androidApp/.../ui/component/ShareToStoryDialog.kt` - live preview dialog with
  background/font/link options.
- Entry point: song menu -> "Share to story".

## 4. AirDrop-style song sharing (Device Connect)

- Protocol (`shared/.../deviceconnect/DeviceConnectProtocol.kt`): new encrypted
  message type `file` with `FileChunkPayload`
  `{transferId, songId, title, artist, mimeType, index, count, totalBytes, data}`.
- `DeviceConnectManager`:
  - `SharedFile` model and `fileReceiver` callback.
  - Incoming chunk assembly with ordering/size validation (24 KiB chunks,
    64 MiB limit) and hand-off to `fileReceiver` when complete.
  - `sendFile(deviceId, file)` streams a file to a connected, paired peer.
- Android:
  - `MusicFileExporter.saveReceived` writes received files to
    `Music/Metrolist/` and the app shows a toast.
  - `SendToDeviceDialog` lists paired Device Connect peers and sends one or
    many downloaded songs over the encrypted link, with per-song progress.
  - Entry points: song menu -> "Send to device" (single song), and the
    multi-select menu on every screen using `SongSelectionControls` (via the
    `LocalSendToDevice` composition local provided by the Android app).
  - Note: files are currently received into `Music/Metrolist/`, not into the
    app's own downloads database.

## Testing status

- Compiles: yes (see build log).
- Verified on device (Xiaomi M2006C3LII, Android 10):
  - Story share from the player menu: preview renders and the system share
    chooser opens (Instagram not installed on the test phone).
- Not yet verified on device:
  - Shake gesture (needs a physical shake).
  - Auto-export (needs a completed download with the toggle on).
  - File transfer (needs two paired Device Connect apps).

## Known follow-ups

- Instagram "add to story" needs an Instagram app id setting; without it the
  chooser fallback is used.
- Received files go to `Music/Metrolist/`; importing them into the app's
  downloads database would need a download-manager import path.
- Multi-select "Send to device" is wired through `LocalSendToDevice`; any
  new screen using `SongSelectionControls` gets it automatically.
