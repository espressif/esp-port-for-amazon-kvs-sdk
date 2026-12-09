/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */


#include "app_webrtc.h"
#include "app_webrtc_internal.h"
#include "webrtc_mem_utils.h"
#include "esp_work_queue.h"

#include "flash_wrapper.h"
#include "logger.h"
#include "filelogger.h"
#include "fileio.h"

#include "media_stream.h"

#include "sdkconfig.h"
#include <pthread.h>
#include "esp_log.h"

static const char *TAG = "app_webrtc";

// Event handling - fixed-size array of callbacks
#define MAX_EVENT_CALLBACKS CONFIG_APP_WEBRTC_MAX_EVENT_CALLBACKS

/* How long app_webrtc_terminate() waits for an in-flight signaling reconnect in
 * sessionCleanupWait() to finish before it starts freeing what that loop uses. */
#define APP_WEBRTC_RECONNECT_DRAIN_TIMEOUT_MS  30000

typedef struct {
    app_webrtc_event_callback_t callback;
    void* user_ctx;
} event_callback_entry_t;

static event_callback_entry_t gEventCallbacks[MAX_EVENT_CALLBACKS] = {0};
static UINT32 gEventCallbackCount = 0;
static MUTEX gEventCallbackLock = INVALID_MUTEX_VALUE;

// Global variables to track app state
app_webrtc_config_t gWebRtcAppConfig = {0};
static PVOID gSignalingClientData = NULL;  // Store the initialized signaling client
static BOOL gapp_webrtc_initialized = FALSE;

// Global storage for early data channel callbacks
static struct {
    bool callbacks_registered;
    app_webrtc_rtc_on_open_t onOpen;
    app_webrtc_rtc_on_message_t onMessage;
    uint64_t custom_data;
} g_early_data_channel_callbacks = {0};

// Task handle for the WebRTC run task
static TaskHandle_t gWebRtcRunTaskHandle = NULL;
/* Set by the run task when its teardown starts: from then on the context it frees
 * must not be touched by app_webrtc_terminate() calls that only wait for it */
static volatile BOOL gRunTaskTearingDown = FALSE;
/* Set by the run task once its teardown is done */
static volatile BOOL gRunTaskDone = FALSE;
/* Set while app_webrtc_terminate() runs the teardown itself (no run task), so a
 * second terminate cannot free the same state again */
static BOOL gTerminateTeardownBusy = FALSE;
/* Makes app_webrtc_terminate()'s check of gRunTaskTearingDown and its write to the
 * context one step against the run task setting gRunTaskTearingDown; also serialises
 * reaping the run task and claiming the teardown in app_webrtc_terminate() */
static pthread_mutex_t gRunTaskLock = PTHREAD_MUTEX_INITIALIZER;

static WEBRTC_STATUS app_webrtc_teardown(void);

// Global KVS WebRTC client handle for interface calls
static void* g_kvs_webrtc_client = NULL;

// Progressive ICE server callback for dynamic updates
static WEBRTC_STATUS app_webrtc_on_ice_servers_updated(uint64_t customData, uint32_t newServerCount);

// Progressive ICE trigger function to eliminate code duplication
static WEBRTC_STATUS app_webrtc_trigger_progressive_ice(const char* context, const char *peer_id, bool useTurn);

// Forward declarations for wrapper functions
static WEBRTC_STATUS signalingMessageReceivedWrapper(uint64_t customData, webrtc_message_t* pWebRtcMessage);
static WEBRTC_STATUS peerConnectionStateChangedWrapper(uint64_t customData, webrtc_peer_state_t state);
static VOID reportSessionEnded(PAppWebRTCSession pAppWebRTCSession);
static VOID sessionPendingBegin(PSampleConfiguration pSampleConfiguration, const char *peer_id);
static BOOL sessionPendingEndLocked(PSampleConfiguration pSampleConfiguration, PAppWebRTCSession pAppWebRTCSession);
static VOID sessionPendingAbort(PSampleConfiguration pSampleConfiguration);

// Core WebRTC app function declarations
STATUS getIceCandidatePairStatsCallback(UINT32, UINT64, UINT64);

STATUS createAppWebRTCContext(bool trickleIce, bool useTurn, uint32_t logLevel, bool signaling_only,
                              papp_webrtc_context_t* ppContext);
STATUS freeAppWebRTCContext(papp_webrtc_context_t*);
STATUS signalingMessageReceived(UINT64, webrtc_message_t*);
STATUS sendSignalingMessage(PAppWebRTCSession, webrtc_message_t*);

VOID onConnectionStateChange(UINT64, webrtc_peer_state_t);
STATUS sessionCleanupWait(PSampleConfiguration, bool);
STATUS createMessageQueue(UINT64, PPendingMessageQueue*);
STATUS freeMessageQueue(PPendingMessageQueue);
STATUS submitPendingIceCandidate(PPendingMessageQueue, PAppWebRTCSession);
STATUS removeExpiredMessageQueues(PStackQueue);
STATUS getPendingMessageQueueForHash(PStackQueue, UINT64, BOOL, PPendingMessageQueue*);

// Helper function to raise WebRTC events
static void raiseEvent(app_webrtc_event_t event_id, UINT32 status_code, PCHAR peer_id, PCHAR message)
{
    BOOL locked = FALSE;
    app_webrtc_event_data_t event_data = {0};
    UINT32 i;

    // Prepare event data
    event_data.event_id = event_id;
    event_data.status_code = status_code;

    if (peer_id != NULL) {
        STRNCPY(event_data.peer_id, peer_id, APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN);
    }

    if (message != NULL) {
        STRNCPY(event_data.message, message, SIZEOF(event_data.message) - 1);
    }

    // Use lock for thread safety when accessing the callback array
    if (IS_VALID_MUTEX_VALUE(gEventCallbackLock)) {
        MUTEX_LOCK(gEventCallbackLock);
        locked = TRUE;
    }

    // Call all registered callbacks
    for (i = 0; i < gEventCallbackCount; i++) {
        if (gEventCallbacks[i].callback != NULL) {
            gEventCallbacks[i].callback(&event_data, gEventCallbacks[i].user_ctx);
        }
    }

    // Release the lock
    if (locked) {
        MUTEX_UNLOCK(gEventCallbackLock);
    }
}

// Function to register event callback
INT32 app_webrtc_register_event_callback(app_webrtc_event_callback_t callback, void *user_ctx)
{
    BOOL locked = FALSE;

    if (callback == NULL) {
        return STATUS_INVALID_OPERATION;
    }

    if (gEventCallbackLock == INVALID_MUTEX_VALUE) {
        gEventCallbackLock = MUTEX_CREATE(TRUE);
        if (!IS_VALID_MUTEX_VALUE(gEventCallbackLock)) {
            return STATUS_INVALID_OPERATION;
        }
    }

    MUTEX_LOCK(gEventCallbackLock);
    locked = TRUE;

    // Check if we have space
    if (gEventCallbackCount >= MAX_EVENT_CALLBACKS) {
        MUTEX_UNLOCK(gEventCallbackLock);
        return STATUS_NOT_ENOUGH_MEMORY;
    }

    // Add callback to array
    gEventCallbacks[gEventCallbackCount].callback = callback;
    gEventCallbacks[gEventCallbackCount].user_ctx = user_ctx;
    gEventCallbackCount++;

    MUTEX_UNLOCK(gEventCallbackLock);
    locked = FALSE;

    if (locked) { // Is never TRUE currently
        MUTEX_UNLOCK(gEventCallbackLock);
    }
    return STATUS_SUCCESS;
}

PSampleConfiguration gSampleConfiguration = NULL;

VOID sigintHandler(INT32 sigNum)
{
    UNUSED_PARAM(sigNum);
    if (gSampleConfiguration != NULL) {
        ATOMIC_STORE_BOOL(&gSampleConfiguration->interrupted, TRUE);
        CVAR_BROADCAST(gSampleConfiguration->cvar);
    }
}

/**
 * @brief Handle signaling state changes directly from the interface
 */
static WEBRTC_STATUS signalingClientStateChangedWrapper(uint64_t customData, webrtc_signaling_state_t state)
{
    UNUSED_PARAM(customData);
    PCHAR pStateStr;

    // Map webrtc signaling state to string representation
    static CHAR stateStrNew[] = "NEW";
    static CHAR stateStrConnecting[] = "CONNECTING";
    static CHAR stateStrConnected[] = "CONNECTED";
    static CHAR stateStrDisconnected[] = "DISCONNECTED";
    static CHAR stateStrFailed[] = "FAILED";
    static CHAR stateStrUnknown[] = "UNKNOWN";

    switch (state) {
        case WEBRTC_SIGNALING_STATE_NEW:
            pStateStr = stateStrNew;
            break;
        case WEBRTC_SIGNALING_STATE_CONNECTING:
            raiseEvent(APP_WEBRTC_EVENT_SIGNALING_CONNECTING, 0, NULL, "Signaling client connecting");
            pStateStr = stateStrConnecting;
            break;
        case WEBRTC_SIGNALING_STATE_CONNECTED:
            raiseEvent(APP_WEBRTC_EVENT_SIGNALING_CONNECTED, 0, NULL, "Signaling client connected");
            pStateStr = stateStrConnected;

            // Reset retry logic on successful connection
            if (gSampleConfiguration != NULL) {
                ATOMIC_STORE_BOOL(&gSampleConfiguration->recreate_signaling_client, FALSE);
                ESP_LOGD(TAG, "Signaling client connected successfully, retry logic reset");
            }
            break;
        case WEBRTC_SIGNALING_STATE_DISCONNECTED:
            raiseEvent(APP_WEBRTC_EVENT_SIGNALING_DISCONNECTED, 0, NULL, "Signaling client disconnected");
            pStateStr = stateStrDisconnected;
            break;
        case WEBRTC_SIGNALING_STATE_FAILED:
            raiseEvent(APP_WEBRTC_EVENT_SIGNALING_DISCONNECTED, 0, NULL, "Signaling client failed");
            pStateStr = stateStrFailed;
            break;
        default:
            pStateStr = stateStrUnknown;
            break;
    }

    ESP_LOGD(TAG, "Signaling state changed: state=%d ('%s')", state, pStateStr);

    // webrtc_mem_utils_print_stats(TAG);
    return WEBRTC_STATUS_SUCCESS;
}

STATUS signalingClientError(UINT64 customData, STATUS status, PCHAR msg, UINT32 msgLen)
{
    PSampleConfiguration pSampleConfiguration = (PSampleConfiguration) HANDLE_TO_POINTER(customData);

    DLOGW("Signaling client generated an error 0x%08x - '%.*s'", status, msgLen, msg);
    CHAR errorMsg[256];
    SNPRINTF(errorMsg, SIZEOF(errorMsg), "Signaling error: 0x%08" PRIx32 " - %.*s", status, (int) msgLen, msg);
    raiseEvent(APP_WEBRTC_EVENT_SIGNALING_ERROR, status, NULL, errorMsg);

    // Check for signaling errors that should trigger client recreation/reconnection
    if (status == WEBRTC_STATUS_SIGNALING_ICE_REFRESH_FAILED ||
        status == WEBRTC_STATUS_SIGNALING_RECONNECT_FAILED ||
        status == WEBRTC_STATUS_SIGNALING_CONNECTION_LOST ||
        status == WEBRTC_STATUS_SIGNALING_AUTH_FAILED) {
        DLOGI("DEBUG: Signaling error (category: %s) requires reconnection, setting recreateSignalingClient=TRUE",
              WEBRTC_STATUS_IS_SIGNALING_ERROR(status) ? "SIGNALING" : "OTHER");
        ATOMIC_STORE_BOOL(&pSampleConfiguration->recreate_signaling_client, TRUE);
        CVAR_BROADCAST(pSampleConfiguration->cvar);
    } else if (WEBRTC_STATUS_IS_SIGNALING_ERROR(status)) {
        DLOGI("DEBUG: Signaling error (code: %d) does not require reconnection, handled locally", status);
    } else {
        DLOGI("DEBUG: Non-signaling error (code: %d) handled locally", status);
    }

    return STATUS_SUCCESS;
}

/**
 * @brief Wrapper for signaling error callback with WEBRTC_STATUS return type
 *
 * NOTE: For error callbacks, we preserve the original KVS status codes
 * rather than converting them, as specific error codes like
 * STATUS_SIGNALING_RECONNECT_FAILED are needed for reconnection logic.
 */
static WEBRTC_STATUS signalingClientErrorWrapper(uint64_t customData, WEBRTC_STATUS status, char* msg, uint32_t msgLen)
{
    // Preserve the original status code - don't convert it to generic WEBRTC_STATUS
    // The status parameter is actually a KVS STATUS value passed as WEBRTC_STATUS
    STATUS kvsStatus = (STATUS)status;

    STATUS result = signalingClientError((UINT64)customData, kvsStatus, (PCHAR)msg, (UINT32)msgLen);
    return (result == STATUS_SUCCESS) ? WEBRTC_STATUS_SUCCESS : WEBRTC_STATUS_INTERNAL_ERROR;
}

/**
 * @brief Wrapper for peer connection state change callbacks
 * This handles states from the peer connection interface, including media startup signals
 */
/* A session's streaming events, in the only order they may be raised. The state
 * moves forward only: STARTED from NONE, ENDED from anything. A session that ended
 * cannot start again, so a late MEDIA_STARTING (a re-offer, or an answer that
 * arrives after the session was torn down) raises nothing. */
#define STREAMING_STATE_NONE    0
#define STREAMING_STATE_STARTED 1
#define STREAMING_STATE_ENDED   2

static WEBRTC_STATUS peerConnectionStateChangedWrapper(uint64_t customData, webrtc_peer_state_t state)
{
    // Try to determine if this is a specific session or global config
    // Bridge mode passes global config, real WebRTC passes specific session
    PAppWebRTCSession pAppWebRTCSession = NULL;
    PSampleConfiguration pSampleConfiguration = NULL;

    // Simple heuristic: check if the pointer looks like a session structure
    // by checking if it has valid peerId field (sessions have peerId, global config doesn't)
    PAppWebRTCSession test_session = (PAppWebRTCSession) HANDLE_TO_POINTER(customData);
    if (test_session != NULL && test_session->peerId[0] != '\0' &&
        STRLEN(test_session->peerId) > 0 && STRLEN(test_session->peerId) < 256) {
        // Looks like a specific session
        pAppWebRTCSession = test_session;
        pSampleConfiguration = pAppWebRTCSession->pSampleConfiguration;
    } else {
        // Looks like global config (bridge mode)
        pSampleConfiguration = (PSampleConfiguration) HANDLE_TO_POINTER(customData);
    }

    if (pSampleConfiguration == NULL) {
        ESP_LOGE(TAG, "peerConnectionStateChangedWrapper: Unable to determine configuration!");
        return WEBRTC_STATUS_NULL_ARG;
    }

    switch (state) {
        case WEBRTC_PEER_STATE_NEW:
        case WEBRTC_PEER_STATE_CONNECTING:
            break;
        case WEBRTC_PEER_STATE_CONNECTED:
            if (pAppWebRTCSession != NULL) {
                ATOMIC_STORE_BOOL(&pAppWebRTCSession->connectedAnnounced, TRUE);
                raiseEvent(APP_WEBRTC_EVENT_PEER_CONNECTED, 0, pAppWebRTCSession->peerId, "Peer connected");
            } else {
                ESP_LOGI(TAG, "Peer connection state (bridge): %d", state);
                raiseEvent(APP_WEBRTC_EVENT_PEER_CONNECTED, 0, NULL, "Peer connected");
            }
            break;

        case WEBRTC_PEER_STATE_DISCONNECTED:
        case WEBRTC_PEER_STATE_FAILED:
            if (pAppWebRTCSession != NULL) {
                // FIXED: Mark only the specific session that failed, not the first one found!
                ESP_LOGI(TAG, "Peer %s failed/disconnected - marking for cleanup", pAppWebRTCSession->peerId);
                // Report before publishing terminateFlag: once the flag is visible the
                // cleanup loop may free the session under this callback.
                reportSessionEnded(pAppWebRTCSession);
                if (!ATOMIC_EXCHANGE_BOOL(&pAppWebRTCSession->terminateFlag, TRUE)) {
                    CVAR_BROADCAST(pSampleConfiguration->cvar);
                    ESP_LOGI(TAG, "Marked specific peer for termination (not affecting other peers)");
                }
            } else {
                // Bridge mode - use old logic as fallback
                ESP_LOGI(TAG, "Bridge mode connection failed/disconnected");
                // The peer ID is copied out so the events can be raised after the
                // unlock: the list lock is not recursive and a handler may take it
                // again, and the session may be freed once terminateFlag is visible.
                char bridgePeerId[SIZEOF(((PAppWebRTCSession) NULL)->peerId)];
                BOOL bridgeSessionMarked = FALSE;
                MUTEX_LOCK(pSampleConfiguration->streamingSessionListReadLock);
                for (UINT32 i = 0; i < pSampleConfiguration->streamingSessionCount; ++i) {
                    PAppWebRTCSession s = pSampleConfiguration->webrtcSessionList[i];
                    if (s != NULL && s->pPeerConnection == NULL && s->interface_session_handle != NULL) {
                        STRNCPY(bridgePeerId, s->peerId, SIZEOF(bridgePeerId));
                        bridgePeerId[SIZEOF(bridgePeerId) - 1] = '\0';
                        ATOMIC_STORE_BOOL(&s->terminateFlag, TRUE);
                        bridgeSessionMarked = TRUE;
                        break;
                    }
                }
                MUTEX_UNLOCK(pSampleConfiguration->streamingSessionListReadLock);
                if (bridgeSessionMarked) {
                    raiseEvent(APP_WEBRTC_EVENT_PEER_DISCONNECTED, 0, bridgePeerId, "Peer disconnected");
                    raiseEvent(APP_WEBRTC_EVENT_STREAMING_STOPPED, 0, bridgePeerId, "Media streaming stopped");
                    CVAR_BROADCAST(pSampleConfiguration->cvar);
                    ESP_LOGI(TAG, "Bridge mode: marked session %s for termination", bridgePeerId);
                }
            }
            break;

        case WEBRTC_PEER_STATE_MEDIA_STARTING:
            if (pAppWebRTCSession != NULL) {
                // Once per session: a re-offer on a live session (renegotiation, or a
                // trigger-offer to a connected peer) reaches MEDIA_STARTING again, and a
                // second STREAMING_STARTED would never be paired with a STREAMING_STOPPED.
                SIZE_T expected = STREAMING_STATE_NONE;
                if (ATOMIC_COMPARE_EXCHANGE(&pAppWebRTCSession->streamingState, &expected,
                                            STREAMING_STATE_STARTED)) {
                    raiseEvent(APP_WEBRTC_EVENT_STREAMING_STARTED, 0, pAppWebRTCSession->peerId, "Media streaming started");
                }
            } else {
                ESP_LOGI(TAG, "Media starting (bridge mode)");
                raiseEvent(APP_WEBRTC_EVENT_STREAMING_STARTED, 0, NULL, "Media streaming started");
            }
            break;

        default:
            if (pAppWebRTCSession != NULL) {
                ESP_LOGW(TAG, "Unknown peer connection state: %d for peer %s", state, pAppWebRTCSession->peerId);
            } else {
                ESP_LOGW(TAG, "Unknown peer connection state: %d (bridge mode)", state);
            }
            break;
    }

    return WEBRTC_STATUS_SUCCESS;
}

