set(srcs
    "test_app_main.c"
    "test_signaling_serializer.c"
    "test_base64.c"
    "test_hex.c"
    "test_crc32.c"
    "test_state_machine.c"
    "test_aws_signer_v4.c"
    "test_pending_ice.c"
    "test_stale_peer_watchdog.c"
    "test_bridge_ready_query.c"
    "test_hosted_chunked.c"
    "test_message_queue.c"
    "test_apprtc_send_order.c"
    "test_vrate_default.c"
    "test_vrate_gentle.c"
    # The rate controller twice: as built (default ladder), and with the gentle
    # ladder under other names (vrate_gentle.c). FreeRTOS, esp_timer and libc only.
    "../../components/media_stream/src/video_rate_ctrl.c"
    "vrate_gentle.c"
    # esp_webrtc_utils' message queue: FreeRTOS, pthread + libc only, linked standalone.
    "../../components/esp_webrtc_utils/src/message_queue.c"
    # AppRTC's send ordering (direct senders against the queue drain): message_queue
    # and libc only, linked standalone.
    "../../components/signaling/apprtc_signaling/src/apprtc_send_order.c"
    # P4 bridge signaling compiled standalone: the test stubs its app_webrtc /
    # webrtc_bridge / ice_bridge_client deps and drives bridge_message_handler()
    # directly to lock in the "answer READY_QUERY only once offers can be consumed"
    # invariant.
    "../../components/signaling/bridge_signaling/src/bridge_signaling.c"
    # SigV4 signer compiled standalone: the credential component pulls esp_http_client
    # (no linux-host build), but the signer itself only needs kvs_utils + mbedtls.
    "../../components/credential/src/aws_signer_v4.c"
    # Signaling re-send buffer (ICE candidates, SDP answers) compiled standalone:
    # it is dependency-free (libc only), so the host test links it without the
    # KVS signaling client.
    "../../components/signaling/kvs_signaling/port/kvs_pending_ice.c"
    # Liveness watchdog: dependency-free (stdint only), linked standalone for host test.
    "../../components/kvs_webrtc/src/kvs_liveness.c"
    # Chunking/reassembly compiled standalone: the test defines
    # BRIDGE_PEER_DATA_TEST_STUB and supplies peer-data send/register, so the
    # linux build needs no hosted role. message_utils backs the reassembly.
    "../../components/webrtc_bridge/src/hosted_chunked_transport.c"
    "../../components/esp_webrtc_utils/src/message_utils.c")

idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "."
                       PRIV_INCLUDE_DIRS
                           "../../components/credential/src"
                           "../../components/kvs_utils/src"
                           "../../components/signaling/kvs_signaling/port"
                           "../../components/kvs_webrtc/src"
                           "../../components/signaling/bridge_signaling/include"
                           "../../components/signaling/bridge_signaling/src"
                           "../../components/webrtc_bridge/src"
                           "../../components/app_webrtc/include"
                           "../../components/webrtc_bridge/include"
                           "../../components/esp_webrtc_utils/include"
                           "../../components/signaling/apprtc_signaling/src"
                           "../../components/media_stream/include"
                           "../../components/media_stream/src"
                           # esp_work_queue.h transitively includes esp_event.h; we only
                           # need it to parse (esp_work_queue_add_task is stubbed), so pull
                           # the headers, not the component.
                           "$ENV{IDF_PATH}/components/esp_event/include"
                       PRIV_REQUIRES "unity" "kvs_utils" "mbedtls" "signaling_serializer" "esp_timer"
                       WHOLE_ARCHIVE)

# hosted_chunked_transport.c only compiles its real body under the hosted bridge.
# The stub define swaps esp_hosted's peer-data calls for the ones the test provides,
# so the logic is exercised on the linux target without a hosted role.
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    CONFIG_ESP_WEBRTC_BRIDGE_HOSTED=1
    BRIDGE_PEER_DATA_TEST_STUB=1)
