# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [1.0.0-rc2] - 2026-12-19

### Added

- `media_stream`: `CONFIG_VIDEO_RATE_CTRL_GENTLE` makes the WebRTC rate control start
  at the full bitrate and step down about 15% per rung, one rung per step. The frame rate
  stays at the camera's until the last three rungs. The default ladder starts at half the
  bitrate, lowers the frame rate first and can drop several rungs at once.
- `media_stream`: the P4 hardware H.264 encoder's start bitrate, bitrate cap, QP range
  (with its own floor above 720p) and key frame interval are Kconfig options
  (`CONFIG_MEDIA_STREAM_HW_H264_*`). The defaults keep the old values. A start bitrate
  above the cap is lowered to it.
- `media_stream`: a video sink can say it has no room (`can_accept` in
  `video_sink_config_t`). When no enabled sink has room, the encoder skips that picture
  before encoding it. The next frame still references the last one sent, so no key frame
  is needed. `kvs_webrtc` uses it for its video queue; before, a full queue dropped an
  encoded frame and asked for a key frame. The UVC H.264 passthrough source cannot skip
  a picture, so there a full queue still drops a frame and asks for a key frame.

### Changed

- `kvs_webrtc` uses only P-256 for the peer connection's DTLS key exchange on chips with an ECC
  peripheral (`CONFIG_KVS_WEBRTC_DTLS_P256_ONLY`). X25519 runs in software there.
- The `libwebsockets` component has the same Kconfig options and defaults as the
  `espressif/libwebsockets` registry component: client, server, HTTP/2, MQTT, HTTP auth,
  Secure Streams, image decoders, async DNS and no-logs, next to extensions, file ops,
  threadpool and custom headers. On ESP targets the defaults change: file operations are
  now on and the threadpool off (previously forced off and on). A ws-off build
  (`CONFIG_USE_ESP_WEBSOCKET_CLIENT=n`) on the ESP32-P4 needs `CONFIG_LWS_WITH_SERVER=n`,
  `CONFIG_LWS_WITH_SECURE_STREAMS=n` and `CONFIG_LWS_WITH_FILE_OPS=n` to fit its app slot;
  `webrtc_classic`'s `sdkconfig.defaults` sets them. Signaling does not use the lws
  threadpool, so it is no longer set.
- `kvs_webrtc` sizes each viewer's sent-RTP history (kept for NACK resends) to 1 s at
  2 Mbit/s for video, set by `CONFIG_KVS_WEBRTC_RTP_HISTORY_MS` and
  `CONFIG_KVS_WEBRTC_RTP_HISTORY_VIDEO_KBPS`. The SDK default of 3 s at 10 Mbit/s per
  track filled to about 3.8 MB of PSRAM per viewer on a 1080p P4 camera. It is now
  about 0.25 MB. Audio keeps the same time at one packet per 20 ms frame. With UVC
  H.264 passthrough the video default is 4 Mbit/s. Raise
  `CONFIG_KVS_WEBRTC_RTP_HISTORY_VIDEO_KBPS` for a camera that sends more.
- The P4 WebRTC examples use lwIP core locking with the tcpip task on CPU0, 128 KB of
  internal RAM kept free, and an esp_hosted SDIO TX queue of 64. With several viewers a
  queue of 20 dropped frames on key frame bursts. On IDF 6.0 and later they also build
  mbedTLS at -O2, which speeds up SRTP and DTLS (measured on IDF v6.1). IDF 5.5 has no
  such option, so mbedTLS stays at -Os there.
- `network_adapter` uses an A-MPDU TX window of 16. It applies to every co-processor
  target, and takes effect only after the co-processor is re-flashed.
- `kvs_webrtc` and `app_webrtc` no longer fail on GCC's `stringop-truncation` warning,
  which an app built at -O2 raises in webrtc-c.
- `webrtc_classic` on the P4 allows 5 sessions with 32 lwIP sockets. Before, it allowed 2
  sessions, so a third viewer was refused. `CONFIG_KVS_MAX_CONCURRENT_STREAMS` accepts up to 10.