// Outbound peer-connection message callback: forward to bridge or signaling
static WEBRTC_STATUS peerOutboundMessageWrapper(uint64_t customData, webrtc_message_t* pWebRtcMessage)
{
    STATUS retStatus = STATUS_SUCCESS;

    if (pWebRtcMessage == NULL) {
        return WEBRTC_STATUS_NULL_ARG;
    }

    ESP_LOGD(TAG, "peerOutboundMessageWrapper: type=%d len=%u peer=%s",
             (int) pWebRtcMessage->message_type,
             (unsigned) pWebRtcMessage->payload_len,
             pWebRtcMessage->peer_client_id);

    BOOL isAnswer = (pWebRtcMessage->message_type == WEBRTC_MESSAGE_TYPE_ANSWER);

    // DEBUG: Log SDP answer content for comparison with legacy
    if (isAnswer) {
        ESP_LOGD(TAG, "INTERFACE_SDP_ANSWER: len=%" PRIu32 ", corr_id=%s",
                 pWebRtcMessage->payload_len, pWebRtcMessage->correlation_id);
        ESP_LOGD(TAG, "INTERFACE_SDP_ANSWER_CONTENT: %.500s", pWebRtcMessage->payload);
    }

    // Otherwise, send directly via signaling interface (if available)
    WEBRTC_STATUS sendStatus = WEBRTC_STATUS_INVALID_OPERATION;
    if (gWebRtcAppConfig.signaling_client_if != NULL && gSignalingClientData != NULL &&
        gWebRtcAppConfig.signaling_client_if->send_message != NULL) {
        ESP_LOGD(TAG, "peerOutboundMessageWrapper: forwarding to signaling (type=%d, len=%u)",
                 (int) pWebRtcMessage->message_type, (unsigned) pWebRtcMessage->payload_len);
        retStatus = gWebRtcAppConfig.signaling_client_if->send_message(gSignalingClientData, pWebRtcMessage);
        sendStatus = STATUS_FAILED(retStatus) ? WEBRTC_STATUS_INTERNAL_ERROR : WEBRTC_STATUS_SUCCESS;
    }

    // Report the answer only once the signaling client has taken it. Success
    // includes an answer buffered because the link was down: the client re-sends
    // it on reconnect (KVS: kvs_signaling's re-send buffer). Raised before the
    // send, SENT_ANSWER said "Sent answer to peer" for an answer that was lost.
    if (isAnswer) {
        if (WEBRTC_STATUS_SUCCEEDED(sendStatus)) {
            raiseEvent(APP_WEBRTC_EVENT_SENT_ANSWER, 0, pWebRtcMessage->peer_client_id, "Sent answer to peer");
        } else {
            // The signaling client's own status when it was called, else why not
            UINT32 errorCode = STATUS_FAILED(retStatus) ? (UINT32) retStatus : (UINT32) sendStatus;
            ESP_LOGE(TAG, "Failed to send answer to peer %s: 0x%08" PRIx32,
                     pWebRtcMessage->peer_client_id, errorCode);
            raiseEvent(APP_WEBRTC_EVENT_SIGNALING_ERROR, errorCode, pWebRtcMessage->peer_client_id,
                       "Failed to send answer to peer");
        }
    }

    return sendStatus;
}

/**
 * @brief Query ICE server by index through signaling abstraction
 */
WEBRTC_STATUS app_webrtc_get_server_by_idx(int index, bool useTurn, uint8_t **data, int *len, bool *have_more)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(data != NULL && len != NULL && have_more != NULL, STATUS_NULL_ARG);
    CHK(gSignalingClientData != NULL && gWebRtcAppConfig.signaling_client_if != NULL, STATUS_INVALID_OPERATION);
    CHK(gWebRtcAppConfig.signaling_client_if->get_ice_server_by_idx != NULL, STATUS_INVALID_OPERATION);

    // Delegate to the signaling interface implementation
    CHK_STATUS(gWebRtcAppConfig.signaling_client_if->get_ice_server_by_idx(
        gSignalingClientData,
        index,
        useTurn,
        data,
        len,
        have_more
    ));

    DLOGI("ICE server %d (useTurn: %s, have_more: %s)", index, useTurn ? "true" : "false", *have_more ? "true" : "false");

CleanUp:
    if (STATUS_FAILED(retStatus)) {
        ESP_LOGE(TAG, "Failed to query ICE server by index: 0x%08" PRIx32, (UINT32) retStatus);
    }

    LEAVES();
    return retStatus;
}

/**
 * @brief Check if ICE configuration refresh is needed through signaling abstraction
 */
WEBRTC_STATUS app_webrtc_is_ice_refresh_needed(bool *refreshNeeded)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(refreshNeeded != NULL, STATUS_NULL_ARG);
    CHK(gSignalingClientData != NULL && gWebRtcAppConfig.signaling_client_if != NULL, STATUS_INVALID_OPERATION);
    CHK(gWebRtcAppConfig.signaling_client_if->is_ice_refresh_needed != NULL, STATUS_INVALID_OPERATION);

    ESP_LOGI(TAG, "app_webrtc_is_ice_refresh_needed: checking ICE refresh status");

    // Delegate to the signaling interface implementation
    CHK_STATUS(gWebRtcAppConfig.signaling_client_if->is_ice_refresh_needed(
        gSignalingClientData,
        refreshNeeded
    ));

    ESP_LOGI(TAG, "ICE refresh check completed: refreshNeeded=%s", *refreshNeeded ? "true" : "false");

CleanUp:
    if (STATUS_FAILED(retStatus)) {
        ESP_LOGE(TAG, "Failed to check ICE refresh status: 0x%08" PRIx32, (UINT32) retStatus);
        if (refreshNeeded != NULL) {
            *refreshNeeded = true;  // Default to refresh needed on error
        }
    }

    LEAVES();
    return retStatus;
}

WEBRTC_STATUS app_webrtc_refresh_ice_configuration(void)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(gSignalingClientData != NULL && gWebRtcAppConfig.signaling_client_if != NULL, STATUS_INVALID_OPERATION);
    CHK(gWebRtcAppConfig.signaling_client_if->refresh_ice_configuration != NULL, STATUS_INVALID_OPERATION);

    ESP_LOGI(TAG, "app_webrtc_refresh_ice_configuration: triggering background ICE refresh");

    // Delegate to the signaling interface implementation
    CHK_STATUS(gWebRtcAppConfig.signaling_client_if->refresh_ice_configuration(
        gSignalingClientData
    ));

    ESP_LOGI(TAG, "ICE refresh triggered successfully");

CleanUp:
    if (STATUS_FAILED(retStatus)) {
        ESP_LOGE(TAG, "Failed to trigger ICE refresh: 0x%08" PRIx32, (UINT32) retStatus);
    }

    LEAVES();
    return retStatus;
}

STATUS sendSignalingMessage(PAppWebRTCSession pAppWebRTCSession, webrtc_message_t* pMessage)
{
    STATUS retStatus = STATUS_SUCCESS;

    CHK(pAppWebRTCSession != NULL && pAppWebRTCSession->pSampleConfiguration != NULL && pMessage != NULL, STATUS_NULL_ARG);

    if (gWebRtcAppConfig.signaling_client_if != NULL && gSignalingClientData != NULL) {
        // Message is already in generic format - pass directly to signaling interface
        CHK_STATUS(gWebRtcAppConfig.signaling_client_if->send_message(gSignalingClientData, pMessage));

        if (pMessage->message_type == WEBRTC_MESSAGE_TYPE_ANSWER) {
            DLOGD("Sent answer to peer %s", pMessage->peer_client_id);
        }
    } else {
        DLOGE("No signaling client interface available");
        CHK(FALSE, STATUS_INVALID_OPERATION);
    }

CleanUp:
    CHK_LOG_ERR(retStatus);
    return retStatus;
}

STATUS freeAppWebRTCSession(PAppWebRTCSession* ppAppWebRTCSession)
{
    STATUS retStatus = STATUS_SUCCESS;
    PAppWebRTCSession pAppWebRTCSession = NULL;
    PSampleConfiguration pSampleConfiguration;

    CHK(ppAppWebRTCSession != NULL, STATUS_NULL_ARG);
    pAppWebRTCSession = *ppAppWebRTCSession;
    CHK(pAppWebRTCSession != NULL && pAppWebRTCSession->pSampleConfiguration != NULL, retStatus);
    pSampleConfiguration = pAppWebRTCSession->pSampleConfiguration;

    DLOGD("Freeing WebRTC session with peer id: %s ", pAppWebRTCSession->peerId);

    ATOMIC_STORE_BOOL(&pAppWebRTCSession->terminateFlag, TRUE);

    if (pAppWebRTCSession->shutdownCallback != NULL) {
        pAppWebRTCSession->shutdownCallback(pAppWebRTCSession->shutdownCallbackCustomData, pAppWebRTCSession);
    }

    // =================================================================
    // UNIFIED SESSION CLEANUP: Interface Only
    // =================================================================

    if (pAppWebRTCSession->interface_session_handle != NULL) {
        // Interface path: Call interface destroy_session (handles stats collection internally)
        ESP_LOGI(TAG, "Cleaning up interface session for peer: %s", pAppWebRTCSession->peerId);

        webrtc_peer_connection_if_t* pc_interface = gWebRtcAppConfig.peer_connection_if;
        if (pc_interface != NULL && pc_interface->destroy_session != NULL) {
            WEBRTC_STATUS destroy_status = pc_interface->destroy_session(pAppWebRTCSession->interface_session_handle);
            if (destroy_status != WEBRTC_STATUS_SUCCESS) {
                ESP_LOGW(TAG, "Failed to destroy interface session for peer %s: 0x%08x",
                         pAppWebRTCSession->peerId, destroy_status);
            } else {
                ESP_LOGI(TAG, "Successfully destroyed interface session for peer: %s", pAppWebRTCSession->peerId);
            }
        } else {
            ESP_LOGW(TAG, "No interface destroy_session function available for peer: %s", pAppWebRTCSession->peerId);
        }

        pAppWebRTCSession->interface_session_handle = NULL;
        // Mark for monitor loop to remove and decrement count
        ATOMIC_STORE_BOOL(&pAppWebRTCSession->terminateFlag, TRUE);
        CVAR_BROADCAST(pSampleConfiguration->cvar);
    } else {
        ESP_LOGW(TAG, "Session has no interface_session_handle for peer: %s", pAppWebRTCSession->peerId);
    }

    // Every session ends here, whichever way it ended: a peer failure reported it
    // already, close_session()/close_all_sessions() and teardown report it now.
    reportSessionEnded(pAppWebRTCSession);

    // Drop this departed peer's buffered ICE candidates so the re-trickle buffer
    // frees the slots now instead of at the retry cap (optional; NULL if unused).
    if (gWebRtcAppConfig.signaling_client_if != NULL && gSignalingClientData != NULL &&
        gWebRtcAppConfig.signaling_client_if->purge_peer_candidates != NULL) {
        gWebRtcAppConfig.signaling_client_if->purge_peer_candidates(gSignalingClientData, pAppWebRTCSession->peerId);
    }

    SAFE_MEMFREE(pAppWebRTCSession);

CleanUp:

    CHK_LOG_ERR(retStatus);

    return retStatus;
}

// Configuration function without AWS credential options
/**
 * @brief Create a clean WebRTC application context
 *
 * This replaces createSampleConfiguration with a minimal, KVS-independent implementation.
 * Only essential fields needed by the app_webrtc layer are initialized.
 */
STATUS createAppWebRTCContext(bool trickleIce, bool useTurn, uint32_t logLevel, bool signaling_only,
                              papp_webrtc_context_t* ppContext)
{
    STATUS retStatus = STATUS_SUCCESS;
    papp_webrtc_context_t pContext = NULL;

    CHK(ppContext != NULL, STATUS_NULL_ARG);

    /* Allocate the context structure */
    CHK(NULL != (pContext = (papp_webrtc_context_t) MEMCALLOC(1, SIZEOF(app_webrtc_context_t))), STATUS_NOT_ENOUGH_MEMORY);

    /* === Core Configuration === */
    SET_LOGGER_LOG_LEVEL(logLevel);
    pContext->logLevel = logLevel;
    pContext->signaling_only = signaling_only;
    pContext->trickleIce = trickleIce;
    pContext->useTurn = useTurn;

    /* === Initialize Synchronization === */
    pContext->sampleConfigurationObjLock = MUTEX_CREATE(TRUE);
    pContext->cvar = CVAR_CREATE();
    pContext->streamingSessionListReadLock = MUTEX_CREATE(FALSE);
    pContext->signalingSendMessageLock = MUTEX_CREATE(FALSE);
    pContext->playerLock = MUTEX_CREATE(FALSE);

    /* === Initialize Control Flags === */
    ATOMIC_STORE_BOOL(&pContext->interrupted, FALSE);
    ATOMIC_STORE_BOOL(&pContext->mediaThreadStarted, FALSE);
    ATOMIC_STORE_BOOL(&pContext->appTerminateFlag, FALSE);
    ATOMIC_STORE_BOOL(&pContext->connected, FALSE);

    /* === Media Configuration === */
    pContext->mediaType = APP_WEBRTC_MEDIA_AUDIO_VIDEO;
    pContext->audioCodec = APP_WEBRTC_CODEC_OPUS;  /* Default audio codec */
    pContext->videoCodec = APP_WEBRTC_CODEC_H264;  /* Default video codec */
    pContext->receive_media = TRUE;

    /* === Threading === */
    pContext->audioSenderTid = INVALID_TID_VALUE;
    pContext->videoSenderTid = INVALID_TID_VALUE;
    pContext->mediaSenderTid = INVALID_TID_VALUE;

    /* === Session Management === */
    pContext->streamingSessionCount = 0;
    pContext->activePlayerSessionCount = 0;

    /* === Initialize Signaling Data Structures === */
    CHK_STATUS(stackQueueCreate(&pContext->pPendingSignalingMessageForRemoteClient));
    CHK_STATUS(hashTableCreateWithParams(SAMPLE_HASH_TABLE_BUCKET_COUNT, SAMPLE_HASH_TABLE_BUCKET_LENGTH,
                                         &pContext->pRtcPeerConnectionForRemoteClient));

    /* === Frame Handling === */
    pContext->frameIndex = 0;

    /* === Bridge Mode === */
    /* Bridge mode: Interface exists but create_session is NULL (bridge-only mode) */
    pContext->bridge_mode = (gWebRtcAppConfig.peer_connection_if != NULL &&
                            gWebRtcAppConfig.peer_connection_if->create_session == NULL);

    /* === Signaling Management === */
    ATOMIC_STORE_BOOL(&pContext->recreate_signaling_client, FALSE);
    pContext->channel_role_type = WEBRTC_CHANNEL_ROLE_TYPE_MASTER;

CleanUp:

    CHK_LOG_ERR(retStatus);

    if (STATUS_FAILED(retStatus)) {
        freeAppWebRTCContext(&pContext);
    }

    if (ppContext != NULL) {
        *ppContext = pContext;
    }

    return retStatus;
}

// Note: getIceCandidatePairStatsCallback moved to kvs_webrtc.c where it belongs

/* Free every streaming session. The cleanup loop normally frees them as they end;
 * at teardown it has exited, and the SDK deinit waits for every SCTP association. */
static VOID freeAllAppWebRTCSessions(papp_webrtc_context_t pContext)
{
    PAppWebRTCSession sessions[ARRAY_SIZE(pContext->webrtcSessionList)];
    UINT32 i, count;

    if (!IS_VALID_MUTEX_VALUE(pContext->streamingSessionListReadLock)) {
        return;   /* context never finished init: no sessions */
    }
    /* Unpublish them first: callers such as app_webrtc_trigger_offer() look sessions
     * up by peer under the object lock, and must not find one being freed */
    if (IS_VALID_MUTEX_VALUE(pContext->sampleConfigurationObjLock)) {
        MUTEX_LOCK(pContext->sampleConfigurationObjLock);
        if (pContext->pRtcPeerConnectionForRemoteClient != NULL) {
            hashTableClear(pContext->pRtcPeerConnectionForRemoteClient);
        }
        MUTEX_UNLOCK(pContext->sampleConfigurationObjLock);
    }
    /* Detach under the list lock, free outside it: freeing a session closes its peer
     * connection, whose state callback takes the same (non-recursive) lock. */
    MUTEX_LOCK(pContext->streamingSessionListReadLock);
    count = pContext->streamingSessionCount;
    for (i = 0; i < count; ++i) {
        sessions[i] = pContext->webrtcSessionList[i];
        pContext->webrtcSessionList[i] = NULL;
    }
    pContext->streamingSessionCount = 0;
    MUTEX_UNLOCK(pContext->streamingSessionListReadLock);

    for (i = 0; i < count; ++i) {
        if (sessions[i] != NULL) {
            freeAppWebRTCSession(&sessions[i]);
        }
    }
}

/**
 * @brief Free WebRTC application context
 *
 * This replaces freeSampleConfiguration with a clean implementation that only
 * cleans up resources actually used by the app_webrtc layer.
 */
STATUS freeAppWebRTCContext(papp_webrtc_context_t* ppContext)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    papp_webrtc_context_t pContext;
    UINT64 data;
    StackQueueIterator iterator;

    CHK(ppContext != NULL, STATUS_NULL_ARG);
    pContext = *ppContext;

    CHK(pContext != NULL, retStatus);

    /* === Free Player Resources === */
    if (IS_VALID_MUTEX_VALUE(pContext->playerLock)) {
        MUTEX_FREE(pContext->playerLock);
    }

    /* === Free Signaling Data Structures === */
    if (pContext->pPendingSignalingMessageForRemoteClient != NULL) {
        /* Iterate and free all the pending queues */
        stackQueueGetIterator(pContext->pPendingSignalingMessageForRemoteClient, &iterator);
        while (IS_VALID_ITERATOR(iterator)) {
            stackQueueIteratorGetItem(iterator, &data);
            stackQueueIteratorNext(&iterator);
            freeMessageQueue((PPendingMessageQueue) HANDLE_TO_POINTER(data));
        }

        stackQueueClear(pContext->pPendingSignalingMessageForRemoteClient, FALSE);
        stackQueueFree(pContext->pPendingSignalingMessageForRemoteClient);
        pContext->pPendingSignalingMessageForRemoteClient = NULL;
    }

    if (pContext->pRtcPeerConnectionForRemoteClient != NULL) {
        hashTableClear(pContext->pRtcPeerConnectionForRemoteClient);
        hashTableFree(pContext->pRtcPeerConnectionForRemoteClient);
        pContext->pRtcPeerConnectionForRemoteClient = NULL;
    }

    /* === Free Sessions === */
    freeAllAppWebRTCSessions(pContext);

    /* === Free Media Buffers === */
    SAFE_MEMFREE(pContext->pVideoFrameBuffer);
    SAFE_MEMFREE(pContext->pAudioFrameBuffer);

    /* === Synchronization Cleanup === */
    if (IS_VALID_CVAR_VALUE(pContext->cvar) && IS_VALID_MUTEX_VALUE(pContext->sampleConfigurationObjLock)) {
        CVAR_BROADCAST(pContext->cvar);
        MUTEX_LOCK(pContext->sampleConfigurationObjLock);
        MUTEX_UNLOCK(pContext->sampleConfigurationObjLock);
    }

    if (IS_VALID_MUTEX_VALUE(pContext->sampleConfigurationObjLock)) {
        MUTEX_FREE(pContext->sampleConfigurationObjLock);
    }

    if (IS_VALID_MUTEX_VALUE(pContext->streamingSessionListReadLock)) {
        MUTEX_FREE(pContext->streamingSessionListReadLock);
    }

    if (IS_VALID_MUTEX_VALUE(pContext->signalingSendMessageLock)) {
        MUTEX_FREE(pContext->signalingSendMessageLock);
    }

    if (IS_VALID_CVAR_VALUE(pContext->cvar)) {
        CVAR_FREE(pContext->cvar);
    }

    /* === File Logging === */
    if (pContext->enableFileLogging) {
        /* Note: freeFileLogger() is KVS-specific and not essential for core functionality */
#ifdef KVS_FILE_LOGGER_H
        freeFileLogger();
#else
        ESP_LOGW(TAG, "KVS file logging not available, cleanup skipped");
#endif
    }

    /* === Free Context === */
    SAFE_MEMFREE(*ppContext);

