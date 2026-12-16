# libwebsockets

ESP-IDF packaging of the upstream [libwebsockets](https://libwebsockets.org/) library (v5.0.0),
plus two small shims. It provides the WebSocket client used by the KVS signaling path
when the **ws-off** transport is selected (`CONFIG_USE_ESP_WEBSOCKET_CLIENT=n`) instead of the
default `esp_websocket_client`.

The ws-off path is heavier (it needs a larger `webrtc_run` task stack) but follows the
upstream SDK's signaling implementation more closely. See
[docs/building.md → ws-on vs ws-off](../../docs/building.md#ws-on-vs-ws-off-signaling-transport).

## Build Options

`menuconfig` → *Component config* → *libwebsockets* selects which parts of libwebsockets
are built. The options and their defaults are the same as in the `espressif/libwebsockets`
registry component. An application that only makes outgoing connections can turn off the
server role, HTTP/2 and Secure Streams to save flash.

Other libwebsockets options keep their defaults; set one as a CMake cache variable, for
example `idf.py -DLWS_WITH_CBOR=ON build`. If libwebsockets overrides one of the options
above, because the platform or another option requires it, the configure step prints a
warning naming it.

KVS signaling sets the options it needs: see the ws-off notes in
[docs/building.md](../../docs/building.md#ws-on-vs-ws-off-signaling-transport).

## Contents

- `libwebsockets/`: the upstream library sources, wired into the ESP-IDF build.
- `lws_fd_cloexec.c`: a no-op `lws_plat_apply_FD_CLOEXEC()`. lws v5.0.0 defines it for FreeRTOS
  only with `LWS_WITH_FILE_OPS`, but its socket code calls it, so a build with
  `CONFIG_LWS_WITH_FILE_OPS=n` needs it. It is weak, so lws's own wins when it is built.
- `lws_timegm.c` / `lws_timegm_shim.h`: a portable `timegm()` for parsing server GMT timestamps
  (the platform's `mktime` assumes local time, which mis-parses the server's GMT `Date` header).

## Version

Tracks upstream libwebsockets **5.0.0** (the `version:` in `idf_component.yml` mirrors it).