- Moved the webrtc-c submodule to the `develop` commit of awslabs#2447 (`57ae814`). It adds:
  - `KvsRtcConfiguration.dtlsKeyExchangeGroups`, the DTLS key exchange groups per peer
    connection (awslabs#2447);
  - `KvsRtcConfiguration.keepTransceiverAddOrder`, off by default (awslabs#2440);
  - the STUN server address of the hostname in use cached (awslabs#2456);
  - the DTLS ClientHello sent when the session starts, not on the first 100 ms timer tick
    (awslabs#2436);
  - the connection listener joined before `freePeerConnection()` frees the receive path
    (awslabs#2458), and a socket the listener still holds freed by the listener
    (awslabs#2452);
  - ICE consent checks on the pair in use, RFC 7675 (awslabs#2432). They are on by default: a
    check about every 5 s, and the connection fails after 30 s without an answer. `kvs_webrtc`
    has no option to turn them off;
  - an ICE server that fails to parse skipped, not fatal (awslabs#2470), and only AF_INET
    requested from getaddrinfo when dual-stack is off (awslabs#2466). The port's
    `Network_esp.c` has the same change;
  - each SCTP packet fit in one DTLS record (awslabs#2430). A data channel message over
    64 KiB (`MAX_OUTBOUND_DATA_CHANNEL_MESSAGE_SIZE_BYTES`, no Kconfig option) is refused with
    `STATUS_SCTP_OUTBOUND_MESSAGE_TOO_LARGE`;
  - NACKs resolved against one read of the rolling buffer range, under its lock
    (awslabs#2460), and RTCP sender reports encrypted under the SRTP session lock
    (awslabs#2459);
  - the jitter buffer's remaining packets freed on free (awslabs#2469);
  - the TWCC status vector chunk decoding fix (awslabs#2449);
  - MESSAGE-INTEGRITY and USERNAME required on STUN connectivity checks (awslabs#2450), and a
    Binding response authentication test with the version at 1.20.1 (awslabs#2454);
  - the ICE config expiry checked again under the state lock (awslabs#2455). The port's
    `Signaling_esp.c` has the same check;
  - input-length validation in SDP offer parsing (awslabs#2445);
  - AWS-LC support (awslabs#2433, #2473), not used by the port.
- Patches 0001, 0002, 0006 and 0010 are rebased onto the new webrtc-c base and apply with no
  fuzz.
- SNTP time sync moved from `esp_webrtc_utils` to the examples' `app_common`, as
  `app_time.h`. `esp_webrtc_time_sntp_time_sync_and_wait()` and `_no_wait()` are now
  `app_time_sync_and_wait()` and `app_time_sync_no_wait()`.
- `esp_webrtc_utils` no longer depends on `webrtc_bridge`, esp_hosted or `mqtt`.
- `media_stream` no longer depends on `esp_webrtc_utils`, so a camera-only build gets no
  networking or console components from it.
- `app_webrtc` no longer depends on `webrtc_bridge`. Single-chip builds such as the S3
  `webrtc_classic` no longer resolve esp_hosted.
- The P4 co-processor time client is now an opt-in call,
  `app_time_sync_from_coprocessor()`, built when the project has `webrtc_bridge`. It
  replaces `esp_webrtc_time_register_bridge_cmd_handlers()` and the `GET_TIME` request
  inside time sync. No example calls it; `streaming_only` shows where to.
- `app_time` drops the code for IDF older than 5.0. The minimum supported IDF is 5.3.
- The `kvsGlobalVideo` and `kvsGlobalAudio` sender stacks (6 KB each) are in PSRAM when the
  chip has it and `CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM` is set, except on ESP32. That
  leaves up to 12 KB more internal RAM free while a viewer streams. The audio sender moves only
  when its source sets the new `psram_stack_ok` in `media_stream_audio_capture_t`. The built-in
  I2S mic sets it. The file source and app sources keep an internal stack, so the saving with
  them is 6 KB. `kvs_utils` adds `THREAD_CREATE_EX_PRI_EXT` for this.
- A failed media start now stops the senders and captures it had started.
- `media_stream`: the file sources stamp `video_frame_t.timestamp` and
  `audio_frame_t.timestamp` in microseconds, the unit `media_stream.h` gives. They used
  100 ns units. `media_stream_get_sample_video_frame()` and
  `media_stream_get_sample_audio_frame()` keep 100 ns units, and their docs now say so.

### Fixed

- `kvs_media`: a viewer that joins a running stream starts on a key frame. Its session
  holds video until the next key frame, and the encoder is asked for one. Before, it got
  P-frames it could not decode until the next key frame in the GOP. Viewers already
  watching are not held back.
- `kvs_media`: the video sender waits up to 60 ms for `statsLock` instead of skipping the
  frame when the lock is busy. A skipped P-frame smeared the video on motion. A frame that
  still cannot get the lock is dropped, and the sender waits for a key frame and asks for
  one. The audio sender keeps the try-lock.
- `kvs_media`: video RTP time comes from each frame's encoder timestamp, not from when the
  sender loop reached the frame. A stall in the loop bunched the timestamps, and viewers
  held and dropped late frames. A gap over 4 frame intervals (at least 150 ms) logs one
  warning, which says whether the encoder or the sender loop stalled.
- `kvs_media` on the IDF linux target: the video sender sleeps 1 ms while it waits for
  `statsLock`, instead of calling `vTaskDelay()`. The sender is a host thread there, and
  `vTaskDelay()` from it broke the FreeRTOS scheduler, and the app aborted on
  ``Assertion `uxTopPriority' failed``.
- `kvs_media`: the video send and the `statsLock` wait are both timed on `esp_timer`. The
  send was timed on the wall clock, and a wait longer than the send made its time wrap. A
  wrapped time was logged as a huge slow send and passed to the rate control.
- `app_webrtc`: a peer whose ID starts with `CONFIG_APP_WEBRTC_LOCAL_PEER_PREFIX` (default
  `local-`) gets no ICE servers, only host candidates. A LAN session no longer waits on DNS for the
  default STUN server, or on the cloud for an ICE server fetch. Host-only is a property of that
  session: the cloud sessions keep their STUN and TURN servers, and TURN fetched later is not added
  to the LAN session.
- `kvs_webrtc`: the shared ICE server list is replaced under a lock. A session created while
  `set_ice_servers()` runs no longer reads a freed array.
- `app_webrtc`: an answer goes to the session of the peer that sent it, not to the first session in
  the list.
- A socket no longer closes when its transmit queue stays full: `ENOMEM` from `sendto()`
  is retried like `ENOBUFS` and then drops the packet only. The `ENOBUFS` check also read
  `errno` instead of the saved error code (patch 0001).
- The video sender logs slow sends once per second instead of once per frame, also with
  `KVS_MEDIA_ENABLE_ADAPTIVE_BITRATE`. With several viewers nearly every frame went over
  50 ms, and the log slowed the sender.
- `patches/apply_patches.sh` re-applies the patches when the webrtc-c base moved. After a
  submodule bump, a plain pull used to keep the old base and build on it.
- `kvs_webrtc` sends the first viewer's SDP answer without waiting for the camera,
  encoder and mic. It starts them on a separate thread while the answer goes out. On
  a P4X-EYE the first session after boot gets its answer in about 65 ms instead of
  about 345 ms. If that session closes before media is up, the camera stays off.
  Player setup takes the same lock as the start, so the two do not run at the same
  time. `CONFIG_KVS_WEBRTC_MEDIA_START_STACK_SIZE` (default 8 KB) sets the thread's
  stack. A bandwidth estimate that arrives during a media start or stop is skipped.
- `slave_flasher`: erase the co-processor's `otadata` before writing a new app or
  partition table. A co-processor that had switched to its second OTA slot kept
  booting the old app. The image `flash_slave()` carries always wins. It
  replaces an app that an OTA of the co-processor installed, even a newer one.

### Known issues

- RTCP sender reports take `pSrtpSessionLock`, which a video frame send holds. With
  awslabs#2459 the report is also encrypted and sent under that lock, so its send retries
  under it too. On a congested link, patch 0001's ENOMEM/ENOBUFS retry can hold the lock for
  up to 2.75 s per packet (10 tries, 50 ms to 500 ms apart), and the ICE, consent and DTLS
  timers wait that long. A cap on the retry is planned for v1.0.0.

## [1.0.0-rc1] - 2026-11-23

### Repository structure

- Removed the `components/esp_hosted` submodule (esp-hosted-mcu 2.x). Every example
  takes esp_hosted 3.x from the component registry. A clone made before this keeps
  the old tree as an untracked directory. Remove it with
  `rm -rf components/esp_hosted .git/modules/components/esp_hosted`.
- Removed the `network_coprocessor` component. It wrapped the slave firmware of the
  in-tree esp_hosted 2.x submodule, and no example uses it since `network_adapter`
  and the split examples take esp_hosted 3.x from the component registry.
- Migrated ESP-IDF port from the `beta-reference-esp-port` branch of
  `awslabs/amazon-kinesis-video-streams-webrtc-sdk-c` into this standalone
  repository. The upstream SDK is now a git submodule with platform patches
  applied via `git am patches/*.patch`.
- Moved the webrtc-c submodule to the `develop` commit of awslabs#2146: release
  **1.20.0** plus these upstream changes:
  - the relay candidate filter (awslabs#2388) and the TURN rejected-peer timeout
    fix (awslabs#2387);
  - the rtpmap payload-type fix for 32-bit platforms (awslabs#2405);
  - mbedTLS: no cipher list on any build (awslabs#2409), the DTLS fingerprint through
    `mbedtls_md()` (awslabs#2392) and the RNG from PSA on mbedTLS 4 (awslabs#2385);
  - srflx candidates from a pre-resolved STUN address (awslabs#2410), one STUN transaction
    ID per srflx candidate (awslabs#2435) and the STUN cache re-arm start time (awslabs#2407);
  - RTX retransmissions with their own TWCC sequence number (awslabs#2418), and
    `transceiverOnFrameDropped()` (awslabs#2438);
  - `PREFER_DYNAMIC_ALLOCS` (awslabs#2146): the signaling payload, URL and JSON buffers and the
    TURN channel-data buffer on the heap. It replaces that part of the local patch 0001.
  - signaling clock skew correction on the WSS connect (awslabs#2422), and CMake 4 builds
    (awslabs#2442);
  - the `pSeenTransceivers` initialisation (awslabs#2415);
  - negotiated data channels with an explicit stream id (awslabs#2399) and
    `iceServersFinal` (awslabs#2400);
  - signaling: `freeSignalingClient()` during a reconnect (awslabs#2401), the lws
    service-loop wake after a send (awslabs#2417), and fetch, disconnect and delete
    refused during a free (awslabs#2425). The ESP signaling port (`Signaling_esp.c`,
    `LwsApiCalls_esp.c`) follows awslabs#2401 and awslabs#2425: it refuses a free from its own
    tasks (the esp_websocket task, the work queue), and waits for queued message
    jobs before it frees the client.
  - For awslabs#2401's check, `GETTID()` now returns a per-thread id (the task handle on
    chip, `pthread_self()` on the host). It was a constant, so every free while a
    signaling thread ran was refused. A refused free now leaves the client and
    everything it uses allocated, instead of freeing them under it.

  1.20.0 includes the SDP-renegotiation flow (awslabs#2214) and opt-in mbedTLS 4
  support (awslabs#2325). The local patch set is listed in `patches/README.md`.

### Added

- `CONFIG_KVS_WEBRTC_VIDEO_QUEUE_DEPTH` sets how many encoded video frames can
  wait for the WebRTC sender (2–16, default 3). Raise it for sources whose sends
  can stall for longer than depth / fps.
- **Headless video player** (`CONFIG_MEDIA_STREAM_PLAYER_HEADLESS`): the receive
  path decodes inbound H.264 without starting a display, and counts the decoded
  frames. It lets the player run under ESP-EMU, which models no display
  (`webrtc_classic/sdkconfig.ci.player_headless`). CI builds it on its own and in
  the emulator chain.
- **P4 core boards and the P4X-C5 Function EV Board:** board overlays for the ESP32-P4
  core boards with a C5 or C6 co-processor, and for the ESP32-P4X-C5 Function EV Board.
- **Host deep sleep with co-processor light sleep:** with `CONFIG_EXAMPLE_ENABLE_POWER_SAVE`,
  the `streaming_only` host deep-sleeps when no viewer is connected. The `signaling_only`
  co-processor stays in light sleep, holds the Wi-Fi link and the signaling session, and
  wakes the host for an offer or for traffic addressed to it.
- **`esp_camera` on the IDF linux target** — the AppRTC example runs on a host
  with sample frames in place of the camera. Builds on IDF 5.5, 6.0, 6.1 and
  master.
- **`linux_test` host example** — the SDK as a KVS master on the IDF linux target
  (Linux and macOS hosts), streaming file-backed H.264 + Opus; `tests/linux_test_e2e`
  checks what an aiortc viewer receives against the sample frames. Builds on IDF
  5.5, 6.0, 6.1 and master.
- **Raw-frame sink bus** — the capture loop is a pump: it publishes each camera
  frame and moves on, and N consumers share the buffer by reference with a
  per-sink queue depth, overflow policy and fps limit. The H.264 encoder is just
  another sink. `VIDEO_RAW_MODE_CONVERTED` hands a consumer a PPA-scaled copy and
  returns the camera buffer immediately. See `include/video_raw_sink.h`.
- **Per-sink rate control** — one congestion controller per transport instead of
  a process-wide singleton, arbitrated as the strict minimum over every enabled,
  still-reporting controller. Transports report either send latency or upload-queue
  occupancy; the encoder side moved to `video_rate_ctrl_priv.h`.
- **`webrtc_person_detect` example** — esp-dl pedestrian detection, an LCD preview
  and WebRTC, all three on one camera, each start/stoppable from the console.
  ESP32-P4 only.
- **`media_stream_caps.h`** — capability macros (esp_video capture, hardware H.264,
  esp_image_effects, PPA) replacing raw `CONFIG_IDF_TARGET_*` tests at the capture
  pipeline's guard sites.
- **End-to-end streaming test** (`test_e2e/`) — drives real hardware against a real KVS
  channel with an aiortc viewer, asserting the full `SIGNALING_CLIENT_STATE` walk in
  order, that video RTP reaches the viewer (and audio, where the board has a codec),
  that the selected ICE candidate pair is peer-to-peer rather than TURN-relayed, and
  that the data channel opens and echoes.
  Complements `test_app/`, which only covers pure functions. Opt-in via `--e2e`; device
  credentials come from a gitignored `test_e2e/sdkconfig.creds`. See its README for the
  measured baseline.

  Split mode (P4 + C6) is covered too, as a single-DUT test: the C6's log is read off
  the P4's console via the `[SLAVE]` prefix and its console is driven through the P4's
  `write_slave` command, so a one-USB-port kit needs no ESP-Prog. It additionally
  asserts the bridge offer handoff and that the adapter never drops a queued message.

  The split pair also runs under ESP-EMU with no hardware (`--emu`): the full KVS path
  from bring-up to a viewer's answer, and the capture path alone through
  `streaming_only`'s `media-selftest` command. `apprtc_viewer.py` checks media without
  AWS against `esp_camera` in a fixed AppRTC room. CI builds the e2e and emulator
  overlay chains and collects the suite; it runs no test that needs hardware or AWS.

- **File capture as a WebRTC source.** The file source publishes to the sink registry,
  paced to the frame interval, and reads one packed file per medium
  (`samples/video.pack`, `audio.pack`; `tools/pack_samples.py`) instead of one file per
  frame. `streaming_only` selects audio and video sources independently.

- **ESP-IDF v6 support** — builds against IDF v6.0/v6.1 (mbedTLS 4 / TF-PSA-Crypto)
  alongside v5.5. The SDK crypto adapts to mbedTLS 4 through PSA, the port
  stays on libsrtp 2.x (`>=2.8.0~1`, which carries the mbedTLS-4/PSA backend from
  esp-protocols#1114). No `USE_LIBSRTP3` is required, and no webrtc-c patch: the
  entropy-less RNG from PSA (awslabs#2385), the fingerprint through `mbedtls_md()`
  (awslabs#2392) and signaling sending no OpenSSL-style cipher list on mbedTLS builds
  (awslabs#2409) are upstream.

- **SDP re-negotiation** — re-offer from the same peer re-uses an active
  session or replaces a terminated one.
- **BLE Wi-Fi provisioning** via the `network_provisioning` component in a
  shared `app_common/app_wifi_prov` module. Supported on ESP32-S3, ESP32-C6,
  and ESP32-P4 (BLE on C6 coprocessor through `esp_hosted`).
- **Split-mode enhancements** — bridge command framework with protobuf
  chunking, ICE server bridge for TURN credential sharing, light-sleep
  integration, snapshot over the bridge with SPIRAM-preferred payloads.
- **`simple_video_server` example** — standalone HTTP MJPEG / snapshot server
  with no WebRTC dependency.
- **Ring buffer peek API** — made public with peek support.
- **Kconfig stack sizes and signaling init retry** with exponential backoff;
  WebSocket stale-event guard and timeout race hardening.
- **ESP Launchpad integration** for `esp_camera` on ESP32-S3 — one-click
  browser flashing via GitHub Pages. `launchpad.toml` is generated with
  `${{ github.repository_owner }}` so it auto-adapts to any fork.
- **Media pipeline** — JPEG snapshot, YUV420 → RGB565 conversion, OV2710
  sensor bring-up path.
- **Camera interface selection** — `media_stream` can bring up MIPI-CSI, DVP,
  SPI or USB-UVC cameras, chosen in menuconfig. BSP boards still go through
  `bsp_camera_start()`.
- **UVC H.264 passthrough** on ESP32-P4 — a UVC camera's own H.264 is sent
  without re-encoding (`CONFIG_MEDIA_STREAM_UVC_PASSTHROUGH_H264`).

### Changed

- **PROFILE logs:** the new `CONFIG_KVS_PROFILE_LOG` option prints the SDK's PROFILE
  lines (session setup timings, the selected candidate pair) at INFO. By default they
  print at DEBUG. The e2e overlays turn it on, because the P2P check reads the
  `Selected pair` line.
- **WebSocket buffer:** `signaling_only`, `webrtc_classic` and `webrtc_person_detect`
  set `CONFIG_WS_BUFFER_SIZE` to 4096. The signed signaling URL with an STS session
  token is about 2.2 KB, and the 2048-byte buffer could not hold the handshake request.
  Existing projects: set `CONFIG_WS_BUFFER_SIZE=4096` in `sdkconfig`, or regenerate it.
  Apps that use `kvs_signaling` with `esp_websocket_client` need the same.
- **Split-mode Wi-Fi buffers on the C6:** `signaling_only` on the C6, and every
  `streaming_only` overlay for a C6 pair, use 10 static RX and 12 static TX Wi-Fi
  buffers (16 and 16 before). The C6 has no PSRAM, and these buffers live in its
  internal RAM. With 16 and 16, a C6 that also runs an MQTT client (the RainMaker
  split cameras) could not forward an offer to the P4 (`ESP_ERR_NO_MEM`). Both sides
  change together, so the co-processor still sees the host's own Wi-Fi config and
  does not re-initialise Wi-Fi. Regenerate a saved `sdkconfig` on both the P4 and the
  C6. If only one side changes, the C6 re-initialises Wi-Fi at every host boot and
  wake.
- **Split-mode host sleep:** `streaming_only` deep-sleeps the host 1 s after the last
  session ends (was 10 s). A session that fails before it connects now starts the
  timer too, so the host no longer stays awake until the next viewer. The boot idle
  timer stays at 20 s. An offer that arrives while no session is live restarts the
  20 s timer, so the host stays up while that viewer negotiates.
- **`app_webrtc` events:** `APP_WEBRTC_EVENT_STREAMING_STARTED` and
  `APP_WEBRTC_EVENT_STREAMING_STOPPED` are raised once per session, as a pair. A
  re-offer on a live session raised `STREAMING_STARTED` again, and a session whose
  offer was rejected before media started raised `STREAMING_STOPPED` alone, so an
  app that counted sessions from these events could miscount. A session that has
  ended does not start again. `APP_WEBRTC_EVENT_RECEIVED_OFFER` is now raised when
  an offer arrives; it was declared but never raised.
- **`signaling_only` bridge commands:** the signaling bridge adapter initialises
  `bridge_cmd` itself. An app no longer has to call `bridge_cmd_init()` before
  `app_webrtc_init()`.
- **Split-mode Wi-Fi init config:** the `streaming_only` board overlays send the
  co-processor's own Wi-Fi init config: Enterprise support off, no cache TX buffers
  on the C6 boards, and 10 static RX buffers on the P4X-C5 boards. The co-processor
  no longer stops and re-initialises Wi-Fi at every host boot and wake. Regenerate
  a saved `sdkconfig` to pick this up. The P4X-C5 core board's C5 has no PSRAM and
  still differs on the TX buffer type, so it re-initialises Wi-Fi as before.
- **LVGL 9:** `media_stream` and the examples require `lvgl ^9`, so an app on LVGL 8
  can no longer resolve `media_stream`. Overlays drop `CONFIG_LV_COLOR_16_SWAP` (the
  BSP sets esp_lvgl_port's `swap_bytes`), rename `CONFIG_LV_DISP_DEF_REFR_PERIOD` to
  `CONFIG_LV_DEF_REFR_PERIOD`, and set `CONFIG_LV_USE_CLIB_MALLOC=y` to avoid LVGL 9's
  static 64 KB internal pool. An overlay that still sets the old refresh key falls back
  to LVGL's default period without a warning. Regenerate a saved `sdkconfig`.
- `app_wifi_prov_init()` accepts a default event loop the app created first.
- **Co-processor flash layout:** `network_adapter` puts its partition table at
  `0xC000` and `ota_0` at `0x20000` on every target, like `signaling_only` and the
  RainMaker split cameras. The P4-EYE and P4X-EYE overlays of `esp_camera`,
  `webrtc_classic` and `webrtc_person_detect` flash it there. This fixes
  `webrtc_classic` on the P4-C5 core board, whose overlay already used `0xC000` and
  `0x20000` and so wrote `network_adapter` to the wrong offsets. The overlays no longer
  set the flasher addresses, because `slave_flasher`'s defaults match every image.
  A co-processor reflashed over UART with the new layout loses the Wi-Fi credentials
  in its NVS once, so the board must be provisioned again. Hosted OTA cannot cross this
  change: the new app reads its partition table at `0xC000`, so on a co-processor with
  the old layout it finds no NVS and aborts at every boot. Reflash the co-processor over
  UART once. The M5Stack Tab5's C6, which only hosted OTA can update, keeps the old
  layout.
- **Co-processor PSRAM:** `network_adapter` enables PSRAM on the chips that support it
  (ESP32, ESP32-S3, ESP32-C5, ESP32-C61), and Wi-Fi and lwIP allocate from it. On the
  P4-C5 core board, BLE provisioning of a standalone example no longer reboots the C5.
  With everything in internal RAM, about 16 KB was left while BLE advertised, and its
  BLE controller asserted on the first large packet from the host. A module without
  PSRAM still boots.
- Session setup prints fewer lines at the default log level. The setup details
  (ICE servers, offer and answer, session count) print with
  `app_webrtc_set_log_level(3)`. The SDK PROFILE timings print at DEBUG under the
  `kvs_profile` tag (`KVS_PROFILE_LOG_TAG`). `app_webrtc_set_log_level(8)` turns
  them on. Log lines no longer show the TURN username.
- **esp_hosted 3.x:** `network_adapter`, `webrtc_classic`, `esp_camera`,
  `webrtc_person_detect` and the WebRTC bridge use the registry component
  `espressif/esp_hosted` 3.x in place of the in-tree 2.x submodule. ESP-IDF 5.5 is the
  minimum.
- **Split mode on esp_hosted 3.x:** `signaling_only` and `streaming_only` use esp_hosted
  3.x and its network split.
- **Co-processor console without the flasher:** `CONFIG_SLAVE_CONSOLE_ENABLE` forwards the
  co-processor log and registers `write_slave` on its own. It replaces
  `CONFIG_SLAVE_FLASHER_POST_FLASH_MONITOR`, and `sdkconfig.rename` maps the old name.
  `write_slave` now needs `CONFIG_SLAVE_CONSOLE_ENABLE=y`. A project that set
  `CONFIG_SLAVE_FLASHER_POST_FLASH_MONITOR=n` loses it. After flashing, the host
  releases the co-processor UART, so without the console there is no line to send on.
- `KVS_SDK_PATH` pointing at a directory that does not exist (or one with no
  `components/kvs_webrtc`) is now a configure-time `FATAL_ERROR` instead of a warning
  that scrolled past while every `kvs_*` component silently resolved elsewhere.
- `slave_flasher`: missing or empty co-processor images fail at build time;
  configure and `menuconfig` work without them.
- **`APP_WEBRTC_EVENT_SENT_ANSWER`** is raised once signaling has sent or
  buffered the answer, not before the send. A failed answer raises
  `APP_WEBRTC_EVENT_SIGNALING_ERROR` with the peer id instead. Apps that act on
  `SENT_ANSWER`, such as the power-save handler stopping its park timer, now see
  it only for an answer that goes out or will be re-sent. See `API_USAGE.md` for
  a buffered answer that never goes out.
- The ws-off (`CONFIG_USE_ESP_WEBSOCKET_CLIENT=n`) signaling path uses the upstream
  libwebsockets callbacks and send path. See `patches/README.md`.
- esp_camera: `join-room` leaves the current room first instead of failing with
  "Already connected"; a separate `disconnect` is no longer needed.
- **Camera Kconfig renamed `CONFIG_EXAMPLE_*` → `CONFIG_MEDIA_STREAM_*`** under
  *Media Stream Configuration → Video Initialization Configuration*. Only the
  prefix changes, e.g. `CONFIG_EXAMPLE_ENABLE_MIPI_CSI_CAM_SENSOR` →
  `CONFIG_MEDIA_STREAM_ENABLE_MIPI_CSI_CAM_SENSOR`. This covers the
  `ENABLE_*_CAM_*`, `SCCB_*`, `MIPI_CSI_*`, `DVP_*`, `SPI_*`, `USB_*` and
  `SELECT_JPEG_*` groups.

  **Migration:** Kconfig ignores unknown keys without a warning, so old names in
  an `sdkconfig` or `sdkconfig.defaults*` overlay just stop applying and the
  camera falls back to defaults.

### Fixed

- ESP32 and ESP32-S3 overlays of `signaling_only`, `simple_video_server`, `esp_camera` and
  `webrtc_classic` turn esp_hosted off with `CONFIG_ESP_HOSTED=n`. They used
  `CONFIG_ESP_HOSTED_ENABLED`, which esp_hosted 3.x does not have, so an example with no
  setting in its base `sdkconfig.defaults`, such as `signaling_only` on the ESP32-S3, built
  with esp_hosted on. On the S3 its SDIO host takes GPIO 19, the USB D- pin, and the
  USB-Serial/JTAG console stops.
- **TURN over TLS (`turns:` servers) never worked on ESP.**
  - The ESP TLS layer (`port/Tls_esp.c`) was a stub. It never started a
    handshake, and it would have sent data in plaintext, so every TLS TURN
    allocation timed out.
  - Normal networks hid this because ICE used UDP or host candidates. Behind a
    UDP-blocking firewall, viewers got the answer but no media.
  - It is now the SDK's mbedTLS code, verifying the server against the ESP-IDF
    certificate bundle, so TURN over TLS needs no CA file on the device.
- **KVS signaling:** an SDP answer sent while the signaling WebSocket was
  reconnecting was lost, and the viewer never connected. This happens when a
  viewer offer wakes a parked host and the link drops before the answer goes out
  (Wi-Fi re-init, AP drop, AWS FIN).
  - A failed answer is now buffered, one per peer, and re-sent on reconnect
    ahead of that peer's candidates. An answer more than 30 s old is dropped,
    since its session has timed out by then.
  - The client counts as disconnected from the moment it leaves CONNECTED, so
    the re-send buffer is used during a WebSocket-error reconnect too, which
    never passes DISCONNECTED.

- **AppRTC:** a WebSocket frame larger than one read (typically an SDP offer or
  answer) arrives as several events; each was parsed on its own and failed, so the
  call never connected. Chunks are now reassembled before the frame is handled,
  for frames up to 128 KB.

- An offer waiting for its answer was evicted by the liveness watchdog after 30 s,
  so a device-created AppRTC room had to be joined within ~40 s. The new
  `kvs_peer_connection_set_answer_timeout()` lets an offer wait longer, with the
  30 s connect deadline running from the answer; esp_camera sets 10 minutes. Other
  offerers keep the 30 s.
- AppRTC: a full outgoing queue (the websocket still connecting) dropped its oldest
  message, which could be the answer. It now drops the oldest ICE candidate and never
  an offer or answer, and holds 32 messages instead of 10. Dropped and purged
  messages also leaked their payload. Messages sent while others still wait now
  queue behind them, so candidates no longer overtake the answer, and a drain that
  loses the websocket stops instead of spinning. An offer or answer whose send fails
  while connected gets one more try.
- AppRTC: events still queued from a replaced websocket (a rejoin, or a connect to
  another room) are dropped instead of tearing down or feeding the new connection,
  and the reconnect timer no longer races a disconnect or connect over the client.
  On an automatic rejoin the server's initiator role now applies instead of the
  previous one.
- AppRTC: when the device created the room and sent the offer, the browser's
  answer was dropped for lack of a matching session, so no media flowed.
- `app_webrtc_terminate()` called from an app task raced the WebRTC task's own
  teardown, and a terminate with a live session never finished.
- `signalingMessageReceived()` read uninitialised locals on its NULL-argument
  error path; the same pattern in the SDK's
  `findTransceiversByRemoteDescription()` is fixed upstream (awslabs#2415).
- Jitter buffer dropping multiple valid packets (increased buffer size and
  queue depth).
- OV2710 black frames (sensor detection, flip-control skip, ioctl access).
- Camera memory fragmentation (switched to USERPTR with pre-allocated SPIRAM
  buffers).
- Spinlock crash on camera deinit (race between DQBUF and close).
- Signaling cache invalidation for corrupted / empty endpoints.
- Duplicate signaling state callbacks and WebSocket reconnection after error.
- Use-after-free crash in `esp_camera` (static config, CLI registration
  before Wi-Fi wait).
- Cleanup loop abort on non-fatal errors — Wi-Fi disconnect no longer
  permanently breaks session cleanup.
- Cached TURN servers not applied to new peer connections.
- `global_media_started` not reset when session count reaches 0 — media
  restart after disconnect cycles.
- `CHECK_SIGNALING_CREDENTIALS_EXPIRATION` guard against NULL credentials
  (crash on reconnect).
- Deferred cached ICE server apply to the work queue — avoids 22 s+ stall on
  offer processing.
- Moved KVS threads to SPIRAM, fixed thread-naming collision with lwIP.
- SCTP init stalling 1 s on every boot. usrsctp handed its lwIP calls to the
  tcpip thread even when already on it, then waited for itself (esp_usrsctp bump).
- `app_webrtc_terminate()` never finished on ESP and gave up after 45 s.
  - usrsctp's two rwlocks were never created: ESP-IDF rejects the attribute
    object they were initialised with. SCTP teardown then waited forever for a
    try-lock that could not succeed (esp_usrsctp bump to 0.9.5.0-247-esp.4).
    The locks also never locked anything until now. A failed init of these
    locks retries on their first use, and a re-init after a terminate starts
    from a clean handle.
  - The peer connection client's free then took the stats lock after freeing it.

  Terminate now completes instead of timing out after 45 s (about 15 s with
  the network up, most of it the signaling disconnect timeout).

### CI and testing

- GitHub Actions builds 13 example and target combinations on ESP-IDF v5.5 in
  `espressif/idf` containers. It also runs the host unit tests and builds the
  Linux-target examples (`linux_test`, `esp_camera`).
- Unit-test infrastructure on the ESP-IDF Linux host target covering base64,
  CRC32, hex encoding, signaling serializer, and state machine.
- Sphinx + Doxygen documentation build job.
- ESP Launchpad deployment workflow (GitHub Pages).

### Documentation

- Migration guide in `README.md` for users moving from the old
  `beta-reference-esp-port` branch.
- `API_USAGE.md` and `docs/custom_signaling.md` covering the simplified API and
  custom signaling protocols via the pluggable interface architecture.
- Wi-Fi provisioning instructions in example READMEs.

### Known deferred

Tracked for follow-up PRs:

- Acoustic Echo Cancellation in the audio send path.

[Unreleased]: https://github.com/espressif/esp-port-for-amazon-kvs-sdk/compare/v1.0.0-rc2...HEAD
[1.0.0-rc2]: https://github.com/espressif/esp-port-for-amazon-kvs-sdk/compare/v1.0.0-rc1...v1.0.0-rc2
[1.0.0-rc1]: https://github.com/espressif/esp-port-for-amazon-kvs-sdk/releases/tag/v1.0.0-rc1