CleanUp:

    LEAVES();
    return retStatus;
}

STATUS sessionCleanupWait(PSampleConfiguration pSampleConfiguration, bool isSignalingOnly)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    BOOL sampleConfigurationObjLockLocked = FALSE, streamingSessionListReadLockLocked = FALSE;
    PAppWebRTCSession pAppWebRTCSession = NULL;
    UINT32 i, clientIdHash;
    // Signaling reconnect retry state. It starts fresh on every run.
    UINT32 retryCount = 0;
    UINT64 lastRetryTime = 0, connectionStartTime = 0;
    BOOL connectionInProgress = FALSE;

    CHK(pSampleConfiguration != NULL, STATUS_NULL_ARG);

    while (!ATOMIC_LOAD_BOOL(&pSampleConfiguration->appTerminateFlag)) {
        // Get the signaling client state
        MUTEX_LOCK(pSampleConfiguration->sampleConfigurationObjLock);
        sampleConfigurationObjLockLocked = TRUE;

        // Check for terminated streaming session
        for (i = 0; i < pSampleConfiguration->streamingSessionCount; ++i) {
            if (ATOMIC_LOAD_BOOL(&pSampleConfiguration->webrtcSessionList[i]->terminateFlag)) {
                pAppWebRTCSession = pSampleConfiguration->webrtcSessionList[i];

                // Remove from the hash table
                clientIdHash = COMPUTE_CRC32((PBYTE) pAppWebRTCSession->peerId, (UINT32) STRLEN(pAppWebRTCSession->peerId));
                CHK_STATUS(hashTableRemove(pSampleConfiguration->pRtcPeerConnectionForRemoteClient, clientIdHash));

                MUTEX_LOCK(pSampleConfiguration->streamingSessionListReadLock);
                streamingSessionListReadLockLocked = TRUE;

                // Remove from the array
                for (UINT32 j = i; j < pSampleConfiguration->streamingSessionCount - 1; ++j) {
                    pSampleConfiguration->webrtcSessionList[j] = pSampleConfiguration->webrtcSessionList[j + 1];
                }

                pSampleConfiguration->streamingSessionCount--;
                MUTEX_UNLOCK(pSampleConfiguration->streamingSessionListReadLock);
                streamingSessionListReadLockLocked = FALSE;

                CHK_LOG_ERR(freeAppWebRTCSession(&pAppWebRTCSession));

                // Quit the for loop as we have modified the collection and the for loop iterator
                break;
            }
        }

        // Signaling reconnection should be handled by the signaling interface implementation
        // if needed for specific use cases.

        // Check if we need to re-create the signaling client on-the-fly with retry mechanism
        BOOL needsRecreate = ATOMIC_LOAD_BOOL(&pSampleConfiguration->recreate_signaling_client);
        if (needsRecreate) {
            DLOGD("recreateSignalingClient flag is TRUE, checking conditions");
        }

        if (needsRecreate &&
            gWebRtcAppConfig.signaling_client_if != NULL &&
            gSignalingClientData != NULL) {

            UINT64 currentTime = GETTIME();

            // Exponential backoff: 5s, 10s, 20s, 40s, 60s (max)
            UINT64 retryDelays[] = {
                5 * HUNDREDS_OF_NANOS_IN_A_SECOND,   // 5 seconds
                10 * HUNDREDS_OF_NANOS_IN_A_SECOND,  // 10 seconds
                20 * HUNDREDS_OF_NANOS_IN_A_SECOND,  // 20 seconds
                40 * HUNDREDS_OF_NANOS_IN_A_SECOND,  // 40 seconds
                60 * HUNDREDS_OF_NANOS_IN_A_SECOND   // 60 seconds (max)
            };
            UINT32 maxRetryIndex = ARRAY_SIZE(retryDelays) - 1;
            UINT32 currentRetryIndex = MIN(retryCount, maxRetryIndex);
            UINT64 retryDelay = retryDelays[currentRetryIndex];

            // Connection timeout: 15 seconds
            const UINT64 CONNECTION_TIMEOUT = 15 * HUNDREDS_OF_NANOS_IN_A_SECOND;

            // Check for connection timeout
            if (connectionInProgress && (currentTime - connectionStartTime >= CONNECTION_TIMEOUT)) {
                DLOGE("Connection attempt timed out after %llu seconds, marking as failed",
                      (unsigned long long) (CONNECTION_TIMEOUT / HUNDREDS_OF_NANOS_IN_A_SECOND));
                connectionInProgress = FALSE;
                retryCount++;
                lastRetryTime = currentTime;
                // Keep recreate_signaling_client flag TRUE to continue retrying
            }

            // Check if enough time has passed since last retry attempt
            BOOL shouldRetry = !connectionInProgress &&
                             ((lastRetryTime == 0) || (currentTime - lastRetryTime >= retryDelay));

            if (shouldRetry) {
                DLOGI("Reconnecting signaling client (attempt %d, delay: %llu seconds)",
                      retryCount + 1, (unsigned long long) (retryDelay / HUNDREDS_OF_NANOS_IN_A_SECOND));

                // Disconnect and reconnect (don't abort loop on disconnect failure —
                // the connection may already be broken, which is why we're reconnecting).
                // Drop the lock across the blocking disconnect()/connect() so a slow reconnect
                // can't starve the worker that needs it to answer inbound offers.
                //
                // reconnectInProgress is the handshake with app_webrtc_terminate(): with the
                // lock released it can no longer infer that this loop is parked, so it waits
                // on this flag before freeing the signaling client and this context.
                ATOMIC_STORE_BOOL(&pSampleConfiguration->reconnectInProgress, TRUE);

                // Terminate stores appTerminateFlag before it loads reconnectInProgress,
                // so with this load one of the two always sees the other: either we bail
                // out here, or terminate waits for the reconnect to finish.
                if (ATOMIC_LOAD_BOOL(&pSampleConfiguration->appTerminateFlag)) {
                    DLOGI("Terminate requested before signaling reconnect - leaving cleanup loop");
                    ATOMIC_STORE_BOOL(&pSampleConfiguration->reconnectInProgress, FALSE);
                    MUTEX_UNLOCK(pSampleConfiguration->sampleConfigurationObjLock);
                    sampleConfigurationObjLockLocked = FALSE;
                    break;
                }

                MUTEX_UNLOCK(pSampleConfiguration->sampleConfigurationObjLock);
                sampleConfigurationObjLockLocked = FALSE;

                retStatus = gWebRtcAppConfig.signaling_client_if->disconnect(gSignalingClientData);
                if (STATUS_FAILED(retStatus)) {
                    DLOGW("Signaling disconnect failed: 0x%08x (continuing with reconnect)", retStatus);
                    retStatus = STATUS_SUCCESS;
                }

                // Mark connection as starting
                connectionInProgress = TRUE;
                connectionStartTime = currentTime;

                retStatus = gWebRtcAppConfig.signaling_client_if->connect(gSignalingClientData);

                // Release the handshake before re-locking. A terminate that arrived
                // during the reconnect is blocked on this flag, so it has not freed
                // the mutex or the context yet and the re-lock below is safe.
                ATOMIC_STORE_BOOL(&pSampleConfiguration->reconnectInProgress, FALSE);
                MUTEX_LOCK(pSampleConfiguration->sampleConfigurationObjLock);
                sampleConfigurationObjLockLocked = TRUE;

                // Terminate may have been requested while we were unlocked. Bail out
                // now rather than carrying on against a context about to be freed.
                if (ATOMIC_LOAD_BOOL(&pSampleConfiguration->appTerminateFlag)) {
                    DLOGI("Terminate requested during signaling reconnect - leaving cleanup loop");
                    // A connect cut short by the terminate is not an error
                    retStatus = STATUS_SUCCESS;
                    MUTEX_UNLOCK(pSampleConfiguration->sampleConfigurationObjLock);
                    sampleConfigurationObjLockLocked = FALSE;
                    break;
                }

                if (STATUS_FAILED(retStatus)) {
                    // Immediate failure - update retry tracking
                    connectionInProgress = FALSE;
                    retryCount++;
                    lastRetryTime = currentTime;
                    DLOGE("Failed to start signaling client connection: 0x%08x (attempt %d, next retry in %llu seconds)",
                          retStatus, retryCount,
                          (unsigned long long) (retryDelays[MIN(retryCount, maxRetryIndex)] / HUNDREDS_OF_NANOS_IN_A_SECOND));

                    // Reset status to avoid breaking the loop
                    retStatus = STATUS_SUCCESS;
                } else {
                    // Connection started successfully - but don't reset retry tracking yet
                    // Wait for actual connection success in the next iteration
                    DLOGI("Signaling client connection started, waiting for completion...");
                }
            } else if (connectionInProgress) {
                DLOGD("Connection in progress for %llu seconds (timeout: %llu)",
                      (unsigned long long) ((currentTime - connectionStartTime) / HUNDREDS_OF_NANOS_IN_A_SECOND),
                      (unsigned long long) (CONNECTION_TIMEOUT / HUNDREDS_OF_NANOS_IN_A_SECOND));
            } else {
                // Not time to retry yet
                UINT64 timeUntilNextRetry = retryDelay - (currentTime - lastRetryTime);
                DLOGD("Waiting %llu more seconds before next reconnection attempt",
                      (unsigned long long) (timeUntilNextRetry / HUNDREDS_OF_NANOS_IN_A_SECOND));
            }

            // Check if connection actually succeeded by checking signaling state
            if (connectionInProgress) {
                webrtc_signaling_state_t currentState = WEBRTC_SIGNALING_STATE_NEW;

                if (gWebRtcAppConfig.signaling_client_if->get_state != NULL) {
                    retStatus = gWebRtcAppConfig.signaling_client_if->get_state(gSignalingClientData, &currentState);

                    if (STATUS_SUCCEEDED(retStatus)) {
                        if (currentState == WEBRTC_SIGNALING_STATE_CONNECTED) {
                            /* Connection succeeded - reset retry tracking */
                            DLOGI("Signaling connection verified as connected");
                            connectionInProgress = FALSE;
                            retryCount = 0;
                            lastRetryTime = 0;
                            /* The recreate_signaling_client flag should already be reset by state callback,
                             * but we can safely clear it here as well for robustness */
                            ATOMIC_STORE_BOOL(&pSampleConfiguration->recreate_signaling_client, FALSE);
                        } else if (currentState == WEBRTC_SIGNALING_STATE_FAILED ||
                                   currentState == WEBRTC_SIGNALING_STATE_DISCONNECTED) {
                            /* Connection failed - mark for retry */
                            DLOGE("Signaling connection failed (state: %d), will retry", currentState);
                            connectionInProgress = FALSE;
                            retryCount++;
                            lastRetryTime = currentTime;
                        }
                        /* else: still in CONNECTING state, keep waiting */
                    }

                    /* Reset retStatus to avoid breaking the loop */
                    retStatus = STATUS_SUCCESS;
                }
            }
        }

        if (!isSignalingOnly) {
            // Check if any lingering pending message queues (don't abort loop on failure)
            CHK_LOG_ERR(removeExpiredMessageQueues(pSampleConfiguration->pPendingSignalingMessageForRemoteClient));
        }
        // A terminate raises the flag and broadcasts, but this pass can be busy for seconds
        // (freeing a session that just closed), so the broadcast finds nobody waiting. Check
        // before sleeping, or the terminate waits out the whole period. The check and the
        // wait are one step under the lock, which wakeCleanupLoop() relies on.
        if (ATOMIC_LOAD_BOOL(&pSampleConfiguration->appTerminateFlag)) {
            MUTEX_UNLOCK(pSampleConfiguration->sampleConfigurationObjLock);
            sampleConfigurationObjLockLocked = FALSE;
            break;
        }
        // periodically wake up and clean up terminated streaming session
        CVAR_WAIT(pSampleConfiguration->cvar, pSampleConfiguration->sampleConfigurationObjLock, SAMPLE_SESSION_CLEANUP_WAIT_PERIOD);
        MUTEX_UNLOCK(pSampleConfiguration->sampleConfigurationObjLock);
        sampleConfigurationObjLockLocked = FALSE;
    }

CleanUp:

    CHK_LOG_ERR(retStatus);

    if (sampleConfigurationObjLockLocked) {
        MUTEX_UNLOCK(pSampleConfiguration->sampleConfigurationObjLock);
    }

    if (streamingSessionListReadLockLocked) {
        MUTEX_UNLOCK(pSampleConfiguration->streamingSessionListReadLock);
    }

    LEAVES();
    return retStatus;
}

STATUS submitPendingIceCandidate(PPendingMessageQueue pPendingMessageQueue, PAppWebRTCSession pAppWebRTCSession)
{
    STATUS retStatus = STATUS_SUCCESS;
    BOOL noPendingSignalingMessageForClient = FALSE;
    webrtc_message_t* pWebRtcMessage = NULL;
    UINT64 hashValue;

    CHK(pPendingMessageQueue != NULL && pPendingMessageQueue->messageQueue != NULL && pAppWebRTCSession != NULL, STATUS_NULL_ARG);

    do {
        CHK_STATUS(stackQueueIsEmpty(pPendingMessageQueue->messageQueue, &noPendingSignalingMessageForClient));
        if (!noPendingSignalingMessageForClient) {
            hashValue = 0;
            CHK_STATUS(stackQueueDequeue(pPendingMessageQueue->messageQueue, &hashValue));
            pWebRtcMessage = (webrtc_message_t*) HANDLE_TO_POINTER(hashValue);
            CHK(pWebRtcMessage != NULL, STATUS_INTERNAL_ERROR);
            if (pWebRtcMessage->message_type == WEBRTC_MESSAGE_TYPE_ICE_CANDIDATE) {
                // Use peer connection interface for queued ICE candidate handling if available
                if (gWebRtcAppConfig.peer_connection_if != NULL &&
                    gWebRtcAppConfig.peer_connection_if->send_message != NULL) {
                    DLOGI("Processing queued ICE candidate for peer: %s", pWebRtcMessage->peer_client_id);

                    // Send message through interface using stored session handle
                    STATUS interface_status = gWebRtcAppConfig.peer_connection_if->send_message(
                        pAppWebRTCSession->interface_session_handle, pWebRtcMessage);
                    CHK_STATUS(interface_status);
                }
            }
            // Clean up the webrtc message and its payload
            if (pWebRtcMessage != NULL) {
                if (pWebRtcMessage->payload != NULL) {
                    SAFE_MEMFREE(pWebRtcMessage->payload);
                }
                SAFE_MEMFREE(pWebRtcMessage);
            }
        }
    } while (!noPendingSignalingMessageForClient);

    CHK_STATUS(freeMessageQueue(pPendingMessageQueue));

CleanUp:

    // Clean up webrtc message if not processed
    if (pWebRtcMessage != NULL) {
        if (pWebRtcMessage->payload != NULL) {
            SAFE_MEMFREE(pWebRtcMessage->payload);
        }
        SAFE_MEMFREE(pWebRtcMessage);
    }
    CHK_LOG_ERR(retStatus);
    return retStatus;
}

/**
 * @brief Wrapper function to adapt portable signaling interface to KVS SDK format
 *
 * This function handles bridge mode fast path and validates the message
 * before calling the actual signalingMessageReceived function directly.
 */
static WEBRTC_STATUS signalingMessageReceivedWrapper(uint64_t customData, webrtc_message_t* pWebRtcMessage)
{
    STATUS kvsStatus = STATUS_SUCCESS;
    PSampleConfiguration pSampleConfiguration = (PSampleConfiguration) HANDLE_TO_POINTER(customData);

    if (pWebRtcMessage == NULL) {
        return WEBRTC_STATUS_NULL_ARG;
    }

    // BRIDGE MODE FAST PATH: If in bridge mode, forward message directly to bridge interface
    if (pSampleConfiguration != NULL && pSampleConfiguration->bridge_mode) {
        webrtc_peer_connection_if_t* pc_interface = gWebRtcAppConfig.peer_connection_if;
        if (pc_interface != NULL && pc_interface->send_message != NULL) {
            // Forward directly to bridge - no session management needed
            WEBRTC_STATUS bridge_status = pc_interface->send_message(NULL, pWebRtcMessage);
            if (bridge_status != WEBRTC_STATUS_SUCCESS) {
                ESP_LOGE("app_webrtc", "Failed to forward message to bridge: 0x%08x", bridge_status);
                return WEBRTC_STATUS_INTERNAL_ERROR;
            }

            ESP_LOGD("app_webrtc", "Message forwarded to bridge successfully");
            return WEBRTC_STATUS_SUCCESS;
        } else {
            ESP_LOGE("app_webrtc", "Bridge mode enabled but no bridge interface available");
            return WEBRTC_STATUS_INVALID_OPERATION;
        }
    }

    // Normal processing when not in bridge mode - pass message directly
    // Validate peer_id in the message - check for empty string only
    if (pWebRtcMessage->peer_client_id[0] == '\0') {
        ESP_LOGW(TAG, "Empty peer_client_id in message - this will cause issues. Using default value.");
        // Use a default peer ID to avoid crashes
        STRNCPY((PCHAR)pWebRtcMessage->peer_client_id, "default", APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN);
        pWebRtcMessage->peer_client_id[APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN] = '\0';
    }

    // Call the signaling function directly with the webrtc_message_t
    kvsStatus = signalingMessageReceived((UINT64)customData, pWebRtcMessage);

    // Check for errors and log them with more details
    if (kvsStatus != STATUS_SUCCESS) {
        ESP_LOGE(TAG, "Failed to process %s: 0x%08" PRIx32 ", peer_id=%s",
                 pWebRtcMessage->message_type == WEBRTC_MESSAGE_TYPE_OFFER ? "offer" :
                 pWebRtcMessage->message_type == WEBRTC_MESSAGE_TYPE_ANSWER ? "answer" :
                 pWebRtcMessage->message_type == WEBRTC_MESSAGE_TYPE_ICE_CANDIDATE ? "ICE candidate" : "unknown message",
                 kvsStatus,
                 pWebRtcMessage->peer_client_id);
    }

    // Convert STATUS to WEBRTC_STATUS
    return (kvsStatus == STATUS_SUCCESS) ? WEBRTC_STATUS_SUCCESS : WEBRTC_STATUS_INTERNAL_ERROR;
}

STATUS signalingMessageReceived(UINT64 customData, webrtc_message_t* pWebRtcMessage)
{
    STATUS retStatus = STATUS_SUCCESS;
    PSampleConfiguration pSampleConfiguration = (PSampleConfiguration) HANDLE_TO_POINTER(customData);

    // Declared before the first CHK: it jumps to CleanUp, which reads most of these.
    BOOL peerConnectionFound = FALSE, locked = FALSE, freeStreamingSession = FALSE, sessionPending = FALSE;
    UINT32 clientIdHash;
    UINT64 hashValue = 0;
    PPendingMessageQueue pPendingMessageQueue = NULL;
    PAppWebRTCSession pAppWebRTCSession = NULL;
    webrtc_message_t* pWebRtcMessageCopy = NULL;

    CHK(pSampleConfiguration != NULL, STATUS_NULL_ARG);

    /* Before any lock and any session work: an app that sleeps when idle needs to
     * stay up for the whole negotiation, and fetching the ICE servers alone can
     * take seconds. */
    if (pWebRtcMessage->message_type == WEBRTC_MESSAGE_TYPE_OFFER) {
        raiseEvent(APP_WEBRTC_EVENT_RECEIVED_OFFER, 0, pWebRtcMessage->peer_client_id, "Received offer");
    }

    MUTEX_LOCK(pSampleConfiguration->sampleConfigurationObjLock);
    locked = TRUE;

    clientIdHash = COMPUTE_CRC32((PBYTE) pWebRtcMessage->peer_client_id,
                                 (UINT32) STRLEN(pWebRtcMessage->peer_client_id));
    CHK_STATUS(hashTableContains(pSampleConfiguration->pRtcPeerConnectionForRemoteClient, clientIdHash, &peerConnectionFound));
    if (peerConnectionFound) {
        CHK_STATUS(hashTableGet(pSampleConfiguration->pRtcPeerConnectionForRemoteClient, clientIdHash, &hashValue));
        pAppWebRTCSession = (PAppWebRTCSession) HANDLE_TO_POINTER(hashValue);
    }

    // Declare variables once at the top of function scope to avoid redefinition errors
    webrtc_peer_connection_if_t* pc_interface = NULL;
    WEBRTC_STATUS message_status = WEBRTC_STATUS_SUCCESS;

    switch (pWebRtcMessage->message_type) {
        case WEBRTC_MESSAGE_TYPE_OFFER:
            if (peerConnectionFound) {
                /*
                 * Re-offer / re-negotiation handling: a second offer arrived from the same client_id.
                 * Decide between true re-negotiation (reuse existing session) and session
                 * replacement (tear down old, create new) based on the session's terminate flag.
                 */
                if (!ATOMIC_LOAD_BOOL(&pAppWebRTCSession->terminateFlag)) {
                    /* True re-negotiation: connection is still active. Re-use existing session
                     * and process the new offer on it via the pluggable interface. */
                    ESP_LOGI(TAG, "Re-negotiation: processing re-offer from peer %s on existing connection",
                             pWebRtcMessage->peer_client_id);

                    pc_interface = gWebRtcAppConfig.peer_connection_if;
                    if (pc_interface != NULL && pAppWebRTCSession->interface_session_handle != NULL) {
                        message_status = pc_interface->send_message(pAppWebRTCSession->interface_session_handle, pWebRtcMessage);
                        if (message_status != WEBRTC_STATUS_SUCCESS) {
                            ESP_LOGE(TAG, "Failed to process re-offer via interface: 0x%08x", message_status);
                            CHK(FALSE, STATUS_INTERNAL_ERROR);
                        }
                        DLOGD("Successfully processed re-offer for peer: %s", pWebRtcMessage->peer_client_id);
                    } else {
                        ESP_LOGE(TAG, "No interface available for re-negotiation with peer %s",
                                 pWebRtcMessage->peer_client_id);
                        CHK(FALSE, STATUS_INVALID_OPERATION);
                    }
                    break;
                }

                /* Session replacement: the old connection is terminated (DISCONNECTED/FAILED/CLOSED).
                 * Clean up the old session and fall through to create a new one. */
                ESP_LOGI(TAG, "Session replacement: replacing terminated session for peer %s",
                         pWebRtcMessage->peer_client_id);

                // Remove old session from hash table
                CHK_STATUS(hashTableRemove(pSampleConfiguration->pRtcPeerConnectionForRemoteClient, clientIdHash));

                // Remove old session from session list and free it
                MUTEX_LOCK(pSampleConfiguration->streamingSessionListReadLock);
                for (UINT32 idx = 0; idx < pSampleConfiguration->streamingSessionCount; ++idx) {
                    if (pSampleConfiguration->webrtcSessionList[idx] == pAppWebRTCSession) {
                        pSampleConfiguration->streamingSessionCount--;
                        pSampleConfiguration->webrtcSessionList[idx] =
                            pSampleConfiguration->webrtcSessionList[pSampleConfiguration->streamingSessionCount];
                        break;
                    }
                }
                MUTEX_UNLOCK(pSampleConfiguration->streamingSessionListReadLock);

                freeAppWebRTCSession(&pAppWebRTCSession);
                pAppWebRTCSession = NULL;
                // Fall through to create a new session below
            }

            /*
             * Create new streaming session for each offer, then insert the client id and streaming session into
             * pRtcPeerConnectionForRemoteClient for subsequent ice candidate messages. Lastly check if there is
             * any ice candidate messages queued in pPendingSignalingMessageForRemoteClient. If so then submit
             * all of them.
             */

            // Check session limits (bridge mode is handled in wrapper)
            if (pSampleConfiguration->streamingSessionCount >= ARRAY_SIZE(pSampleConfiguration->webrtcSessionList)) {
                DLOGW("Max simultaneous streaming session count reached.");

                // Need to remove the pending queue if any.
                // This is a simple optimization as the session cleanup will
                // handle the cleanup of pending message queue after a while
                CHK_STATUS(getPendingMessageQueueForHash(pSampleConfiguration->pPendingSignalingMessageForRemoteClient, clientIdHash, TRUE,
                                                         &pPendingMessageQueue));

                CHK(FALSE, retStatus);
            }

            // g_kvs_webrtc_client should be initialized once in app_webrtc_runTask
            if (g_kvs_webrtc_client == NULL) {
                ESP_LOGE(TAG, "Peer connection client not initialized - should have been initialized in app_webrtc_runTask");
                CHK(FALSE, STATUS_INVALID_OPERATION);
            }

            sessionPendingBegin(pSampleConfiguration, pWebRtcMessage->peer_client_id);
            sessionPending = TRUE;

            // Check if we have a pluggable interface or need to use legacy functions directly
            pc_interface = gWebRtcAppConfig.peer_connection_if;

            // Create session - either through interface or direct legacy call
            if (pc_interface != NULL) {

                /* Progressive ICE Optimization:
                 * Trigger non-blocking ICE server refresh using progressive mechanism
                 * This gets STUN servers immediately and triggers background TURN fetching
                 */
                app_webrtc_trigger_progressive_ice("new session", pWebRtcMessage->peer_client_id, true);

                // Use pluggable interface
                void* session_handle = NULL;

                // Create the session
                WEBRTC_STATUS create_status = pc_interface->create_session(
                    g_kvs_webrtc_client,
                    pWebRtcMessage->peer_client_id,
                    FALSE,  // is_initiator = FALSE for master (responder)
                    NULL,  // Use client-level data channel config
                    &session_handle);

                if (create_status != WEBRTC_STATUS_SUCCESS) {
                    ESP_LOGE(TAG, "Failed to create peer connection session via interface: 0x%08x", create_status);
                    CHK(FALSE, STATUS_INTERNAL_ERROR);
                }

                // All interfaces: create compatibility structure that wraps the interface session
                pAppWebRTCSession = (PAppWebRTCSession) MEMCALLOC(1, SIZEOF(AppWebRTCSession));
                CHK(pAppWebRTCSession != NULL, STATUS_NOT_ENOUGH_MEMORY);

                // Initialize essential fields that legacy code expects
                pAppWebRTCSession->firstFrame = TRUE;
                pAppWebRTCSession->offerReceiveTime = GETTIME();
                STRCPY(pAppWebRTCSession->peerId, pWebRtcMessage->peer_client_id);
                ATOMIC_STORE_BOOL(&pAppWebRTCSession->peerIdReceived, TRUE);
                pAppWebRTCSession->pSampleConfiguration = pSampleConfiguration;
                // Store interface session handle for ALL interfaces
                pAppWebRTCSession->interface_session_handle = session_handle;
                // CRITICAL: Set pPeerConnection to NULL to indicate interface mode
                pAppWebRTCSession->pPeerConnection = NULL;
            }

            freeStreamingSession = TRUE;

            // Set up callbacks for the session
            if (pc_interface != NULL && pc_interface->set_callbacks != NULL) {
                WEBRTC_STATUS cb_status = pc_interface->set_callbacks(
                    pAppWebRTCSession->interface_session_handle,
                    POINTER_TO_HANDLE(pAppWebRTCSession),  // Pass specific session, not global config
                    peerOutboundMessageWrapper,
                    peerConnectionStateChangedWrapper);
                if (cb_status != WEBRTC_STATUS_SUCCESS) {
                    ESP_LOGW(TAG, "Failed to set peer connection callbacks: 0x%08x", cb_status);
                }
            }

            if (pc_interface != NULL) {
                message_status = pc_interface->send_message(pAppWebRTCSession->interface_session_handle, pWebRtcMessage);
                if (message_status != WEBRTC_STATUS_SUCCESS) {
                    ESP_LOGE(TAG, "Failed to process offer via interface: 0x%08x", message_status);
                    CHK(FALSE, STATUS_INTERNAL_ERROR);
                }
            }

            DLOGD("Successfully processed offer via unified interface for peer: %s",
                  pWebRtcMessage->peer_client_id);

            // If there are any ice candidate messages in the queue for this client id, submit them now.
            CHK_STATUS(getPendingMessageQueueForHash(pSampleConfiguration->pPendingSignalingMessageForRemoteClient, clientIdHash, TRUE,
                                                     &pPendingMessageQueue));
            if (pPendingMessageQueue != NULL) {
                CHK_STATUS(submitPendingIceCandidate(pPendingMessageQueue, pAppWebRTCSession));

                // NULL the pointer to avoid it being freed in the cleanup
                pPendingMessageQueue = NULL;
            }

            /* Publish last: the pending-ICE submit above can fail, and CleanUp frees
             * the session without removing it from the hash table. */
            CHK_STATUS(hashTablePut(pSampleConfiguration->pRtcPeerConnectionForRemoteClient, clientIdHash, POINTER_TO_HANDLE(pAppWebRTCSession)));

            MUTEX_LOCK(pSampleConfiguration->streamingSessionListReadLock);
            pSampleConfiguration->webrtcSessionList[pSampleConfiguration->streamingSessionCount++] = pAppWebRTCSession;
            BOOL closeNow = sessionPendingEndLocked(pSampleConfiguration, pAppWebRTCSession);
            MUTEX_UNLOCK(pSampleConfiguration->streamingSessionListReadLock);
            sessionPending = FALSE;
            freeStreamingSession = FALSE;
            if (closeNow) {
                ESP_LOGI(TAG, "Closing session for peer %s on request", pWebRtcMessage->peer_client_id);
                CVAR_BROADCAST(pSampleConfiguration->cvar);
            }

            break;

        case WEBRTC_MESSAGE_TYPE_ANSWER:
            /*
             * For viewer, session should already exist. Use unified interface to process the answer.
             */
            /* Apply the answer to the session of the peer that sent it, found
             * by its client ID above. A KVS master sends its answer with no
             * client ID, so a viewer with its one session takes that one. */
            if (!peerConnectionFound && pWebRtcMessage->peer_client_id[0] == '\0' &&
                pSampleConfiguration->streamingSessionCount == 1) {
                pAppWebRTCSession = pSampleConfiguration->webrtcSessionList[0];
            }
            CHK(pAppWebRTCSession != NULL, STATUS_INVALID_OPERATION);

            pc_interface = gWebRtcAppConfig.peer_connection_if;

            if (pc_interface != NULL) {
                // Use pluggable interface
                DLOGD("Using pluggable peer connection interface for answer from peer: %s",
                      pWebRtcMessage->peer_client_id);

                /* Progressive ICE Optimization:
                 * Trigger non-blocking ICE server refresh for answer processing
                 */
                app_webrtc_trigger_progressive_ice("answer processing", pAppWebRTCSession->peerId, true);

                // Use the message directly since it's already in the right format
                message_status = pc_interface->send_message(pAppWebRTCSession->interface_session_handle, pWebRtcMessage);
                if (message_status != WEBRTC_STATUS_SUCCESS) {
                    ESP_LOGE(TAG, "Failed to process answer via interface: 0x%08x", message_status);
                    CHK(FALSE, STATUS_INTERNAL_ERROR);
                }
            }

            // Note: No need to update hash table for ANSWER - session already exists from OFFER

            // If there are any ice candidate messages in the queue for this client id, submit them now.
            CHK_STATUS(getPendingMessageQueueForHash(pSampleConfiguration->pPendingSignalingMessageForRemoteClient, clientIdHash, TRUE,
                                                     &pPendingMessageQueue));
            if (pPendingMessageQueue != NULL) {
                CHK_STATUS(submitPendingIceCandidate(pPendingMessageQueue, pAppWebRTCSession));

                // NULL the pointer to avoid it being freed in the cleanup
                pPendingMessageQueue = NULL;
            }

            // Note: ICE stats timer now managed by kvs_webrtc.c implementation
            // Skip metrics collection as we're removing KVS signaling dependencies
            // The metrics would be collected by the signaling interface if needed
            DLOGP("[Signaling offer sent to answer received]");
            break;

        case WEBRTC_MESSAGE_TYPE_ICE_CANDIDATE:
            DLOGD("Received ICE candidate message from peer: %s", pWebRtcMessage->peer_client_id);
            /* Reject an implausibly large (peer-controlled) payload up front — before any
             * queue is created/enqueued — so the later +1 can't UINT32-wrap and a failure
             * here can't leave a half-registered pending queue behind (use-after-free). */
            CHK(pWebRtcMessage->payload_len <= APP_WEBRTC_MAX_MESSAGE_PAYLOAD_LEN, STATUS_INVALID_ARG);
            /*
             * if peer connection hasn't been created, create an queue to store the ice candidate message. Otherwise
             * submit the signaling message into the corresponding streaming session.
             */
            if (!peerConnectionFound) {
                CHK_STATUS(getPendingMessageQueueForHash(pSampleConfiguration->pPendingSignalingMessageForRemoteClient, clientIdHash, FALSE,
                                                         &pPendingMessageQueue));
                if (pPendingMessageQueue == NULL) {
                    CHK_STATUS(createMessageQueue(clientIdHash, &pPendingMessageQueue));
                    CHK_STATUS(stackQueueEnqueue(pSampleConfiguration->pPendingSignalingMessageForRemoteClient, POINTER_TO_HANDLE(pPendingMessageQueue)));
                }

                pWebRtcMessageCopy = (webrtc_message_t*) MEMCALLOC(1, SIZEOF(webrtc_message_t));
                CHK(pWebRtcMessageCopy != NULL, STATUS_NOT_ENOUGH_MEMORY);

                // Copy the webrtc_message_t structure and handle payload appropriately
                // Copy all fields except payload
                pWebRtcMessageCopy->version = pWebRtcMessage->version;
                pWebRtcMessageCopy->message_type = pWebRtcMessage->message_type;
                STRNCPY(pWebRtcMessageCopy->correlation_id, pWebRtcMessage->correlation_id, APP_WEBRTC_MAX_CORRELATION_ID_LEN);
                pWebRtcMessageCopy->correlation_id[APP_WEBRTC_MAX_CORRELATION_ID_LEN] = '\0';
                STRNCPY(pWebRtcMessageCopy->peer_client_id, pWebRtcMessage->peer_client_id, APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN);
                pWebRtcMessageCopy->peer_client_id[APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN] = '\0';
                pWebRtcMessageCopy->payload_len = pWebRtcMessage->payload_len;

                // Handle payload copying - always allocate separate memory for queue storage
                // (payload_len already capped at the top of this case)
                if (pWebRtcMessage->payload_len > 0 && pWebRtcMessage->payload != NULL) {
                    pWebRtcMessageCopy->payload = (PCHAR) MEMALLOC(pWebRtcMessage->payload_len + 1);
                    CHK(pWebRtcMessageCopy->payload != NULL, STATUS_NOT_ENOUGH_MEMORY);
                    MEMCPY(pWebRtcMessageCopy->payload, pWebRtcMessage->payload, pWebRtcMessage->payload_len);
                    pWebRtcMessageCopy->payload[pWebRtcMessage->payload_len] = '\0';  // Null terminate
                } else {
                    pWebRtcMessageCopy->payload = NULL;
                }

                CHK_STATUS(stackQueueEnqueue(pPendingMessageQueue->messageQueue, POINTER_TO_HANDLE(pWebRtcMessageCopy)));

                // NULL the pointers to not free any longer
                pPendingMessageQueue = NULL;
                pWebRtcMessageCopy = NULL;
            } else {
                pc_interface = gWebRtcAppConfig.peer_connection_if;
                if (pc_interface != NULL) {
                    // For interface calls: pass the session that the interface expects
                    // If we have interface_session_handle, use it; otherwise pass the session directly
                    void* session_to_pass = pAppWebRTCSession;
                    if (pAppWebRTCSession->interface_session_handle != NULL) {
                        session_to_pass = pAppWebRTCSession->interface_session_handle;
                    }
                    // Use the message directly since it's already in the right format
                    message_status = pc_interface->send_message(session_to_pass, pWebRtcMessage);
                    if (message_status != WEBRTC_STATUS_SUCCESS) {
                        ESP_LOGE("app_webrtc", "Failed to process ICE candidate via interface: 0x%08x", message_status);
                        CHK(FALSE, STATUS_INTERNAL_ERROR);
                    }
                }
            }
            break;

        default:
            DLOGD("Unhandled signaling message type %u", pWebRtcMessage->message_type);
            break;
    }

    MUTEX_UNLOCK(pSampleConfiguration->sampleConfigurationObjLock);
    locked = FALSE;

CleanUp:

    // Clean up webrtc message copy if allocated
    if (pWebRtcMessageCopy != NULL) {
        // Free the payload if allocated separately
        if (pWebRtcMessageCopy->payload != NULL) {
            SAFE_MEMFREE(pWebRtcMessageCopy->payload);
        }
        // Free the message itself
        SAFE_MEMFREE(pWebRtcMessageCopy);
        pWebRtcMessageCopy = NULL;
    }

    if (pPendingMessageQueue != NULL) {
        freeMessageQueue(pPendingMessageQueue);
    }

    if (sessionPending) {
        sessionPendingAbort(pSampleConfiguration);
    }

    if (freeStreamingSession && pAppWebRTCSession != NULL) {
        freeAppWebRTCSession(&pAppWebRTCSession);
    }

    if (locked) {
        MUTEX_UNLOCK(pSampleConfiguration->sampleConfigurationObjLock);
    }

    CHK_LOG_ERR(retStatus);
    return retStatus;
}

STATUS createMessageQueue(UINT64 hashValue, PPendingMessageQueue* ppPendingMessageQueue)
{
    STATUS retStatus = STATUS_SUCCESS;
    PPendingMessageQueue pPendingMessageQueue = NULL;

    CHK(ppPendingMessageQueue != NULL, STATUS_NULL_ARG);

    CHK(NULL != (pPendingMessageQueue = (PPendingMessageQueue) MEMCALLOC(1, SIZEOF(PendingMessageQueue))), STATUS_NOT_ENOUGH_MEMORY);
    pPendingMessageQueue->hashValue = hashValue;
    pPendingMessageQueue->createTime = GETTIME();
    CHK_STATUS(stackQueueCreate(&pPendingMessageQueue->messageQueue));

CleanUp:

    if (STATUS_FAILED(retStatus) && pPendingMessageQueue != NULL) {
        freeMessageQueue(pPendingMessageQueue);
        pPendingMessageQueue = NULL;
    }

    if (ppPendingMessageQueue != NULL) {
        *ppPendingMessageQueue = pPendingMessageQueue;
    }

    return retStatus;
}

STATUS freeMessageQueue(PPendingMessageQueue pPendingMessageQueue)
{
    STATUS retStatus = STATUS_SUCCESS;

    // free is idempotent
    CHK(pPendingMessageQueue != NULL, retStatus);

    if (pPendingMessageQueue->messageQueue != NULL) {
        stackQueueClear(pPendingMessageQueue->messageQueue, TRUE);
        stackQueueFree(pPendingMessageQueue->messageQueue);
    }

    MEMFREE(pPendingMessageQueue);

CleanUp:
    return retStatus;
}

STATUS getPendingMessageQueueForHash(PStackQueue pPendingQueue, UINT64 clientHash, BOOL remove, PPendingMessageQueue* ppPendingMessageQueue)
{
    STATUS retStatus = STATUS_SUCCESS;
    PPendingMessageQueue pPendingMessageQueue = NULL;
    StackQueueIterator iterator;
    BOOL iterate = TRUE;
    UINT64 data;

    CHK(pPendingQueue != NULL && ppPendingMessageQueue != NULL, STATUS_NULL_ARG);

    CHK_STATUS(stackQueueGetIterator(pPendingQueue, &iterator));
    while (iterate && IS_VALID_ITERATOR(iterator)) {
        CHK_STATUS(stackQueueIteratorGetItem(iterator, &data));
        CHK_STATUS(stackQueueIteratorNext(&iterator));

        pPendingMessageQueue = (PPendingMessageQueue) HANDLE_TO_POINTER(data);

        if (clientHash == pPendingMessageQueue->hashValue) {
            *ppPendingMessageQueue = pPendingMessageQueue;
            iterate = FALSE;

            // Check if the item needs to be removed
            if (remove) {
                // This is OK to do as we are terminating the iterator anyway
                CHK_STATUS(stackQueueRemoveItem(pPendingQueue, data));
            }
        }
    }

CleanUp:

    return retStatus;
}

STATUS removeExpiredMessageQueues(PStackQueue pPendingQueue)
{
    STATUS retStatus = STATUS_SUCCESS;
    PPendingMessageQueue pPendingMessageQueue = NULL;
    UINT32 i, count;
    UINT64 data, curTime;

    CHK(pPendingQueue != NULL, STATUS_NULL_ARG);

    curTime = GETTIME();
    CHK_STATUS(stackQueueGetCount(pPendingQueue, &count));

    // Dequeue and enqueue in order to not break the iterator while removing an item
    for (i = 0; i < count; i++) {
        CHK_STATUS(stackQueueDequeue(pPendingQueue, &data));

        // Check for expiry
        pPendingMessageQueue = (PPendingMessageQueue) HANDLE_TO_POINTER(data);
        if (pPendingMessageQueue->createTime + SAMPLE_PENDING_MESSAGE_CLEANUP_DURATION < curTime) {
            // Message queue has expired and needs to be freed
            CHK_STATUS(freeMessageQueue(pPendingMessageQueue));
        } else {
            // Enqueue back again as it's still valued
            CHK_STATUS(stackQueueEnqueue(pPendingQueue, data));
        }
    }

CleanUp:

    return retStatus;
}

/* WebRTC App API Implementation */

/**
 * @brief Initialize WebRTC application with the given configuration
 */
WEBRTC_STATUS app_webrtc_init(app_webrtc_config_t *config)
{
    ENTERS();
    WEBRTC_STATUS retStatus = WEBRTC_STATUS_SUCCESS;
    PSampleConfiguration pSampleConfiguration = NULL;

    CHK(config != NULL, STATUS_NULL_ARG);
    CHK(config->signaling_client_if != NULL, STATUS_NULL_ARG);
    CHK(!gapp_webrtc_initialized, STATUS_INVALID_OPERATION);

    /* Require the core signaling lifecycle methods (a missing one should fail here, not silently
     * no-op later). ICE-refresh methods stay optional — apprtc implements them only partially. */
    if (config->signaling_client_if->init == NULL || config->signaling_client_if->connect == NULL ||
        config->signaling_client_if->disconnect == NULL || config->signaling_client_if->send_message == NULL ||
        config->signaling_client_if->free == NULL) {
        DLOGE("signaling_client_if is missing a required method (init/connect/disconnect/send_message/free)");
        CHK(FALSE, STATUS_INVALID_OPERATION);
    }

    // Initialize flash wrapper first
    retStatus = flash_wrapper_init();
    if (STATUS_FAILED(retStatus)) {
        DLOGE("Failed to initialize flash wrapper");
        goto CleanUp;
    }

    // Initialize and run the work queue if not already done
    esp_work_queue_config_t work_queue_config = ESP_WORK_QUEUE_CONFIG_DEFAULT();
    work_queue_config.stack_size = 32 * 1024;

    if (esp_work_queue_init_with_config(&work_queue_config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize work queue");
        retStatus = STATUS_INTERNAL_ERROR;
        goto CleanUp;
    }

    if (esp_work_queue_start() != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start work queue");
        retStatus = STATUS_INTERNAL_ERROR;
        goto CleanUp;
    }

    // Store the user config in our global structure
    MEMCPY(&gWebRtcAppConfig, config, SIZEOF(app_webrtc_config_t));

    // Apply reasonable defaults for configuration not provided by user
    BOOL trickle_ice = TRUE;  // Always enabled for faster connection setup
    BOOL use_turn = TRUE;     // Always enabled for better NAT traversal
    UINT32 log_level = LOG_LEVEL_WARN;  // WARN level - sufficient for normal cases
    webrtc_channel_role_type_t role_type = WEBRTC_CHANNEL_ROLE_TYPE_MASTER;  // Most common case for IoT devices

    ESP_LOGI(TAG, "WebRTC app initializing with reasonable defaults:");
    ESP_LOGI(TAG, "  - Role: %s", role_type == WEBRTC_CHANNEL_ROLE_TYPE_MASTER ? "MASTER" : "VIEWER");
    ESP_LOGI(TAG, "  - Trickle ICE: %s", trickle_ice ? "enabled" : "disabled");
    ESP_LOGI(TAG, "  - TURN servers: %s", use_turn ? "enabled" : "disabled");
    ESP_LOGI(TAG, "  - WebRTC Log level: %d (WARN, can be changed via app_webrtc_set_log_level)", (int) log_level);

    // Validate peer connection interface
    if (config->peer_connection_if == NULL) {
        DLOGE("Cannot initialize WebRTC - peer_connection_if is required");
        DLOGE("You must provide a valid peer_connection_if in app_webrtc_config_t");
        CHK(FALSE, STATUS_INVALID_OPERATION);
    }
    /* Require the peer-connection lifecycle methods. create_session is intentionally NOT required:
     * the split-mode bridge peer-connection omits it, and that absence selects signaling-only mode. */
    if (config->peer_connection_if->init == NULL || config->peer_connection_if->free == NULL) {
        DLOGE("peer_connection_if is missing a required method (init/free)");
        CHK(FALSE, STATUS_INVALID_OPERATION);
    }

    // Initialize the event callback mutex if not already done
    if (!IS_VALID_MUTEX_VALUE(gEventCallbackLock)) {
        gEventCallbackLock = MUTEX_CREATE(FALSE);
    }

    // Create the sample configuration with reasonable defaults
    // We don't need signaling_only flag anymore as we're using the peer_connection_if
    BOOL signaling_only = FALSE; // This will be ignored by the implementation
    CHK_STATUS(createAppWebRTCContext(trickle_ice, use_turn, log_level, signaling_only, &pSampleConfiguration));

    // Store the sample configuration for later use
    gSampleConfiguration = pSampleConfiguration;

    // Note: This can be overridden later using app_webrtc_set_role() advanced API
    pSampleConfiguration->channel_role_type = role_type;

    // Apply reasonable defaults for media configuration
    pSampleConfiguration->audioCodec = APP_WEBRTC_CODEC_OPUS;  // Most common audio codec
    pSampleConfiguration->videoCodec = APP_WEBRTC_CODEC_H264;  // Most common video codec

    // Auto-detect media type based on provided interfaces
    if (config->video_capture != NULL && config->audio_capture != NULL) {
        pSampleConfiguration->mediaType = APP_WEBRTC_MEDIA_AUDIO_VIDEO;
        DLOGI("Media type: audio+video (auto-detected)");
    } else if (config->video_capture != NULL) {
        pSampleConfiguration->mediaType = APP_WEBRTC_MEDIA_VIDEO;
        DLOGI("Media type: video-only (auto-detected)");
    } else if (config->audio_capture != NULL) {
        // Note: There's no APP_WEBRTC_MEDIA_AUDIO_ONLY, so fallback to audio+video
        pSampleConfiguration->mediaType = APP_WEBRTC_MEDIA_AUDIO_VIDEO;
        DLOGI("Media type: audio+video (fallback for audio-only)");
    } else {
        pSampleConfiguration->mediaType = APP_WEBRTC_MEDIA_AUDIO_VIDEO;  // Default for signaling-only
        DLOGI("Media type: audio+video (default for signaling-only)");
    }

    // Configure media capture interfaces if provided
    if (config->video_capture != NULL) {
        pSampleConfiguration->video_capture = config->video_capture;
        DLOGI("Video capture interface configured");
    }

    if (config->audio_capture != NULL) {
        pSampleConfiguration->audio_capture = config->audio_capture;
        DLOGI("Audio capture interface configured");
    }

    // Configure media player interfaces if provided
    if (config->video_player != NULL) {
        pSampleConfiguration->video_player = config->video_player;
        DLOGI("Video player interface configured");
    }

    if (config->audio_player != NULL) {
        pSampleConfiguration->audio_player = config->audio_player;
        DLOGI("Audio player interface configured");
    }

    // TODO: Register event handler with peer connection interface
    // Currently disabled because pSampleConfiguration is not of type kvs_pc_client_t*
    // which is what register_event_handler expects.

    // Default: disable media reception (most IoT devices are senders)
    pSampleConfiguration->receive_media = FALSE;

    // Set the WebRTC app as initialized
    gapp_webrtc_initialized = TRUE;

    // Raise the initialized event
    raiseEvent(APP_WEBRTC_EVENT_INITIALIZED, STATUS_SUCCESS, NULL, "WebRTC app initialized with reasonable defaults");

    DLOGI("WebRTC app initialized successfully with simplified configuration");

CleanUp:
    if (STATUS_FAILED(retStatus)) {
        DLOGE("Failed to initialize WebRTC app with status 0x%08x", retStatus);
        if (pSampleConfiguration != NULL) {
            freeAppWebRTCContext(&pSampleConfiguration);
        }
    }

    LEAVES();
    return retStatus;
}

/**
 * @brief Task function to run the WebRTC application
 * This task handles the WebRTC application main loop
 */
static void app_webrtc_runTask(void *pvParameters)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    ESP_LOGD(TAG, "Running WebRTC application in task");

    // Initialize peer connection interface if provided
    if (gWebRtcAppConfig.peer_connection_if != NULL) {
        // Detect if this is a bridge-only interface (create_session == NULL)
        gSampleConfiguration->bridge_mode = (gWebRtcAppConfig.peer_connection_if->create_session == NULL);
        if (gSampleConfiguration->bridge_mode) {
            ESP_LOGD(TAG, "Bridge-only mode detected (no real WebRTC sessions will be created)");
            // Set the callbacks to the bridge interface
            // NOTE: For bridge mode, we still use global config since there are no specific sessions
            gWebRtcAppConfig.peer_connection_if->set_callbacks(
                NULL, // No session_handle for bridge mode
                POINTER_TO_HANDLE(gSampleConfiguration), // customData - keep global for bridge mode
                peerOutboundMessageWrapper, // From peer connection interface
                peerConnectionStateChangedWrapper); // From peer connection interface
        } else {
            ESP_LOGD(TAG, "Real WebRTC interface detected");
        }

        ESP_LOGD(TAG, "Initializing peer connection client via interface");

        // Create a generic peer connection config that includes media interfaces
        static webrtc_peer_connection_config_t generic_config = {0};

        // Pass media interfaces from app_webrtc
        generic_config.video_capture = gWebRtcAppConfig.video_capture;
        generic_config.audio_capture = gWebRtcAppConfig.audio_capture;
        generic_config.video_player = gWebRtcAppConfig.video_player;
        generic_config.audio_player = gWebRtcAppConfig.audio_player;

        // Pass codec configuration from app_webrtc (no conversion needed)
        generic_config.audio_codec = gSampleConfiguration->audioCodec;
        generic_config.video_codec = gSampleConfiguration->videoCodec;

        // Pass data channel configuration from app_webrtc
        generic_config.data_channel_config = gWebRtcAppConfig.data_channel_config;

        // Pass the implementation-specific config as opaque pointer
        generic_config.peer_connection_cfg = gWebRtcAppConfig.implementation_config;

        ESP_LOGD(TAG, "Created generic peer connection config with media interfaces");

        // Initialize the peer connection client
        WEBRTC_STATUS init_status = gWebRtcAppConfig.peer_connection_if->init(&generic_config, &g_kvs_webrtc_client);

        if (init_status != WEBRTC_STATUS_SUCCESS) {
            DLOGE("Failed to initialize peer connection client: 0x%08x", init_status);
            CHK(FALSE, STATUS_INTERNAL_ERROR);
        }

        ESP_LOGD(TAG, "Peer connection client initialized successfully via interface");

        // Apply early data channel callbacks if registered
        if (g_early_data_channel_callbacks.callbacks_registered &&
            gWebRtcAppConfig.peer_connection_if->set_data_channel_callbacks != NULL) {

            // Set the callbacks using the peer connection interface
            WEBRTC_STATUS cbStatus = gWebRtcAppConfig.peer_connection_if->set_data_channel_callbacks(
                                            g_kvs_webrtc_client,
                                            g_early_data_channel_callbacks.onOpen,
                                            g_early_data_channel_callbacks.onMessage,
                                            g_early_data_channel_callbacks.custom_data
                                        );
            if (STATUS_SUCCEEDED(cbStatus)) {
                DLOGI("Successfully applied early data channel callbacks");
            } else {
                DLOGW("Failed to apply early data channel callbacks: 0x%08x", cbStatus);
            }
        }
    } else {
        // No peer connection interface provided - assume legacy mode (real WebRTC)
        gSampleConfiguration->bridge_mode = FALSE;
        DLOGI("No peer connection interface provided - skipping peer connection initialization");
    }

    // Initialize signaling client first, then set ICE servers
    if (gWebRtcAppConfig.signaling_client_if != NULL && gWebRtcAppConfig.signaling_cfg != NULL) {
        DLOGD("Initializing signaling client using interface");

        // Initialize the signaling client using the interface and opaque config.
        // Retry indefinitely with exponential backoff on transient failures
        // (e.g. WiFi not connected yet, DNS not ready). sessionCleanupWait
        // only retries connect(), not init(), so init failures must be
        // retried here. On an embedded device there is no human to intervene,
        // so giving up is worse than retrying.
        UINT32 init_delay_ms = 5000;
        for (int attempt = 1; /* retry indefinitely */; attempt++) {
            retStatus = gWebRtcAppConfig.signaling_client_if->init(
                gWebRtcAppConfig.signaling_cfg,
                &gSignalingClientData);

            if (STATUS_SUCCEEDED(retStatus)) {
                break;
            }

            ESP_LOGW(TAG, "Signaling init failed (attempt %d, ret 0x%08" PRIx32 "), retrying in %" PRIu32 " ms...",
                     attempt, retStatus, init_delay_ms);
            for (UINT32 slept = 0; slept < init_delay_ms && !ATOMIC_LOAD_BOOL(&gSampleConfiguration->appTerminateFlag);
                 slept += 100) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            CHK(!ATOMIC_LOAD_BOOL(&gSampleConfiguration->appTerminateFlag), STATUS_SUCCESS);
            init_delay_ms = MIN(init_delay_ms * 2, 60000);
        }
        // A terminate during a successful init() found no client to abort. Stop before
        // the first connect. The teardown frees the client.
        CHK(!ATOMIC_LOAD_BOOL(&gSampleConfiguration->appTerminateFlag), STATUS_SUCCESS);

        DLOGI("Signaling client initialized successfully");

        // Set the role type for the signaling client
        if (gWebRtcAppConfig.signaling_client_if->set_role_type != NULL) {
            DLOGI("Setting signaling client role type: %d", gSampleConfiguration->channel_role_type);
            retStatus = gWebRtcAppConfig.signaling_client_if->set_role_type(
                gSignalingClientData,
                gSampleConfiguration->channel_role_type);

            if (STATUS_FAILED(retStatus)) {
                DLOGE("Failed to set signaling client role type: 0x%08x", retStatus);
                CHK(FALSE, retStatus);
            }
        }

        // Set up callbacks
        if (gWebRtcAppConfig.signaling_client_if->set_callbacks != NULL) {
            DLOGI("Setting up signaling callbacks");
            retStatus = gWebRtcAppConfig.signaling_client_if->set_callbacks(
                gSignalingClientData,
                POINTER_TO_HANDLE(gSampleConfiguration),
                signalingMessageReceivedWrapper,
                signalingClientStateChangedWrapper,
                signalingClientErrorWrapper);

            if (STATUS_FAILED(retStatus)) {
                DLOGE("Failed to set signaling callbacks: 0x%08x", retStatus);
                CHK(FALSE, retStatus);
            }
        }

        // Set up progressive ICE server update callback if supported
        if (gWebRtcAppConfig.signaling_client_if->set_ice_update_callback != NULL) {
            DLOGI("Setting up progressive ICE update callback");
            retStatus = gWebRtcAppConfig.signaling_client_if->set_ice_update_callback(
                gSignalingClientData,
                POINTER_TO_HANDLE(gSampleConfiguration),
                app_webrtc_on_ice_servers_updated);

            if (STATUS_FAILED(retStatus)) {
                DLOGE("Failed to set ICE update callback: 0x%08x", retStatus);
                // Non-fatal error - progressive ICE is optional
                DLOGW("Progressive ICE callback setup failed, falling back to traditional mode");
            } else {
                DLOGD("Progressive ICE callback registered successfully");
            }
        } else {
            DLOGW("Progressive ICE updates not supported by signaling interface");
        }

        // Connect the signaling client
        if (gWebRtcAppConfig.signaling_client_if->connect != NULL) {
            DLOGD("Connecting signaling client");
            retStatus = gWebRtcAppConfig.signaling_client_if->connect(gSignalingClientData);

            if (STATUS_FAILED(retStatus) && ATOMIC_LOAD_BOOL(&gSampleConfiguration->appTerminateFlag)) {
                DLOGI("Initial signaling connect stopped by terminate");
                retStatus = STATUS_SUCCESS;
            } else if (STATUS_FAILED(retStatus)) {
                DLOGE("Initial signaling client connection failed: 0x%08x", retStatus);
                DLOGI("Connection failure will be handled by retry logic in sessionCleanupWait");

                // Set the recreate flag to trigger retry logic in sessionCleanupWait
                ATOMIC_STORE_BOOL(&gSampleConfiguration->recreate_signaling_client, TRUE);

                // Reset status to continue to sessionCleanupWait - don't treat initial connection failure as fatal
                retStatus = STATUS_SUCCESS;
            } else {
                ESP_LOGD(TAG, "Initial signaling client connection successful");
            }
        }
    } else {
        DLOGI("No signaling client interface or config provided, running in streaming-only mode");
    }

    // Wait for termination
    sessionCleanupWait(gSampleConfiguration, FALSE);
    DLOGI("WebRTC app terminated");

CleanUp:
    if (STATUS_FAILED(retStatus)) {
        DLOGE("WebRTC app run failed with status 0x%08x", retStatus);
        raiseEvent(APP_WEBRTC_EVENT_ERROR, retStatus, NULL, "WebRTC application run failed");
    }

    // Terminate WebRTC application: this task owns the teardown
    pthread_mutex_lock(&gRunTaskLock);
    gRunTaskTearingDown = TRUE;   /* stays set until the next app_webrtc_run() */
    pthread_mutex_unlock(&gRunTaskLock);
    app_webrtc_teardown();
    DLOGI("WebRTC task cleanup done");

#if CONFIG_IDF_TARGET_LINUX
    gWebRtcRunTaskHandle = NULL;
    gRunTaskDone = TRUE;
    vTaskDelete(NULL);
#else
    /* The TCB and stack are static and the next app_webrtc_run() reuses them. A
     * self-deleted task stays on the kernel's termination list until the idle task
     * reaps it, so park here instead; reapRunTask() deletes the task from outside. */
    gRunTaskDone = TRUE;
    for (;;) {
        vTaskSuspend(NULL);
    }
#endif

    LEAVES();
}

/* Delete a run task that has finished its teardown (ESP targets; on Linux the task
 * deletes itself). Deleting a task that is not running unlinks it before
 * vTaskDelete() returns, so its static buffers are free to reuse. Call with
 * gRunTaskLock held. */
static void reapRunTask(void)
{
#if !CONFIG_IDF_TARGET_LINUX
    TaskHandle_t handle = gWebRtcRunTaskHandle;

    if (handle == NULL || !gRunTaskDone) {
        return;
    }
    while (eTaskGetState(handle) != eSuspended) {
        vTaskDelay(1);
    }
    vTaskDelete(handle);
    gWebRtcRunTaskHandle = NULL;
#endif
}

/**
 * @brief Run the WebRTC application and wait for termination
 */
WEBRTC_STATUS app_webrtc_run(void)
{
    ENTERS();
    WEBRTC_STATUS retStatus = WEBRTC_STATUS_SUCCESS;

    CHK(gapp_webrtc_initialized, WEBRTC_STATUS_INVALID_OPERATION);
    CHK(gSampleConfiguration != NULL, WEBRTC_STATUS_INTERNAL_ERROR);

    DLOGI("WebRTC app running");

    // Check if task is already running (a finished one is reaped first)
    pthread_mutex_lock(&gRunTaskLock);
    reapRunTask();
    BOOL running = gWebRtcRunTaskHandle != NULL;
    pthread_mutex_unlock(&gRunTaskLock);
    if (running) {
        DLOGI("WebRTC task is already running");
        CHK(FALSE, WEBRTC_STATUS_INVALID_OPERATION);
    }

    // Create a task to run the WebRTC application
    // Use a higher stack size for the WebRTC task as signaling requires substantial stack
    DLOGI("Creating WebRTC run task");
    gRunTaskTearingDown = FALSE;
    gRunTaskDone = FALSE;

#define WEBRTC_TASK_STACK_SIZE     CONFIG_APP_WEBRTC_TASK_STACK_SIZE
#define WEBRTC_TASK_PRIO           5
#if CONFIG_IDF_TARGET_LINUX
    /* Linux: dynamic task (no SPIRAM; static stacks crash in prvInitialiseNewTask),
     * at the caller's priority: it idles in a host condvar wait the port can't see as
     * blocking, so a higher priority would starve the caller. */
    if (xTaskCreate(app_webrtc_runTask, "webrtc_run", WEBRTC_TASK_STACK_SIZE,
                    NULL, uxTaskPriorityGet(NULL), &gWebRtcRunTaskHandle) != pdPASS) {
        gWebRtcRunTaskHandle = NULL;
    }
#else
    static StaticTask_t *task_buffer = NULL;
    static void *task_stack = NULL;

    /* Check if we need to allocate or reuse existing buffers */
    if (task_buffer == NULL) {
        task_buffer = heap_caps_calloc(1, sizeof(StaticTask_t), MALLOC_CAP_INTERNAL);
    }

    if (task_stack == NULL) {
        task_stack = heap_caps_calloc_prefer(1, WEBRTC_TASK_STACK_SIZE, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_INTERNAL);
    }

    if (!task_buffer || !task_stack) {
        DLOGE("Failed to allocate task buffers");
        CHK(FALSE, WEBRTC_STATUS_NOT_ENOUGH_MEMORY);
    }

    gWebRtcRunTaskHandle = xTaskCreateStatic(
        app_webrtc_runTask,
        "webrtc_run",
        WEBRTC_TASK_STACK_SIZE,
        NULL,
        WEBRTC_TASK_PRIO,
        task_stack,
        task_buffer
    );
#endif

    if (gWebRtcRunTaskHandle == NULL) {
        DLOGE("Failed to create WebRTC run task");
        CHK(FALSE, WEBRTC_STATUS_INTERNAL_ERROR);
    } else {
        DLOGI("WebRTC run task created successfully");
    }

CleanUp:
    if (WEBRTC_STATUS_FAILED(retStatus)) {
        DLOGE("WebRTC app run failed with status 0x%08x", retStatus);
    }

    LEAVES();
    // Convert STATUS to WEBRTC_STATUS for public API consistency
    return retStatus;
}

/* Raise the end-of-session events exactly once per session. Must be called with
 * the session still allocated and without streamingSessionListReadLock held:
 * the lock is not recursive, and a handler may call back into app_webrtc. */
static VOID reportSessionEnded(PAppWebRTCSession pAppWebRTCSession)
{
    if (ATOMIC_EXCHANGE_BOOL(&pAppWebRTCSession->endReported, TRUE)) {
        return;
    }
    // Each event pairs with the one that was actually raised for this session. A
    // session evicted before it connected (liveness watchdog, or an SDK-delivered
    // FAILED) was never announced, and an unpaired PEER_DISCONNECTED walks the
    // app's peer count down for a connection it never counted up -- power_save
    // then arms deep sleep while another viewer is still streaming. Likewise
    // STREAMING_STOPPED pairs with STREAMING_STARTED, raised on MEDIA_STARTING.
    if (ATOMIC_EXCHANGE_BOOL(&pAppWebRTCSession->connectedAnnounced, FALSE)) {
        raiseEvent(APP_WEBRTC_EVENT_PEER_DISCONNECTED, 0, pAppWebRTCSession->peerId, "Peer disconnected");
    }
    if (ATOMIC_EXCHANGE(&pAppWebRTCSession->streamingState, STREAMING_STATE_ENDED) == STREAMING_STATE_STARTED) {
        raiseEvent(APP_WEBRTC_EVENT_STREAMING_STOPPED, 0, pAppWebRTCSession->peerId, "Media streaming stopped");
    }
}

/* Session creation runs under sampleConfigurationObjLock, from the session's
 * create_session() until it is added to webrtcSessionList. A close asked for in that
 * window cannot find it in the list, so the peer is published here for the length of
 * that window. */
static VOID sessionPendingBegin(PSampleConfiguration pSampleConfiguration, const char *peer_id)
{
    MUTEX_LOCK(pSampleConfiguration->streamingSessionListReadLock);
    STRNCPY(pSampleConfiguration->sessionPendingPeerId, peer_id, SIZEOF(pSampleConfiguration->sessionPendingPeerId) - 1);
    pSampleConfiguration->sessionPendingPeerId[SIZEOF(pSampleConfiguration->sessionPendingPeerId) - 1] = '\0';
    pSampleConfiguration->closeSessionPending = FALSE;
    MUTEX_UNLOCK(pSampleConfiguration->streamingSessionListReadLock);
}

/* With streamingSessionListReadLock held, as the session is added to the list (or with
 * pAppWebRTCSession NULL when its creation failed). TRUE when a close was asked for
 * meanwhile and the session is now flagged; the caller broadcasts cvar once unlocked. */
static BOOL sessionPendingEndLocked(PSampleConfiguration pSampleConfiguration, PAppWebRTCSession pAppWebRTCSession)
{
    BOOL closeNow = pSampleConfiguration->closeSessionPending && pAppWebRTCSession != NULL;
    if (closeNow) {
        ATOMIC_STORE_BOOL(&pAppWebRTCSession->terminateFlag, TRUE);
    }
    pSampleConfiguration->sessionPendingPeerId[0] = '\0';
    pSampleConfiguration->closeSessionPending = FALSE;
    return closeNow;
}

static VOID sessionPendingAbort(PSampleConfiguration pSampleConfiguration)
{
    MUTEX_LOCK(pSampleConfiguration->streamingSessionListReadLock);
    sessionPendingEndLocked(pSampleConfiguration, NULL);
    MUTEX_UNLOCK(pSampleConfiguration->streamingSessionListReadLock);
}

/* Flag the peer's session for the cleanup loop, or, while that session is still being
 * created, have it flagged as it is added to the list. TRUE when this call asked for
 * the close. */
static BOOL markSessionForClose(PSampleConfiguration pSampleConfiguration, const char *peer_id)
{
    /* Marked under the list lock so the cleanup loop cannot free the session
     * between finding it and flagging it. Nothing of the session is touched
     * after the flag is published; its end is reported by
     * freeAppWebRTCSession() once the cleanup loop has closed the peer
     * connection, outside this lock. */
    BOOL found = FALSE, marked = FALSE, deferred = FALSE;
    MUTEX_LOCK(pSampleConfiguration->streamingSessionListReadLock);
    for (UINT32 i = 0; i < pSampleConfiguration->streamingSessionCount; ++i) {
        PAppWebRTCSession s = pSampleConfiguration->webrtcSessionList[i];
        if (s != NULL && STRCMP(s->peerId, peer_id) == 0) {
            found = TRUE;
            marked = !ATOMIC_EXCHANGE_BOOL(&s->terminateFlag, TRUE);
            break;
        }
    }
    if (!found && !pSampleConfiguration->closeSessionPending && pSampleConfiguration->sessionPendingPeerId[0] != '\0' &&
        STRCMP(pSampleConfiguration->sessionPendingPeerId, peer_id) == 0) {
        pSampleConfiguration->closeSessionPending = TRUE;
        deferred = TRUE;
    }
    MUTEX_UNLOCK(pSampleConfiguration->streamingSessionListReadLock);

    if (marked) {
        CVAR_BROADCAST(pSampleConfiguration->cvar);
    }
    return marked || deferred;
}

/* Split mode: this device keeps no sessions - offers go straight through the bridge -
 * and the streaming host owns the peer connection, so the close is handed to it. Sent
 * outside gRunTaskLock, like the offers the bridge forwards. */
static WEBRTC_STATUS forwardCloseToStreamingHost(const char *peer_id)
{
    webrtc_peer_connection_if_t *pc_interface = gWebRtcAppConfig.peer_connection_if;
    if (pc_interface == NULL || pc_interface->send_message == NULL) {
        return WEBRTC_STATUS_INVALID_OPERATION;
    }

    webrtc_message_t msg;
    MEMSET(&msg, 0, SIZEOF(msg));
    msg.message_type = WEBRTC_MESSAGE_TYPE_CLOSE_SESSION;
    STRNCPY(msg.peer_client_id, peer_id, SIZEOF(msg.peer_client_id) - 1);

    WEBRTC_STATUS status = pc_interface->send_message(NULL, &msg);
    if (status != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "Failed to forward the close for peer %s to the streaming host: 0x%08" PRIx32,
                 peer_id, (uint32_t) status);
        return WEBRTC_STATUS_INTERNAL_ERROR;
    }
    ESP_LOGI(TAG, "Forwarded the close for peer %s to the streaming host", peer_id);
    return WEBRTC_STATUS_SUCCESS;
}

WEBRTC_STATUS app_webrtc_close_session(const char *peer_id)
{
    if (peer_id == NULL) {
        return WEBRTC_STATUS_NULL_ARG;
    }

    /* A signaling EndSession can race the app shutting down. The teardown frees
     * the context, and announces itself under gRunTaskLock first, so the context
     * is only used with that lock held and no teardown under way. A teardown
     * frees and reports every session itself, so there is nothing to close. */
    BOOL marked = FALSE, bridge = FALSE;
    pthread_mutex_lock(&gRunTaskLock);
    if (!gRunTaskTearingDown && !gTerminateTeardownBusy && gSampleConfiguration != NULL) {
        bridge = gSampleConfiguration->bridge_mode;
        if (!bridge) {
            marked = markSessionForClose(gSampleConfiguration, peer_id);
        }
    }
    pthread_mutex_unlock(&gRunTaskLock);

    if (bridge) {
        return forwardCloseToStreamingHost(peer_id);
    }
    if (marked) {
        ESP_LOGI(TAG, "Closing session for peer %s on request", peer_id);
    }
    return WEBRTC_STATUS_SUCCESS;
}

WEBRTC_STATUS app_webrtc_close_all_sessions(void)
{
    PSampleConfiguration pSampleConfiguration = gSampleConfiguration;
    if (pSampleConfiguration == NULL) {
        return WEBRTC_STATUS_SUCCESS; /* nothing running */
    }

    /* Mark every active session for teardown. The session-cleanup loop
     * (sessionCleanupWait) does the actual free + streamingSessionCount--
     * once it sees terminateFlag; the broadcast wakes it immediately. Without
     * this, a signaling disconnect leaves sessions allocated and the count
     * pinned, so the next offer fails with "Max streaming sessions reached". */
    UINT32 marked = 0;
    MUTEX_LOCK(pSampleConfiguration->streamingSessionListReadLock);
    for (UINT32 i = 0; i < pSampleConfiguration->streamingSessionCount; ++i) {
        PAppWebRTCSession s = pSampleConfiguration->webrtcSessionList[i];
        if (s != NULL && !ATOMIC_LOAD_BOOL(&s->terminateFlag)) {
            ATOMIC_STORE_BOOL(&s->terminateFlag, TRUE);
            marked++;
        }
    }
    MUTEX_UNLOCK(pSampleConfiguration->streamingSessionListReadLock);

    if (marked == 0) {
        return WEBRTC_STATUS_SUCCESS;
    }
    CVAR_BROADCAST(pSampleConfiguration->cvar);
    ESP_LOGI(TAG, "Marked %" PRIu32 " active session(s) for cleanup on disconnect", marked);

    /* During the app's own teardown the cleanup loop has already returned, so
     * nothing would bring the count down: the teardown frees the sessions next. */
    if (ATOMIC_LOAD_BOOL(&pSampleConfiguration->appTerminateFlag)) {
        return WEBRTC_STATUS_SUCCESS;
    }

    /* Give the cleanup loop a bounded window to drain so an immediate rejoin
     * finds free slots. Cleanup is async; do not block forever. */
    for (int waited = 0; waited < 200; ++waited) {
        if (pSampleConfiguration->streamingSessionCount == 0) {
            break;
        }
        THREAD_SLEEP(10 * HUNDREDS_OF_NANOS_IN_A_MILLISECOND);
    }
    return WEBRTC_STATUS_SUCCESS;
}

/* Wake sessionCleanupWait() for a raised appTerminateFlag without losing the wakeup.
 * The loop checks the flag and enters CVAR_WAIT under sampleConfigurationObjLock, so
 * once this takes that lock after the flag store, the loop has either seen the flag
 * or is waiting and gets the broadcast. Only a try-lock: whoever holds the context
 * lock may be a callback calling app_webrtc_terminate(), which needs gRunTaskLock.
 * FALSE while the lock is busy; the caller tries again. */
static BOOL wakeCleanupLoop(void)
{
    BOOL woken = TRUE;

    pthread_mutex_lock(&gRunTaskLock);
    if (!gRunTaskTearingDown && gSampleConfiguration != NULL) {
        woken = MUTEX_TRYLOCK(gSampleConfiguration->sampleConfigurationObjLock);
        if (woken) {
            MUTEX_UNLOCK(gSampleConfiguration->sampleConfigurationObjLock);
            CVAR_BROADCAST(gSampleConfiguration->cvar);
        }
    }
    pthread_mutex_unlock(&gRunTaskLock);
    return woken;
}

/* Upper bound for app_webrtc_terminate() waiting on the run task's own teardown:
 * the teardown may first wait out a signaling reconnect for up to
 * APP_WEBRTC_RECONNECT_DRAIN_TIMEOUT_MS, then disconnect and free the clients */
#define APP_WEBRTC_TERMINATE_WAIT_MS (APP_WEBRTC_RECONNECT_DRAIN_TIMEOUT_MS + 15000)

WEBRTC_STATUS app_webrtc_terminate(void)
{
    ENTERS();
    WEBRTC_STATUS retStatus = WEBRTC_STATUS_SUCCESS;
    BOOL runTaskAlive;

    CHK(gapp_webrtc_initialized, WEBRTC_STATUS_INVALID_OPERATION);

    pthread_mutex_lock(&gRunTaskLock);
    /* A run task that left on its own (an error exit) has already torn down what it
     * ran with and is parked; anything initialised since is this call's to tear
     * down. Reap it so the check below sees no run task. */
    reapRunTask();
    runTaskAlive = gWebRtcRunTaskHandle != NULL;
    if (!runTaskAlive) {
        if (gTerminateTeardownBusy) {
            pthread_mutex_unlock(&gRunTaskLock);
            DLOGW("Terminate: a teardown is already in progress");
            CHK(FALSE, WEBRTC_STATUS_INVALID_OPERATION);
        }
        gTerminateTeardownBusy = TRUE;
    }
    pthread_mutex_unlock(&gRunTaskLock);

    /* While the run task is alive it owns the teardown: it leaves its loop on
     * appTerminateFlag and runs app_webrtc_teardown() itself. Any call here only
     * raises the flag (unless that teardown has started), then waits for the task,
     * or returns at once when made from a callback on the run task. */
    if (runTaskAlive) {
        pthread_mutex_lock(&gRunTaskLock);
        if (!gRunTaskTearingDown && gSampleConfiguration != NULL) {
            ATOMIC_STORE_BOOL(&gSampleConfiguration->appTerminateFlag, TRUE);
            /* The run task may be inside a signaling connect, which only checks
             * the flag when it returns: minutes, during an outage. Cut it short.
             * Safe here: the run task frees the client only after setting
             * gRunTaskTearingDown under this lock. */
            if (gSignalingClientData != NULL && gWebRtcAppConfig.signaling_client_if != NULL &&
                gWebRtcAppConfig.signaling_client_if->abort != NULL) {
                gWebRtcAppConfig.signaling_client_if->abort(gSignalingClientData);
            }
        }
        pthread_mutex_unlock(&gRunTaskLock);
        /* On the run task itself the loop is not waiting: it checks the flag before it sleeps */
        if (xTaskGetCurrentTaskHandle() == gWebRtcRunTaskHandle) {
            goto CleanUp;
        }
        BOOL woken = FALSE;
        UINT32 waited_ms = 0;
        while (!gRunTaskDone && waited_ms < APP_WEBRTC_TERMINATE_WAIT_MS) {
            if (!woken) {
                woken = wakeCleanupLoop();
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            waited_ms += 20;
        }
        if (!gRunTaskDone) {
            DLOGW("Terminate: run task still tearing down after %u ms", APP_WEBRTC_TERMINATE_WAIT_MS);
            CHK(FALSE, WEBRTC_STATUS_INTERNAL_ERROR);
        }
        pthread_mutex_lock(&gRunTaskLock);
        reapRunTask();
        pthread_mutex_unlock(&gRunTaskLock);
        DLOGI("Terminate: run task finished teardown after %u ms", waited_ms);
        goto CleanUp;
    }

    retStatus = app_webrtc_teardown();

    pthread_mutex_lock(&gRunTaskLock);
    gTerminateTeardownBusy = FALSE;
    pthread_mutex_unlock(&gRunTaskLock);

CleanUp:
    LEAVES();
    return retStatus;
}

/* The teardown proper: the run task's own, or app_webrtc_terminate()'s when the run
 * task never started */
static WEBRTC_STATUS app_webrtc_teardown(void)
{
    ENTERS();
    WEBRTC_STATUS retStatus = WEBRTC_STATUS_SUCCESS;

    if (gSampleConfiguration != NULL) {
        // Kick off the termination sequence
        ATOMIC_STORE_BOOL(&gSampleConfiguration->appTerminateFlag, TRUE);

        // Wait out an in-flight signaling reconnect. sessionCleanupWait() runs
        // disconnect()/connect() with sampleConfigurationObjLock released, so the
        // lock/unlock handshake in freeAppWebRTCContext() cannot detect it; freeing
        // the signaling client and the context underneath it is a use-after-free on
        // both. Bounded so a wedged reconnect degrades to a warning, not a hang —
        // the signaling send timeout and connect timeout keep this well short of
        // the cap in practice.
        if (ATOMIC_LOAD_BOOL(&gSampleConfiguration->reconnectInProgress)) {
            UINT32 waited_ms = 0;
            DLOGI("Terminate: waiting for in-flight signaling reconnect to finish");
            while (ATOMIC_LOAD_BOOL(&gSampleConfiguration->reconnectInProgress) &&
                   waited_ms < APP_WEBRTC_RECONNECT_DRAIN_TIMEOUT_MS) {
                THREAD_SLEEP(20 * HUNDREDS_OF_NANOS_IN_A_MILLISECOND);
                waited_ms += 20;
            }
            if (ATOMIC_LOAD_BOOL(&gSampleConfiguration->reconnectInProgress)) {
                DLOGW("Terminate: signaling reconnect still in flight after %u ms - proceeding",
                      APP_WEBRTC_RECONNECT_DRAIN_TIMEOUT_MS);
            } else {
                DLOGI("Terminate: reconnect drained after %u ms", waited_ms);
            }
        }

        // Disconnect signaling client if available
        if (gWebRtcAppConfig.signaling_client_if != NULL &&
            gSignalingClientData != NULL &&
            gWebRtcAppConfig.signaling_client_if->disconnect != NULL) {

            DLOGI("Disconnecting signaling client");
            retStatus = gWebRtcAppConfig.signaling_client_if->disconnect(gSignalingClientData);

            if (WEBRTC_STATUS_FAILED(retStatus)) {
                DLOGW("Failed to disconnect signaling client: 0x%08x", retStatus);
                // Continue with termination even if disconnect fails
                retStatus = WEBRTC_STATUS_SUCCESS;
            } else {
                DLOGI("Signaling client disconnected successfully");
            }
        }

        // Sessions first: the peer connection client's free deinitialises the SDK,
        // which waits for every session's SCTP association to be gone
        freeAllAppWebRTCSessions(gSampleConfiguration);

        // Free the peer connection client if available
        if (g_kvs_webrtc_client != NULL) {
            webrtc_peer_connection_if_t* pc_interface = gWebRtcAppConfig.peer_connection_if;

            if (pc_interface != NULL && pc_interface->free != NULL) {
                // Use interface to free the client
                DLOGI("Freeing peer connection client via interface");
                WEBRTC_STATUS free_status = pc_interface->free(g_kvs_webrtc_client);

                if (free_status != WEBRTC_STATUS_SUCCESS) {
                    DLOGW("Failed to free peer connection client via interface: 0x%08x", free_status);
                } else {
                    DLOGI("Peer connection client freed successfully via interface");
                }
            }

            g_kvs_webrtc_client = NULL;
        }

        // Free signaling client if available
        if (gWebRtcAppConfig.signaling_client_if != NULL &&
            gSignalingClientData != NULL &&
            gWebRtcAppConfig.signaling_client_if->free != NULL) {

            DLOGI("Freeing signaling client");
            retStatus = gWebRtcAppConfig.signaling_client_if->free(gSignalingClientData);

            if (WEBRTC_STATUS_FAILED(retStatus)) {
                DLOGW("Failed to free signaling client: 0x%08x", retStatus);
                // Continue with termination even if free fails
                retStatus = WEBRTC_STATUS_SUCCESS;
            } else {
                DLOGI("Signaling client freed successfully");
            }
        }

        // Free sample configuration
        freeAppWebRTCContext(&gSampleConfiguration);
    }

    // Reset state
    gapp_webrtc_initialized = FALSE;
    gSignalingClientData = NULL;
    MEMSET(&gWebRtcAppConfig, 0, SIZEOF(app_webrtc_config_t));

    DLOGI("WebRTC app terminated successfully");

    if (WEBRTC_STATUS_FAILED(retStatus)) {
        DLOGE("WebRTC app termination failed with status 0x%08x", retStatus);
    }

    LEAVES();
    // Convert STATUS to WEBRTC_STATUS for public API consistency
    return retStatus;
}

/**
 * @brief Create and send an offer as the initiator
 *
 * This function creates a WebRTC offer and sends it via the registered signaling callback.
 * It's used when the local peer is the initiator in the session.
 *
 * @param pPeerId Peer ID to send the offer to
 * @return STATUS code of the execution
 */
int app_webrtc_trigger_offer(char *pPeerId)
{
    STATUS retStatus = STATUS_SUCCESS;
    PSampleConfiguration pSampleConfiguration = NULL;
    PAppWebRTCSession pAppWebRTCSession = NULL;
    BOOL locked = FALSE, sessionPending = FALSE;

    CHK(pPeerId != NULL, STATUS_NULL_ARG);
    CHK(gSampleConfiguration != NULL, STATUS_INVALID_OPERATION);

    pSampleConfiguration = gSampleConfiguration;

    DLOGI("Creating an offer for peer: %s", pPeerId);

    // Create a streaming session as the initiator
    MUTEX_LOCK(pSampleConfiguration->sampleConfigurationObjLock);
    locked = TRUE;

    // Check if we already have a session for this peer
    UINT32 clientIdHash = COMPUTE_CRC32((PBYTE) pPeerId, (UINT32) STRLEN(pPeerId));
    BOOL peerConnectionFound = FALSE;

    CHK_STATUS(hashTableContains(pSampleConfiguration->pRtcPeerConnectionForRemoteClient, clientIdHash, &peerConnectionFound));

    if (peerConnectionFound) {
        ESP_LOGW(TAG, "Peer connection already exists for %s, reusing it", pPeerId);
        UINT64 hashValue = 0;
        CHK_STATUS(hashTableGet(pSampleConfiguration->pRtcPeerConnectionForRemoteClient, clientIdHash, &hashValue));
        pAppWebRTCSession = (PAppWebRTCSession) HANDLE_TO_POINTER(hashValue);
    } else {
        // Create new streaming session - check limits (bridge mode handled in wrapper)
        if (pSampleConfiguration->streamingSessionCount >= ARRAY_SIZE(pSampleConfiguration->webrtcSessionList)) {
            ESP_LOGE(TAG, "Max streaming sessions reached");
            CHK(FALSE, STATUS_INVALID_OPERATION);
        }

        // =================================================================
        // UNIFIED SESSION CREATION FOR TRIGGER OFFER: Interface OR Legacy
        // =================================================================

        // Determine which peer connection interface to use
        webrtc_peer_connection_if_t* pc_interface = gWebRtcAppConfig.peer_connection_if;
        BOOL use_direct_legacy = (pc_interface == NULL);

        // g_kvs_webrtc_client should be initialized once in app_webrtc_runTask
        if (g_kvs_webrtc_client == NULL) {
            ESP_LOGE(TAG, "Peer connection client not initialized - should have been initialized in app_webrtc_runTask");
            CHK(FALSE, STATUS_INVALID_OPERATION);
        }

        /* Progressive ICE Optimization:
         * Trigger non-blocking ICE server refresh for offer creation
         */
        app_webrtc_trigger_progressive_ice("offer creation", pPeerId, true);

        sessionPendingBegin(pSampleConfiguration, pPeerId);
        sessionPending = TRUE;

        // Use pluggable interface
        void* session_handle = NULL;
        // Create the session
        WEBRTC_STATUS create_status = pc_interface->create_session(
            g_kvs_webrtc_client,
            pPeerId,
            TRUE,  // is_initiator = TRUE for viewer (initiator)
            NULL,  // Use client-level data channel config
            &session_handle);

        if (create_status != WEBRTC_STATUS_SUCCESS) {
            ESP_LOGE("app_webrtc", "Failed to create peer connection session: 0x%08x", create_status);
            CHK(FALSE, STATUS_INTERNAL_ERROR);
        }

        // All interfaces: create compatibility structure that wraps the interface session
        pAppWebRTCSession = (PAppWebRTCSession) MEMCALLOC(1, SIZEOF(AppWebRTCSession));
            CHK(pAppWebRTCSession != NULL, STATUS_NOT_ENOUGH_MEMORY);

        // Initialize essential fields that legacy code expects
        pAppWebRTCSession->firstFrame = TRUE;
        pAppWebRTCSession->offerReceiveTime = GETTIME();
        STRCPY(pAppWebRTCSession->peerId, pPeerId);
        ATOMIC_STORE_BOOL(&pAppWebRTCSession->peerIdReceived, TRUE);
        pAppWebRTCSession->pSampleConfiguration = pSampleConfiguration;

        // Store interface session handle for ALL interfaces
        pAppWebRTCSession->interface_session_handle = session_handle;
        // CRITICAL: Set pPeerConnection to NULL to indicate interface mode
        pAppWebRTCSession->pPeerConnection = NULL;

        // Wire callbacks through unified interface (only for interface mode)
        if (pc_interface->set_callbacks != NULL) {
            WEBRTC_STATUS cb_status = pc_interface->set_callbacks(
                pAppWebRTCSession->interface_session_handle,
                POINTER_TO_HANDLE(pAppWebRTCSession),  // Pass specific session, not global config
                peerOutboundMessageWrapper,
                peerConnectionStateChangedWrapper);
            if (cb_status != WEBRTC_STATUS_SUCCESS) {
                ESP_LOGW("app_webrtc", "Failed to set peer connection callbacks: 0x%08x", cb_status);
            }
        }

        // Add to the list and hash table
        MUTEX_LOCK(pSampleConfiguration->streamingSessionListReadLock);
        pSampleConfiguration->webrtcSessionList[pSampleConfiguration->streamingSessionCount++] = pAppWebRTCSession;
        BOOL closeNow = sessionPendingEndLocked(pSampleConfiguration, pAppWebRTCSession);
        MUTEX_UNLOCK(pSampleConfiguration->streamingSessionListReadLock);
        sessionPending = FALSE;
        if (closeNow) {
            ESP_LOGI(TAG, "Closing session for peer %s on request", pPeerId);
            CVAR_BROADCAST(pSampleConfiguration->cvar);
        }

        CHK_STATUS(hashTablePut(pSampleConfiguration->pRtcPeerConnectionForRemoteClient, clientIdHash, POINTER_TO_HANDLE(pAppWebRTCSession)));
    }

    MUTEX_UNLOCK(pSampleConfiguration->sampleConfigurationObjLock);
    locked = FALSE;

    webrtc_peer_connection_if_t* pc_interface = gWebRtcAppConfig.peer_connection_if;

    if (pc_interface != NULL) {
        DLOGD("Creating offer using peer connection interface");

        // Check if session already exists for this peer
        if (pAppWebRTCSession->interface_session_handle != NULL) {
            DLOGD("Using existing session with handle: %p", (void *)pAppWebRTCSession->interface_session_handle);
            raiseEvent(APP_WEBRTC_EVENT_SENT_OFFER, 0, pPeerId, "Using existing session");
        } else {
            DLOGD("Creating new session as initiator, will auto-generate offer");
            // Create session as initiator - this will automatically generate and send offer
            void* session_handle = NULL;
            WEBRTC_STATUS create_status = pc_interface->create_session(
                g_kvs_webrtc_client, pPeerId, TRUE, NULL, &session_handle);  // TRUE = is_initiator, NULL = use client config

            if (create_status != WEBRTC_STATUS_SUCCESS) {
                ESP_LOGE(TAG, "Failed to create initiator session via interface: 0x%08" PRIx32, (UINT32) create_status);
                CHK(FALSE, STATUS_INTERNAL_ERROR);
            }

            // Store the session handle
            pAppWebRTCSession->interface_session_handle = session_handle;

            // Set callbacks for this session - IMPORTANT: This must happen BEFORE auto-offer generation
            WEBRTC_STATUS cb_status = pc_interface->set_callbacks(session_handle, POINTER_TO_HANDLE(pAppWebRTCSession),
                                                  peerOutboundMessageWrapper, peerConnectionStateChangedWrapper);
            if (cb_status != WEBRTC_STATUS_SUCCESS) {
                ESP_LOGE(TAG, "Failed to set session callbacks: 0x%08" PRIx32, (UINT32) cb_status);
                CHK(FALSE, STATUS_INTERNAL_ERROR);
            }

            raiseEvent(APP_WEBRTC_EVENT_SENT_OFFER, 0, pPeerId, "Triggered offer creation via interface");
        }
    }

CleanUp:

    if (sessionPending) {
        sessionPendingAbort(pSampleConfiguration);
    }

    if (locked) {
        MUTEX_UNLOCK(pSampleConfiguration->sampleConfigurationObjLock);
    }

    if (STATUS_FAILED(retStatus)) {
        ESP_LOGE(TAG, "Failed to create and send offer: 0x%08" PRIx32, (UINT32) retStatus);
    }

    return (int) retStatus;
}

/**
 * @brief Get ICE servers configuration from the WebRTC application
 */
WEBRTC_STATUS app_webrtc_get_ice_servers(PUINT32 pIceServerCount, PVOID pIceConfiguration)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    app_webrtc_ice_servers_payload_t ice_config;

    CHK(pIceServerCount != NULL && pIceConfiguration != NULL, STATUS_NULL_ARG);
    CHK(gSignalingClientData != NULL && gWebRtcAppConfig.signaling_client_if != NULL, STATUS_INVALID_OPERATION);

    // Initialize configuration
    MEMSET(&ice_config, 0x00, SIZEOF(app_webrtc_ice_servers_payload_t));

    // Get ICE servers from signaling client interface
    if (gWebRtcAppConfig.signaling_client_if->get_ice_servers != NULL) {
        // Pass the ice_servers array directly to keep the interface generic
        CHK_STATUS(gWebRtcAppConfig.signaling_client_if->get_ice_servers(
            gSignalingClientData,
            pIceServerCount,
            ice_config.ice_servers));  // Use app_webrtc ice_servers array
    } else {
        ESP_LOGW(TAG, "No get_ice_servers function available in signaling interface");
        *pIceServerCount = 0;
        CHK(FALSE, STATUS_SUCCESS);
    }

    // Copy the ICE servers array to the output buffer
    // Caller expects app_webrtc_ice_server_t array format
    if (*pIceServerCount > 0) {
        ice_config.ice_server_count = *pIceServerCount;
        MEMCPY(pIceConfiguration, &ice_config.ice_servers, sizeof(ice_config.ice_servers));
        ESP_LOGI(TAG, "Retrieved %" PRIu32 " ICE servers for bridge forwarding", *pIceServerCount);

        // Log the ICE servers for debugging
        for (int i = 0; i < (int)*pIceServerCount; i++) {
            ESP_LOGI(TAG, "ICE Server %d: %s", i, ice_config.ice_servers[i].urls);
        }
    }

CleanUp:
    if (STATUS_FAILED(retStatus)) {
        ESP_LOGE(TAG, "Failed to get ICE servers: 0x%08" PRIx32, (UINT32) retStatus);
        if (pIceServerCount != NULL) {
            *pIceServerCount = 0;
        }
    }

    LEAVES();
    return retStatus;
}

/********************************************************************************
 *                      Advanced Configuration APIs Implementation               *
 ********************************************************************************/

WEBRTC_STATUS app_webrtc_set_role(webrtc_channel_role_type_t role)
{
    STATUS retStatus = STATUS_SUCCESS;

    CHK(gapp_webrtc_initialized, STATUS_INVALID_OPERATION);
    CHK(gSampleConfiguration != NULL, STATUS_NULL_ARG);

    // Validate role type
    switch (role) {
        case WEBRTC_CHANNEL_ROLE_TYPE_MASTER:
            DLOGI("Setting WebRTC role to: MASTER");
            break;
        case WEBRTC_CHANNEL_ROLE_TYPE_VIEWER:
            DLOGI("Setting WebRTC role to: VIEWER");
            break;
        default:
            DLOGE("Invalid role type: %d", role);
            CHK(FALSE, STATUS_INVALID_ARG);
    }

    // Update the channel role type directly (no conversion needed)
    gSampleConfiguration->channel_role_type = role;

CleanUp:
    return retStatus;
}

WEBRTC_STATUS app_webrtc_set_ice_config(bool trickle_ice, bool use_turn)
{
    STATUS retStatus = STATUS_SUCCESS;

    CHK(gapp_webrtc_initialized, STATUS_INVALID_OPERATION);
    CHK(gSampleConfiguration != NULL, STATUS_NULL_ARG);

    DLOGI("Setting ICE configuration: trickle_ice=%s, use_turn=%s",
          trickle_ice ? "enabled" : "disabled",
          use_turn ? "enabled" : "disabled");

    gSampleConfiguration->trickleIce = trickle_ice;
    gSampleConfiguration->useTurn = use_turn;

CleanUp:
    return retStatus;
}

WEBRTC_STATUS app_webrtc_set_log_level(uint32_t level)
{
    STATUS retStatus = STATUS_SUCCESS;

    CHK(level <= 8, STATUS_INVALID_ARG);  // Valid levels: 0-8

    DLOGI("Setting log level to: %d", level);

    // Directly set the log level using kvs_utils logger
    SET_LOGGER_LOG_LEVEL(level);

    // PROFILE lines print at ESP_LOG_DEBUG under their own tag, so let that tag through
    if (level == LOG_LEVEL_PROFILE) {
        esp_log_level_set(KVS_PROFILE_LOG_TAG, ESP_LOG_DEBUG);
    }

    // Update in sample configuration if it exists
    if (gSampleConfiguration != NULL) {
        gSampleConfiguration->logLevel = level;
    }

CleanUp:
    return retStatus;
}

WEBRTC_STATUS app_webrtc_set_codecs(app_webrtc_rtc_codec_t audio_codec, app_webrtc_rtc_codec_t video_codec)
{
    STATUS retStatus = STATUS_SUCCESS;

    CHK(gapp_webrtc_initialized, STATUS_INVALID_OPERATION);
    CHK(gSampleConfiguration != NULL, STATUS_NULL_ARG);

    DLOGI("Setting codecs: audio=%d, video=%d", audio_codec, video_codec);

    // Validate and set audio codec
    switch (audio_codec) {
        case APP_WEBRTC_CODEC_OPUS:
        case APP_WEBRTC_CODEC_MULAW:
        case APP_WEBRTC_CODEC_ALAW:
            gSampleConfiguration->audioCodec = audio_codec;
            break;
        default:
            DLOGW("Unsupported audio codec: %d, using OPUS", audio_codec);
            gSampleConfiguration->audioCodec = APP_WEBRTC_CODEC_OPUS;
            break;
    }

    // Validate and set video codec
    switch (video_codec) {
        case APP_WEBRTC_CODEC_H264:
        case APP_WEBRTC_CODEC_H265:
        case APP_WEBRTC_CODEC_VP8:
            gSampleConfiguration->videoCodec = video_codec;
            break;
        default:
            DLOGW("Unsupported video codec: %d, using H264", video_codec);
            gSampleConfiguration->videoCodec = APP_WEBRTC_CODEC_H264;
            break;
    }

CleanUp:
    return retStatus;
}

WEBRTC_STATUS app_webrtc_set_media_type(app_webrtc_streaming_media_t media_type)
{
    STATUS retStatus = STATUS_SUCCESS;

    CHK(gapp_webrtc_initialized, STATUS_INVALID_OPERATION);
    CHK(gSampleConfiguration != NULL, STATUS_NULL_ARG);

    DLOGI("Setting media type to: %d", media_type);

    switch (media_type) {
        case APP_WEBRTC_MEDIA_VIDEO:
            gSampleConfiguration->mediaType = APP_WEBRTC_MEDIA_VIDEO;
            break;
        case APP_WEBRTC_MEDIA_AUDIO_VIDEO:
            gSampleConfiguration->mediaType = APP_WEBRTC_MEDIA_AUDIO_VIDEO;
            break;
        default:
            DLOGW("Unsupported media type: %d, using audio+video", media_type);
            gSampleConfiguration->mediaType = APP_WEBRTC_MEDIA_AUDIO_VIDEO;
            break;
    }

CleanUp:
    return retStatus;
}

WEBRTC_STATUS app_webrtc_enable_media_reception(bool enable)
{
    STATUS retStatus = STATUS_SUCCESS;

    CHK(gapp_webrtc_initialized, STATUS_INVALID_OPERATION);
    CHK(gSampleConfiguration != NULL, STATUS_NULL_ARG);

    DLOGI("Setting media reception: %s", enable ? "enabled" : "disabled");
    gSampleConfiguration->receive_media = enable;

CleanUp:
    return retStatus;
}

/**
 * @brief Update ICE servers for the peer connection client
 *
 * This function fetches fresh ICE servers from the signaling client and
 * updates the peer connection client with them using the set_ice_servers interface.
 */
 WEBRTC_STATUS app_webrtc_update_ice_servers(void)
{
    ENTERS();
    WEBRTC_STATUS retStatus = WEBRTC_STATUS_SUCCESS;
    static app_webrtc_ice_servers_payload_t persistent_ice_cfg = {0};
    UINT32 ice_count = 0;

    // Check if we have a valid peer connection client and interface
    CHK(g_kvs_webrtc_client != NULL, STATUS_INVALID_OPERATION);
    CHK(gWebRtcAppConfig.peer_connection_if != NULL, STATUS_INVALID_OPERATION);
    CHK(gWebRtcAppConfig.peer_connection_if->set_ice_servers != NULL, STATUS_NOT_IMPLEMENTED);

    // Get ICE servers from signaling interface if available
    CHK(gWebRtcAppConfig.signaling_client_if != NULL && gSignalingClientData != NULL &&
        gWebRtcAppConfig.signaling_client_if->get_ice_servers != NULL, STATUS_INVALID_OPERATION);

    STATUS ice_status = gWebRtcAppConfig.signaling_client_if->get_ice_servers(
        gSignalingClientData, &ice_count, persistent_ice_cfg.ice_servers);
    CHK(STATUS_SUCCEEDED(ice_status) && ice_count > 0, STATUS_INVALID_OPERATION);

    // Sanitize: keep only entries with non-empty URL
    UINT32 valid = 0;
    for (UINT32 i = 0; i < ice_count; i++) {
        if (persistent_ice_cfg.ice_servers[i].urls[0] != '\0') {
            if (i != valid) {
                MEMCPY(&persistent_ice_cfg.ice_servers[valid], &persistent_ice_cfg.ice_servers[i], SIZEOF(app_webrtc_ice_server_t));
            }
            valid++;
        }
    }

    CHK(valid > 0, STATUS_INVALID_OPERATION);

    // Update ICE servers in the peer connection client
    DLOGI("Progressive ICE: setting %" PRIu32 " fresh ICE servers", valid);
    WEBRTC_STATUS update_status = gWebRtcAppConfig.peer_connection_if->set_ice_servers(
        g_kvs_webrtc_client, persistent_ice_cfg.ice_servers, valid);
    CHK(update_status == WEBRTC_STATUS_SUCCESS, STATUS_INTERNAL_ERROR);

CleanUp:
    if (STATUS_FAILED(retStatus)) {
        ESP_LOGE(TAG, "Failed to update ICE servers: 0x%08" PRIx32, (UINT32) retStatus);
    }
    return retStatus;
}

/**
 * @brief Callback for when new ICE servers become available asynchronously
 *
 * This callback is triggered when TURN servers are fetched in the background
 * and allows the peer connection to update its ICE servers dynamically.
 * This is a key part of the progressive ICE optimization that allows
 * connections to start immediately with STUN and get TURN servers later.
 */
static WEBRTC_STATUS app_webrtc_on_ice_servers_updated(uint64_t customData, uint32_t newServerCount)
{
    UNUSED_PARAM(customData);
    WEBRTC_STATUS retStatus = WEBRTC_STATUS_SUCCESS;

    DLOGI("Progressive ICE: %" PRIu32 " ICE servers available", newServerCount);

    if (newServerCount == 0) {
        ESP_LOGW(TAG, "No new ICE servers available, skipping update");
        return WEBRTC_STATUS_SUCCESS;
    }

    // Update ICE servers for the peer connection client
    retStatus = app_webrtc_update_ice_servers();
    if (retStatus != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGW(TAG, "Progressive ICE update failed: 0x%08" PRIx32, (UINT32) retStatus);
    }

    return retStatus;
}

/**
 * @brief Install the ICE server(s) that signaling handed back for index 0
 *
 * The payload is a heap-allocated array of app_webrtc_ice_server_t.
 * The KVS signaling backend returns exactly one (the region STUN server),
 * but the interface is a vtable so another backend may return more.
 * set_ice_servers() deep-copies them, so the caller still owns and frees ice_data
 * afterwards.
 *
 * @param ice_data Payload from get_ice_server_by_idx()
 * @param ice_len  Payload length in bytes
 * @param context  Description of the calling context (for logging)
 * @return TRUE if the server was installed
 */
static BOOL app_webrtc_apply_immediate_ice_server(uint8_t* ice_data, int ice_len, const char* context)
{
    if (ice_data == NULL || ice_len < (int) SIZEOF(app_webrtc_ice_server_t)) {
        ESP_LOGW(TAG, "Progressive ICE: no usable immediate ICE server for %s (len=%d)", context, ice_len);
        return FALSE;
    }

    if (g_kvs_webrtc_client == NULL || gWebRtcAppConfig.peer_connection_if == NULL ||
        gWebRtcAppConfig.peer_connection_if->set_ice_servers == NULL) {
        ESP_LOGW(TAG, "Progressive ICE: cannot apply immediate ICE server for %s - no peer connection client", context);
        return FALSE;
    }

    uint32_t count = (uint32_t) (ice_len / SIZEOF(app_webrtc_ice_server_t));
    app_webrtc_ice_server_t *pServers = (app_webrtc_ice_server_t *) ice_data;

    DLOGI("Progressive ICE: applying %" PRIu32 " immediate ICE server(s) for %s (first: %s)",
          count, context, pServers[0].urls);

    WEBRTC_STATUS status = gWebRtcAppConfig.peer_connection_if->set_ice_servers(
        g_kvs_webrtc_client, pServers, count);
    if (status != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGW(TAG, "Progressive ICE: failed to apply immediate ICE server for %s: 0x%08" PRIx32,
                 context, (UINT32) status);
        return FALSE;
    }

    return TRUE;
}

/**
 * @brief Trigger progressive ICE server refresh mechanism
 *
 * This helper function eliminates code duplication for the progressive ICE
 * trigger logic used in offer processing, answer processing, and offer creation.
 * Falls back to traditional ICE refresh when progressive mechanism is not available.
 *
 * For split architecture (streaming_only + signaling_only), this provides default
 * STUN servers immediately to start ICE gathering, then triggers async update for
 * full ICE servers (including TURN) from the signaling device.
 *
 * @param context Description of the context (for logging)
 * @param peer_id The remote peer. A local (LAN) peer needs no ICE servers.
 * @param useTurn Whether to prioritize TURN servers
 * @return WEBRTC_STATUS Result of the operation
 */
static WEBRTC_STATUS app_webrtc_trigger_progressive_ice(const char* context, const char *peer_id, bool useTurn)
{
    ESP_LOGD(TAG, "Progressive ICE: Triggering ICE refresh for %s", context);

    /* A LAN session uses host candidates only. The peer connection marks
     * the session as host-only when it creates it, so skip the ICE server
     * fetch, which would wait on the cloud. The shared ICE servers stay as
     * they are for the cloud sessions. */
    if (app_webrtc_is_local_peer(peer_id)) {
        ESP_LOGI(TAG, "Local peer %s: no ICE server fetch for %s", peer_id, context);
        return WEBRTC_STATUS_SUCCESS;
    }

    // Check if signaling interface is available
    if (gWebRtcAppConfig.signaling_client_if == NULL || gSignalingClientData == NULL) {
        ESP_LOGW(TAG, "Progressive ICE: Signaling interface not available for %s", context);
        return WEBRTC_STATUS_INVALID_OPERATION;
    }

    // Check if progressive ICE mechanism is supported (get_ice_server_by_idx available)
    if (gWebRtcAppConfig.signaling_client_if->get_ice_server_by_idx != NULL) {
        // Call with index 0 to get servers immediately and trigger background fetching
        uint8_t *ice_data = NULL;
        int ice_len = 0;
        bool have_more = false;

        WEBRTC_STATUS trigger_status = gWebRtcAppConfig.signaling_client_if->get_ice_server_by_idx(
            gSignalingClientData, 0, useTurn, &ice_data, &ice_len, &have_more);

        if (trigger_status == WEBRTC_STATUS_SUCCESS) {
            DLOGI("Progressive ICE: triggered for %s, have_more=%s", context, have_more ? "true" : "false");
            if (have_more) {
                ESP_LOGD(TAG, "Progressive ICE: TURN servers will be fetched in background");
            }

            /* If signaling returned no data and no more servers, explicitly clear
             * ICE servers on the peer connection client. LAN sessions do not come
             * here: they are host-only per session (see app_webrtc_is_local_peer()). */
            if (ice_data == NULL && !have_more) {
                if (g_kvs_webrtc_client != NULL &&
                    gWebRtcAppConfig.peer_connection_if != NULL &&
                    gWebRtcAppConfig.peer_connection_if->set_ice_servers != NULL) {
                    ESP_LOGI(TAG, "Progressive ICE: Signaling returned no ICE servers — clearing client config");
                    gWebRtcAppConfig.peer_connection_if->set_ice_servers(g_kvs_webrtc_client, NULL, 0);
                }
            } else {
                /* Apply the servers before the caller creates the session.
                 * Only read the cached config synchronously when signaling can promise
                 * the read costs no network I/O. */
                bool cache_usable = false;
                if (gWebRtcAppConfig.signaling_client_if->has_valid_ice_config != NULL &&
                    gWebRtcAppConfig.signaling_client_if->has_valid_ice_config(
                        gSignalingClientData, &cache_usable) != WEBRTC_STATUS_SUCCESS) {
                    cache_usable = false;
                }

                BOOL applied = FALSE;
                if (cache_usable && have_more) {
                    /* The cached ICE config is present and unexpired, so the full set
                     * (STUN + TURN) is available without going on the wire. Install it
                     * synchronously so gathering sees every server. The async apply that
                     * signaling also scheduled will re-install the same set later, which
                     * is harmless. */
                    DLOGI("Progressive ICE: cached ICE config is usable, applying STUN and TURN now for %s", context);
                    if (app_webrtc_update_ice_servers() == WEBRTC_STATUS_SUCCESS) {
                        applied = TRUE;
                    } else {
                        ESP_LOGW(TAG, "Progressive ICE: synchronous apply failed - falling back to the immediate STUN server");
                    }
                }

                if (!applied) {
                    /* No usable cache (or the sync apply failed): the TURN fetch is a
                     * blocking HTTPS call dispatched onto the work queue, so it must
                     * not run inline here. Install the immediate STUN server so that
                     * gathering still produces a reflexive candidate; TURN arrives
                     * later through app_webrtc_on_ice_servers_updated(). */
                    app_webrtc_apply_immediate_ice_server(ice_data, ice_len, context);
                }
            }

            // Free the data if allocated
            if (ice_data != NULL) {
                SAFE_MEMFREE(ice_data);
            }
        } else {
            ESP_LOGW(TAG, "Progressive ICE: Failed to trigger ICE refresh for %s: 0x%08" PRIx32, context, (UINT32) trigger_status);
        }

        return trigger_status;
    } else {
        // Fallback path for interfaces without progressive ICE support (e.g., split architecture)
        ESP_LOGI(TAG, "Progressive ICE not supported for %s - using default STUN + async update strategy", context);

        // Provide default STUN server immediately so ICE gathering can start
        if (g_kvs_webrtc_client != NULL &&
            gWebRtcAppConfig.peer_connection_if != NULL &&
            gWebRtcAppConfig.peer_connection_if->set_ice_servers != NULL) {

            // Create default STUN server configuration
            static app_webrtc_ice_server_t default_ice_servers[1];
            STRNCPY(default_ice_servers[0].urls, APP_WEBRTC_DEFAULT_STUN_SERVER, APP_WEBRTC_MAX_ICE_CONFIG_URI_LEN);
            default_ice_servers[0].urls[APP_WEBRTC_MAX_ICE_CONFIG_URI_LEN] = '\0';
            default_ice_servers[0].username[0] = '\0';
            default_ice_servers[0].credential[0] = '\0';

            ESP_LOGI(TAG, "Setting default STUN server immediately: %s", default_ice_servers[0].urls);
            WEBRTC_STATUS stun_status = gWebRtcAppConfig.peer_connection_if->set_ice_servers(
                g_kvs_webrtc_client, default_ice_servers, 1);

            if (stun_status == WEBRTC_STATUS_SUCCESS) {
                ESP_LOGI(TAG, "Default STUN server set - ICE gathering can start immediately");
            } else {
                ESP_LOGW(TAG, "Failed to set default STUN server: 0x%08" PRIx32, (UINT32) stun_status);
            }
        }

        // Trigger async ICE refresh
        if (gWebRtcAppConfig.signaling_client_if->refresh_ice_configuration != NULL) {
            WEBRTC_STATUS refresh_status = gWebRtcAppConfig.signaling_client_if->refresh_ice_configuration(gSignalingClientData);

            if (refresh_status == WEBRTC_STATUS_SUCCESS) {
                ESP_LOGI(TAG, "Traditional ICE refresh triggered successfully for %s", context);
            } else {
                ESP_LOGW(TAG, "Failed to trigger async ICE refresh: 0x%08" PRIx32, (UINT32) refresh_status);
            }
        } else {
            ESP_LOGI(TAG, "No async ICE refresh mechanism available! Will use default STUN only");
        }

        return WEBRTC_STATUS_SUCCESS;
    }
}

WEBRTC_STATUS app_webrtc_set_data_channel_callbacks(const char *peer_id,
                                                   app_webrtc_rtc_on_open_t onOpen,
                                                   app_webrtc_rtc_on_message_t onMessage,
                                                   uint64_t custom_data)
{
    ENTERS();
    WEBRTC_STATUS retStatus = WEBRTC_STATUS_SUCCESS;
    PAppWebRTCSession pStreamingSession = NULL;
    UINT32 i;
    bool peer_found = FALSE;

    ESP_LOGI(TAG, "Setting data channel callbacks for peer: %s, custom_data: 0x%" PRIx64,
             peer_id ? peer_id : "NULL", (uint64_t)custom_data);

    CHK(peer_id != NULL, STATUS_NULL_ARG);

    // Store the callbacks for future peer connections
    g_early_data_channel_callbacks.callbacks_registered = TRUE;
    g_early_data_channel_callbacks.onOpen = onOpen;
    g_early_data_channel_callbacks.onMessage = onMessage;
    g_early_data_channel_callbacks.custom_data = custom_data;
    ESP_LOGD(TAG, "Stored early data channel callbacks for future peer connections");

    // If gSampleConfiguration is not initialized yet, we'll apply these callbacks when peers connect
    if (gSampleConfiguration == NULL) {
        ESP_LOGD(TAG, "WebRTC not fully initialized yet, callbacks will be applied when peers connect");
        CHK(TRUE, retStatus);
    }

    // Try to find an existing streaming session with the given peer ID
    MUTEX_LOCK(gSampleConfiguration->streamingSessionListReadLock);
    for (i = 0; i < gSampleConfiguration->streamingSessionCount; ++i) {
        if (gSampleConfiguration->webrtcSessionList[i] != NULL &&
            STRCMP(gSampleConfiguration->webrtcSessionList[i]->peerId, peer_id) == 0) {
            pStreamingSession = gSampleConfiguration->webrtcSessionList[i];
            ESP_LOGD(TAG, "Found streaming session for peer: %s at index %" PRIu32, peer_id, i);
            peer_found = TRUE;
            break;
        }
    }
    MUTEX_UNLOCK(gSampleConfiguration->streamingSessionListReadLock);

    // If peer not found, that's okay - we've stored the callbacks for future use
    if (!peer_found) {
        ESP_LOGD(TAG, "No streaming session found for peer: %s, callbacks will be applied when peer connects", peer_id);
        CHK(TRUE, retStatus);
    }

    // If we found a peer, apply the callbacks now
    if (peer_found) {
        // Make sure the peer connection interface is valid
        CHK(gWebRtcAppConfig.peer_connection_if != NULL, STATUS_INVALID_OPERATION);
        CHK(gWebRtcAppConfig.peer_connection_if->set_data_channel_callbacks != NULL, STATUS_NOT_IMPLEMENTED);

        ESP_LOGD(TAG, "Setting data channel callbacks via interface for peer: %s", peer_id);
        ESP_LOGD(TAG, "  - onOpen callback: %p", (void *) onOpen);
        ESP_LOGD(TAG, "  - onMessage callback: %p", (void *) onMessage);
        ESP_LOGD(TAG, "  - interface_session_handle: %p", pStreamingSession->interface_session_handle);

        // Set the callbacks using the peer connection interface
        retStatus = gWebRtcAppConfig.peer_connection_if->set_data_channel_callbacks(
            pStreamingSession->interface_session_handle,
            onOpen,
            onMessage,
            custom_data
        );

        if (STATUS_SUCCEEDED(retStatus)) {
            ESP_LOGD(TAG, "Successfully set data channel callbacks for peer: %s", peer_id);

            // Store the custom data in the streaming session for later use
            pStreamingSession->shutdownCallbackCustomData = custom_data;
            ESP_LOGD(TAG, "Stored custom_data 0x%" PRIx64 " in session", custom_data);
        } else {
            ESP_LOGE(TAG, "Failed to set data channel callbacks via interface: 0x%08" PRIx32, (UINT32) retStatus);
        }
    }

CleanUp:
    if (STATUS_FAILED(retStatus)) {
        ESP_LOGE(TAG, "Failed to set data channel callbacks: 0x%08" PRIx32, (UINT32) retStatus);
    }
    return retStatus;
}

WEBRTC_STATUS app_webrtc_send_data_channel_message(const char *peer_id,
                                                   void *pDataChannel,
                                                   bool isBinary,
                                                   const uint8_t *pMessage,
                                                   uint32_t messageLen)
{
    ENTERS();
    WEBRTC_STATUS retStatus = WEBRTC_STATUS_SUCCESS;
    PAppWebRTCSession pStreamingSession = NULL;
    UINT32 i;

    CHK(peer_id != NULL && pMessage != NULL && messageLen > 0, STATUS_NULL_ARG);
    CHK(gSampleConfiguration != NULL, STATUS_INVALID_OPERATION);

    // Find the streaming session with the given peer ID
    MUTEX_LOCK(gSampleConfiguration->streamingSessionListReadLock);
    for (i = 0; i < gSampleConfiguration->streamingSessionCount; ++i) {
        if (gSampleConfiguration->webrtcSessionList[i] != NULL &&
            STRCMP(gSampleConfiguration->webrtcSessionList[i]->peerId, peer_id) == 0) {
            pStreamingSession = gSampleConfiguration->webrtcSessionList[i];
            ESP_LOGD(TAG, "Found streaming session for peer: %s at index %" PRIu32, peer_id, i);
            break;
        }
    }
    MUTEX_UNLOCK(gSampleConfiguration->streamingSessionListReadLock);

    if (pStreamingSession == NULL) {
        ESP_LOGE(TAG, "No streaming session found for peer: %s", peer_id);
        CHK(FALSE, STATUS_INVALID_ARG);
    }

    // Make sure the peer connection interface is valid
    CHK(gWebRtcAppConfig.peer_connection_if != NULL, STATUS_INVALID_OPERATION);
    CHK(gWebRtcAppConfig.peer_connection_if->send_data_channel_message != NULL, STATUS_NOT_IMPLEMENTED);

    DLOGD("Sending data channel message via interface for peer: %s", peer_id);
    DLOGD("  - interface_session_handle: %p", pStreamingSession->interface_session_handle);
    DLOGD("  - message length: %" PRIu32, messageLen);

    // Send the message using the peer connection interface
    retStatus = gWebRtcAppConfig.peer_connection_if->send_data_channel_message(
        pStreamingSession->interface_session_handle,
        pDataChannel,
        isBinary,
        pMessage,
        messageLen
    );

CleanUp:
    if (STATUS_FAILED(retStatus)) {
        ESP_LOGE(TAG, "Failed to send data channel message: 0x%08" PRIx32, (UINT32) retStatus);
    }
    return retStatus;
}
