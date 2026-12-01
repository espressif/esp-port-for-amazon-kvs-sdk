/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_CLASS "SignalingESP"

#include <com/amazonaws/kinesis/video/webrtcclient/Include.h>
#include "Signaling_esp.h"
#include "LwsApiCalls.h"
#include "ChannelInfo.h"
#include "Signaling/FileCache.h"
#include "StateMachine.h"
#include "flash_wrapper.h"
#include "esp_work_queue.h"

/* Guards iceConfigs and iceConfigCount of every client. The ICE refresh task rewrites them, and
 * sessions read them on other tasks. Held only to parse, copy or encode the config, never across
 * a network call. Created with the first client and never freed. */
static MUTEX s_iceConfigLock = INVALID_MUTEX_VALUE;

/* NVS-based caching configuration */
#define SIGNALING_NVS_NAMESPACE      "kvs_signaling"
#define SIGNALING_CACHE_VERSION      "v1"   // 2 chars for future compatibility
#define MAX_NVS_KEY_LEN              16     // NVS key limit: 15 chars + NULL terminator

/* Deadline for a whole fetch or connect, from the current state up to READY or
 * CONNECTED. The SDK's 15 s fits a desktop; on an ESP32-C6 each HTTPS call
 * takes 3-7 s, so endpoint + ICE config + WebSocket after a reconnect often
 * runs past it. */
#define ESP_SIGNALING_CONNECT_SYNC_TIMEOUT (30 * HUNDREDS_OF_NANOS_IN_A_SECOND)
// How long a free waits for queued message jobs, as kvs_signaling's own drain does
#define ESP_SIGNALING_FREE_DRAIN_TIMEOUT_MS 2000

/* THREAD_SLEEP_UNTIL() that ends early once the client is shutting down. A
 * state's retry backoff can reach 10 s, and a terminate during an outage
 * should not sit it out. */
VOID signalingSleepUntilUnlessShutdown(PSignalingClient pSignalingClient, UINT64 time)
{
    UINT64 now;

    while (!ATOMIC_LOAD_BOOL(&pSignalingClient->shutdown) && (now = GETTIME()) < time) {
        THREAD_SLEEP(MIN(time - now, 100 * HUNDREDS_OF_NANOS_IN_A_MILLISECOND));
    }
}

/**
 * @brief Generate NVS key for signaling cache entry
 *
 * Creates a compact key within NVS 15-character limit using version + role + hash
 * Key format: <version><role><hash> (e.g., "v1Md160527d")
 *
 * @param channelName Channel name
 * @param region AWS region
 * @param role Channel role type
 * @param key Output buffer for NVS key (must be >= MAX_NVS_KEY_LEN)
 * @param keySize Size of output buffer
 * @return STATUS_SUCCESS on success
 */
static STATUS generateSignalingCacheNvsKey(PCHAR channelName, PCHAR region, SIGNALING_CHANNEL_ROLE_TYPE role,
                                           PCHAR key, UINT32 keySize)
{
    STATUS retStatus = STATUS_SUCCESS;
    CHAR roleChar;
    CHAR combinedInput[256];
    UINT32 combinedHash;
    UINT32 keyLen;

    CHK(channelName != NULL && region != NULL && key != NULL, STATUS_NULL_ARG);
    CHK(keySize >= MAX_NVS_KEY_LEN, STATUS_INVALID_ARG);

    // Convert role to single character
    roleChar = (role == SIGNALING_CHANNEL_ROLE_TYPE_MASTER) ? 'M' : 'V';

    // Create combined input string for hashing: "channel_name|region"
    keyLen = SNPRINTF(combinedInput, SIZEOF(combinedInput), "%s|%s", channelName, region);
    CHK(keyLen < SIZEOF(combinedInput), STATUS_INVALID_ARG);

    // Generate hash of combined channel+region
    combinedHash = COMPUTE_CRC32((PBYTE)combinedInput, (UINT32)STRLEN(combinedInput));

    // Create efficient key: <version><role><hash> (e.g., "v1Md160527d" = 11 chars)
    // No leading zeros needed - CRC32 is naturally 8 hex chars
    keyLen = SNPRINTF(key, keySize, "%s%c%08" PRIx32, SIGNALING_CACHE_VERSION, roleChar, combinedHash);
    CHK(keyLen < keySize && keyLen <= 15, STATUS_INVALID_ARG);

    DLOGI("Generated NVS key: '%s' (len=%d) for channel='%s', region='%s', role=%c, hash=0x%08" PRIx32,
           key, keyLen, channelName, region, roleChar, combinedHash);

CleanUp:
    return retStatus;
}

/**
 * @brief Load signaling cache from NVS storage
 *
 * @param channelName Channel name
 * @param region AWS region
 * @param role Channel role type
 * @param pFileCacheEntry Output cache entry
 * @param pCacheFound Set to TRUE if cache was found
 * @return STATUS_SUCCESS on success
 */
static STATUS signalingCacheLoadFromNvs(PCHAR channelName, PCHAR region, SIGNALING_CHANNEL_ROLE_TYPE role,
                                        PSignalingFileCacheEntry pFileCacheEntry, PBOOL pCacheFound)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    CHAR nvsKey[MAX_NVS_KEY_LEN];
    esp_err_t espRet;
    bool exists = false;
    size_t entrySize = sizeof(SignalingFileCacheEntry);

    CHK(channelName != NULL && region != NULL && pFileCacheEntry != NULL && pCacheFound != NULL, STATUS_NULL_ARG);

    *pCacheFound = FALSE;

    // Generate NVS key for this cache entry
    CHK_STATUS(generateSignalingCacheNvsKey(channelName, region, role, nvsKey, SIZEOF(nvsKey)));

    DLOGI("Loading signaling cache from NVS: namespace=%s, key=%s (channel='%s', region='%s', role=%d)",
           SIGNALING_NVS_NAMESPACE, nvsKey, channelName, region, role);

    // Check if cache entry exists using direct NVS API
    espRet = flash_wrapper_nvs_exists(SIGNALING_NVS_NAMESPACE, nvsKey, &exists);
    CHK(espRet == ESP_OK, STATUS_INTERNAL_ERROR);

    if (!exists) {
        DLOGI("Signaling cache not found in NVS");
        CHK(FALSE, STATUS_SUCCESS); // Not an error, just no cache
    }

        // Load cache entry from NVS using direct API
    espRet = flash_wrapper_nvs_read(SIGNALING_NVS_NAMESPACE, nvsKey, NVS_TYPE_BLOB,
                                    pFileCacheEntry, &entrySize);
    CHK(espRet == ESP_OK, STATUS_INTERNAL_ERROR);

    *pCacheFound = TRUE;
    DLOGI("Successfully loaded signaling cache from NVS: channel=%s, region=%s, role=%d",
           channelName, region, role);

CleanUp:
    if (STATUS_FAILED(retStatus)) {
        DLOGE("Failed to load signaling cache from NVS: 0x%08x", retStatus);
    }

    LEAVES();
    return retStatus;
}

/**
 * @brief Delete signaling cache from NVS storage
 *
 * @param channelName Channel name
 * @param region AWS region
 * @param role Channel role type
 * @return STATUS_SUCCESS on success
 */
static STATUS signalingCacheDeleteFromNvs(PCHAR channelName, PCHAR region, SIGNALING_CHANNEL_ROLE_TYPE role)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    CHAR nvsKey[MAX_NVS_KEY_LEN];
    esp_err_t espRet;

    CHK(channelName != NULL && region != NULL, STATUS_NULL_ARG);

    // Generate NVS key for this cache entry
    CHK_STATUS(generateSignalingCacheNvsKey(channelName, region, role, nvsKey, SIZEOF(nvsKey)));

    DLOGI("Deleting signaling cache from NVS: namespace=%s, key=%s (channel='%s', region='%s', role=%d)",
          SIGNALING_NVS_NAMESPACE, nvsKey, channelName, region, role);

    // Erase cache entry from NVS using direct API
    espRet = flash_wrapper_nvs_erase(SIGNALING_NVS_NAMESPACE, nvsKey);
    if (espRet == ESP_OK) {
        DLOGI("Successfully deleted signaling cache from NVS: channel=%s, region=%s, role=%d",
              channelName, region, role);
    } else if (espRet == ESP_ERR_NVS_NOT_FOUND) {
        DLOGI("Cache entry not found in NVS (already deleted or never existed)");
        // Not an error - cache might not exist
    } else {
        DLOGW("Failed to delete signaling cache from NVS: esp_err=0x%x", espRet);
        // Don't fail - cache deletion is best effort
    }

CleanUp:
    LEAVES();
    return retStatus;
}

/**
 * @brief Save signaling cache to NVS storage
 *
 * @param pFileCacheEntry Cache entry to save
 * @return STATUS_SUCCESS on success
 */
static STATUS signalingCacheSaveToNvs(PSignalingFileCacheEntry pFileCacheEntry)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    CHAR nvsKey[MAX_NVS_KEY_LEN];
    esp_err_t espRet;
    size_t entrySize = sizeof(SignalingFileCacheEntry);

    CHK(pFileCacheEntry != NULL, STATUS_NULL_ARG);

    // Generate NVS key for this cache entry
    CHK_STATUS(generateSignalingCacheNvsKey(pFileCacheEntry->channelName, pFileCacheEntry->region,
                                            pFileCacheEntry->role, nvsKey, SIZEOF(nvsKey)));

    DLOGI("Saving signaling cache to NVS: namespace=%s, key=%s (channel='%s', region='%s', role=%d)",
             SIGNALING_NVS_NAMESPACE, nvsKey, pFileCacheEntry->channelName, pFileCacheEntry->region, pFileCacheEntry->role);

        // Save cache entry to NVS using direct API
    espRet = flash_wrapper_nvs_write(SIGNALING_NVS_NAMESPACE, nvsKey, NVS_TYPE_BLOB,
                                     pFileCacheEntry, entrySize);
    CHK(espRet == ESP_OK, STATUS_INTERNAL_ERROR);

    DLOGI("Successfully saved signaling cache to NVS: channel=%s, region=%s, role=%d",
             pFileCacheEntry->channelName, pFileCacheEntry->region, pFileCacheEntry->role);

CleanUp:
    if (STATUS_FAILED(retStatus)) {
        DLOGE("Failed to save signaling cache to NVS: 0x%08x", retStatus);
    }

    LEAVES();
    return retStatus;
}

extern StateMachineState SIGNALING_STATE_MACHINE_STATES[];
extern UINT32 SIGNALING_STATE_MACHINE_STATE_COUNT;

// Forward declarations for ESP implementation
STATUS describeChannelEsp(PSignalingClient pSignalingClient, UINT64 time);
STATUS createChannelEsp(PSignalingClient pSignalingClient, UINT64 time);
STATUS getChannelEndpointEsp(PSignalingClient pSignalingClient, UINT64 time);
STATUS getIceConfigEsp(PSignalingClient pSignalingClient, UINT64 time);
STATUS deleteChannelEsp(PSignalingClient pSignalingClient, UINT64 time);
STATUS joinStorageSessionEsp(PSignalingClient pSignalingClient, UINT64 time);
STATUS describeMediaStorageConfEsp(PSignalingClient pSignalingClient, UINT64 time);
STATUS connectSignalingChannelEsp(PSignalingClient pSignalingClient, UINT64 time);
STATUS sendEspSignalingMessage(PSignalingClient pSignalingClient, PSignalingMessage pSignalingMessage);
STATUS terminateConnectionWithStatusEsp(PSignalingClient pSignalingClient, SERVICE_CALL_RESULT serviceCallResult);

STATUS createSignalingSync(PSignalingClientInfoInternal pClientInfo, PChannelInfo pChannelInfo, PSignalingClientCallbacks pCallbacks,
                           PAwsCredentialProvider pCredentialProvider, PSignalingClient* ppSignalingClient)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    PSignalingClient pSignalingClient = NULL;
    // PCHAR userLogLevelStr = NULL;
    // UINT32 userLogLevel;
    PStateMachineState pStateMachineState;
    BOOL cacheFound = FALSE;
    PSignalingFileCacheEntry pFileCacheEntry = NULL;

    CHK(pClientInfo != NULL && pChannelInfo != NULL && pCallbacks != NULL && pCredentialProvider != NULL && ppSignalingClient != NULL,
        STATUS_NULL_ARG);
    CHK(pChannelInfo->version <= CHANNEL_INFO_CURRENT_VERSION, STATUS_SIGNALING_INVALID_CHANNEL_INFO_VERSION);
    CHK(NULL != (pFileCacheEntry = (PSignalingFileCacheEntry) MEMCALLOC(1, SIZEOF(SignalingFileCacheEntry))), STATUS_NOT_ENOUGH_MEMORY);

    // Allocate enough storage
    CHK(NULL != (pSignalingClient = (PSignalingClient) MEMCALLOC(1, SIZEOF(SignalingClient))), STATUS_NOT_ENOUGH_MEMORY);

    // Initialize the listener and restart thread trackers
    CHK_STATUS(initializeThreadTracker(&pSignalingClient->listenerTracker));
    CHK_STATUS(initializeThreadTracker(&pSignalingClient->reconnecterTracker));

    // Validate and store the input
    CHK_STATUS(createValidateChannelInfo(pChannelInfo, &pSignalingClient->pChannelInfo));
    CHK_STATUS(validateSignalingCallbacks(pSignalingClient, pCallbacks));
    CHK_STATUS(validateSignalingClientInfo(pSignalingClient, pClientInfo));
    pSignalingClient->version = SIGNALING_CLIENT_CURRENT_VERSION;
    // Set invalid call times
    pSignalingClient->describeTime = INVALID_TIMESTAMP_VALUE;
    pSignalingClient->createTime = INVALID_TIMESTAMP_VALUE;
    pSignalingClient->getEndpointTime = INVALID_TIMESTAMP_VALUE;
    pSignalingClient->getIceConfigTime = INVALID_TIMESTAMP_VALUE;
    pSignalingClient->deleteTime = INVALID_TIMESTAMP_VALUE;
    pSignalingClient->connectTime = INVALID_TIMESTAMP_VALUE;
    pSignalingClient->describeMediaTime = INVALID_TIMESTAMP_VALUE;
    pSignalingClient->joinSessionTime = INVALID_TIMESTAMP_VALUE;
    pSignalingClient->offerReceivedTime = INVALID_TIMESTAMP_VALUE;
    pSignalingClient->offerSentTime = INVALID_TIMESTAMP_VALUE;

    if (pSignalingClient->pChannelInfo->cachingPolicy == SIGNALING_API_CALL_CACHE_TYPE_FILE) {
        // Use NVS-based caching instead of file-based caching for ESP platform
        if (STATUS_FAILED(signalingCacheLoadFromNvs(pSignalingClient->pChannelInfo->pChannelName, pSignalingClient->pChannelInfo->pRegion,
                                                    pSignalingClient->pChannelInfo->channelRoleType, pFileCacheEntry, &cacheFound))) {
            DLOGW("Failed to load signaling cache from NVS");
        } else if (cacheFound) {
            STRCPY(pSignalingClient->channelDescription.channelName, pFileCacheEntry->channelName);
            STRCPY(pSignalingClient->channelDescription.channelArn, pFileCacheEntry->channelArn);
            STRCPY(pSignalingClient->mediaStorageConfig.storageStreamArn, pFileCacheEntry->storageStreamArn);
            // If client channel info has explicitly set use media storage to false, we need to set this to false even if the cache says the signaling
            // channel has media enabled
            pSignalingClient->mediaStorageConfig.storageStatus =
                (pSignalingClient->pChannelInfo->useMediaStorage && (STRNCMP(pFileCacheEntry->storageEnabled, "1", 1) == 0)) ? TRUE : FALSE;
            STRCPY(pSignalingClient->channelEndpointHttps, pFileCacheEntry->httpsEndpoint);
            STRCPY(pSignalingClient->channelEndpointWss, pFileCacheEntry->wssEndpoint);
            STRCPY(pSignalingClient->channelEndpointWebrtc, pFileCacheEntry->webrtcEndpoint);
            pSignalingClient->describeTime = pFileCacheEntry->creationTsEpochSeconds * HUNDREDS_OF_NANOS_IN_A_SECOND;
            pSignalingClient->describeMediaTime = pFileCacheEntry->creationTsEpochSeconds * HUNDREDS_OF_NANOS_IN_A_SECOND;
            pSignalingClient->getEndpointTime = pFileCacheEntry->creationTsEpochSeconds * HUNDREDS_OF_NANOS_IN_A_SECOND;
        }
    }

    // Store the credential provider
    pSignalingClient->pCredentialProvider = pCredentialProvider;

    CHK_STATUS(configureRetryStrategyForSignalingStateMachine(pSignalingClient));

    // Create the state machine
    CHK_STATUS(createStateMachineWithName(SIGNALING_STATE_MACHINE_STATES, SIGNALING_STATE_MACHINE_STATE_COUNT,
                                          CUSTOM_DATA_FROM_SIGNALING_CLIENT(pSignalingClient), signalingGetCurrentTime,
                                          CUSTOM_DATA_FROM_SIGNALING_CLIENT(pSignalingClient), SIGNALING_STATE_MACHINE_NAME,
                                          &pSignalingClient->pStateMachine));

    // Initialize ESP WebSocket implementation
    // We're not using LWS-specific structures anymore
    pSignalingClient->currentWsi[PROTOCOL_INDEX_HTTPS] = NULL;
    pSignalingClient->currentWsi[PROTOCOL_INDEX_WSS] = NULL;

    ATOMIC_STORE_BOOL(&pSignalingClient->clientReady, FALSE);
    ATOMIC_STORE_BOOL(&pSignalingClient->shutdown, FALSE);
    ATOMIC_STORE_BOOL(&pSignalingClient->connected, FALSE);
    ATOMIC_STORE_BOOL(&pSignalingClient->deleting, FALSE);
    ATOMIC_STORE_BOOL(&pSignalingClient->deleted, FALSE);
    ATOMIC_STORE_BOOL(&pSignalingClient->serviceLockContention, FALSE);

    // Create the sync primitives
    pSignalingClient->connectedCvar = CVAR_CREATE();
    CHK(IS_VALID_CVAR_VALUE(pSignalingClient->connectedCvar), STATUS_INVALID_OPERATION);
    pSignalingClient->connectedLock = MUTEX_CREATE(FALSE);
    CHK(IS_VALID_MUTEX_VALUE(pSignalingClient->connectedLock), STATUS_INVALID_OPERATION);
    pSignalingClient->sendCvar = CVAR_CREATE();
    CHK(IS_VALID_CVAR_VALUE(pSignalingClient->sendCvar), STATUS_INVALID_OPERATION);
    pSignalingClient->sendLock = MUTEX_CREATE(FALSE);
    CHK(IS_VALID_MUTEX_VALUE(pSignalingClient->sendLock), STATUS_INVALID_OPERATION);
    pSignalingClient->receiveCvar = CVAR_CREATE();
    CHK(IS_VALID_CVAR_VALUE(pSignalingClient->receiveCvar), STATUS_INVALID_OPERATION);
    pSignalingClient->receiveLock = MUTEX_CREATE(FALSE);
    CHK(IS_VALID_MUTEX_VALUE(pSignalingClient->receiveLock), STATUS_INVALID_OPERATION);
    pSignalingClient->jssWaitCvar = CVAR_CREATE();
    CHK(IS_VALID_CVAR_VALUE(pSignalingClient->jssWaitCvar), STATUS_INVALID_OPERATION);
    pSignalingClient->jssWaitLock = MUTEX_CREATE(FALSE);
    CHK(IS_VALID_MUTEX_VALUE(pSignalingClient->jssWaitLock), STATUS_INVALID_OPERATION);
    pSignalingClient->offerSendReceiveTimeLock = MUTEX_CREATE(FALSE);
    CHK(IS_VALID_MUTEX_VALUE(pSignalingClient->offerSendReceiveTimeLock), STATUS_INVALID_OPERATION);

    pSignalingClient->stateLock = MUTEX_CREATE(TRUE);
    CHK(IS_VALID_MUTEX_VALUE(pSignalingClient->stateLock), STATUS_INVALID_OPERATION);

    if (!IS_VALID_MUTEX_VALUE(s_iceConfigLock)) {
        s_iceConfigLock = MUTEX_CREATE(FALSE);
        CHK(IS_VALID_MUTEX_VALUE(s_iceConfigLock), STATUS_INVALID_OPERATION);
    }

    pSignalingClient->messageQueueLock = MUTEX_CREATE(TRUE);
    CHK(IS_VALID_MUTEX_VALUE(pSignalingClient->messageQueueLock), STATUS_INVALID_OPERATION);

    pSignalingClient->lwsServiceLock = MUTEX_CREATE(TRUE);
    CHK(IS_VALID_MUTEX_VALUE(pSignalingClient->lwsServiceLock), STATUS_INVALID_OPERATION);

    pSignalingClient->lwsSerializerLock = MUTEX_CREATE(TRUE);
    CHK(IS_VALID_MUTEX_VALUE(pSignalingClient->lwsSerializerLock), STATUS_INVALID_OPERATION);

    pSignalingClient->diagnosticsLock = MUTEX_CREATE(TRUE);
    CHK(IS_VALID_MUTEX_VALUE(pSignalingClient->diagnosticsLock), STATUS_INVALID_OPERATION);

    // Create the ongoing message list
    CHK_STATUS(stackQueueCreate(&pSignalingClient->pMessageQueue));

    // Initialize ESP WebSocket client context (specific to ESP implementation)
    // This is placeholder to indicate we would set up ESP WebSocket here
    // Actual initialization happens when connecting

    // Initializing the diagnostics mostly is taken care of by zero-mem in MEMCALLOC
    pSignalingClient->diagnostics.createTime = SIGNALING_GET_CURRENT_TIME(pSignalingClient);
    CHK_STATUS(hashTableCreateWithParams(SIGNALING_CLOCKSKEW_HASH_TABLE_BUCKET_COUNT, SIGNALING_CLOCKSKEW_HASH_TABLE_BUCKET_LENGTH,
                                         &pSignalingClient->diagnostics.pEndpointToClockSkewHashMap));

    // At this point we have constructed the main object and we can assign to the returned pointer
    *ppSignalingClient = pSignalingClient;

    // Notify of the state change initially as the state machinery is already in the NEW state
    if (pSignalingClient->signalingClientCallbacks.stateChangeFn != NULL) {
        CHK_STATUS(getStateMachineCurrentState(pSignalingClient->pStateMachine, &pStateMachineState));
        CHK_STATUS(pSignalingClient->signalingClientCallbacks.stateChangeFn(pSignalingClient->signalingClientCallbacks.customData,
                                                                            getSignalingStateFromStateMachineState(pStateMachineState->state)));
    }

    // Do not force ice config state
    ATOMIC_STORE_BOOL(&pSignalingClient->refreshIceConfig, FALSE);

    // We do not cache token in file system, so we will always have to retrieve one after creating the client.
    CHK_STATUS(signalingStateMachineIterator(pSignalingClient, pSignalingClient->diagnostics.createTime + SIGNALING_CONNECT_STATE_TIMEOUT,
                                             SIGNALING_STATE_GET_TOKEN));

CleanUp:
    if (pClientInfo != NULL && pSignalingClient != NULL) {
        pClientInfo->signalingClientInfo.stateMachineRetryCountReadOnly = pSignalingClient->diagnostics.stateMachineRetryCount;
    }
    CHK_LOG_ERR(retStatus);

    if (STATUS_FAILED(retStatus)) {
        freeSignaling(&pSignalingClient);
    }

    if (ppSignalingClient != NULL) {
        *ppSignalingClient = pSignalingClient;
    }
    SAFE_MEMFREE(pFileCacheEntry);
    LEAVES();
    return retStatus;
}

STATUS freeSignaling(PSignalingClient* ppSignalingClient)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    PSignalingClient pSignalingClient;

    CHK(ppSignalingClient != NULL, STATUS_NULL_ARG);

    pSignalingClient = *ppSignalingClient;
    CHK(pSignalingClient != NULL, retStatus);

    // As upstream (#2401): from one of the client's own tasks this would stop and destroy the
    // websocket client from inside its event handler, or drain the work queue from its worker
    CHK_ERR(!isEspSignalingTask(pSignalingClient), STATUS_SIGNALING_FREE_FROM_CALLBACK,
            "freeSignalingClient() called from a signaling callback; free the client from another task");

    ATOMIC_STORE_BOOL(&pSignalingClient->shutdown, TRUE);

    // The client is still whole, and its handle valid, if this fails: a message job is stuck
    CHK_STATUS(terminateOngoingOperations(pSignalingClient, TRUE));

    // Free ESP WebSocket client if exists
    // Instead of lws_context_destroy, we'll use ESP WebSocket cleanup
    // This is a placeholder - the actual implementation would be in LwsApiCallsESP.c
    if (pSignalingClient->pWebsocketContext != NULL) {
        MUTEX_LOCK(pSignalingClient->lwsServiceLock);
        // Cleanup ESP WebSocket here (handled in LwsApiCallsESP.c)
        // The cleanup function would be called here
        pSignalingClient->pWebsocketContext = NULL;
        MUTEX_UNLOCK(pSignalingClient->lwsServiceLock);
    }

    // A fetch or connect woken by terminateLwsListenerLoop() may still be unwinding in the state
    // machine iterator, which holds stateLock: let it out before the state machine goes
    if (IS_VALID_MUTEX_VALUE(pSignalingClient->stateLock)) {
        MUTEX_LOCK(pSignalingClient->stateLock);
        MUTEX_UNLOCK(pSignalingClient->stateLock);
    }

    freeStateMachine(pSignalingClient->pStateMachine);

    freeClientRetryStrategy(pSignalingClient);

    freeChannelInfo(&pSignalingClient->pChannelInfo);

    stackQueueFree(pSignalingClient->pMessageQueue);

    hashTableFree(pSignalingClient->diagnostics.pEndpointToClockSkewHashMap);

    if (IS_VALID_MUTEX_VALUE(pSignalingClient->connectedLock)) {
        MUTEX_FREE(pSignalingClient->connectedLock);
    }

    if (IS_VALID_CVAR_VALUE(pSignalingClient->connectedCvar)) {
        CVAR_FREE(pSignalingClient->connectedCvar);
    }

    if (IS_VALID_MUTEX_VALUE(pSignalingClient->sendLock)) {
        MUTEX_FREE(pSignalingClient->sendLock);
    }

    if (IS_VALID_CVAR_VALUE(pSignalingClient->sendCvar)) {
        CVAR_FREE(pSignalingClient->sendCvar);
    }

    if (IS_VALID_MUTEX_VALUE(pSignalingClient->receiveLock)) {
        MUTEX_FREE(pSignalingClient->receiveLock);
    }

    if (IS_VALID_CVAR_VALUE(pSignalingClient->receiveCvar)) {
        CVAR_FREE(pSignalingClient->receiveCvar);
    }

    if (IS_VALID_MUTEX_VALUE(pSignalingClient->jssWaitLock)) {
        MUTEX_FREE(pSignalingClient->jssWaitLock);
    }

    if (IS_VALID_CVAR_VALUE(pSignalingClient->jssWaitCvar)) {
        CVAR_FREE(pSignalingClient->jssWaitCvar);
    }

    if (IS_VALID_MUTEX_VALUE(pSignalingClient->stateLock)) {
        MUTEX_FREE(pSignalingClient->stateLock);
    }

    if (IS_VALID_MUTEX_VALUE(pSignalingClient->messageQueueLock)) {
        MUTEX_FREE(pSignalingClient->messageQueueLock);
    }

    if (IS_VALID_MUTEX_VALUE(pSignalingClient->lwsServiceLock)) {
        MUTEX_FREE(pSignalingClient->lwsServiceLock);
    }

    if (IS_VALID_MUTEX_VALUE(pSignalingClient->lwsSerializerLock)) {
        MUTEX_FREE(pSignalingClient->lwsSerializerLock);
    }

    if (IS_VALID_MUTEX_VALUE(pSignalingClient->diagnosticsLock)) {
        MUTEX_FREE(pSignalingClient->diagnosticsLock);
    }

    if (IS_VALID_MUTEX_VALUE(pSignalingClient->offerSendReceiveTimeLock)) {
        MUTEX_FREE(pSignalingClient->offerSendReceiveTimeLock);
    }

    uninitializeThreadTracker(&pSignalingClient->reconnecterTracker);
    uninitializeThreadTracker(&pSignalingClient->listenerTracker);

    MEMFREE(pSignalingClient);

    *ppSignalingClient = NULL;

CleanUp:

    LEAVES();
    return retStatus;
}

STATUS setupDefaultRetryStrategyForSignalingStateMachine(PSignalingClient pSignalingClient)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    PKvsRetryStrategyCallbacks pKvsRetryStrategyCallbacks = &(pSignalingClient->clientInfo.signalingStateMachineRetryStrategyCallbacks);

    // Use default as exponential backoff wait
    pKvsRetryStrategyCallbacks->createRetryStrategyFn = exponentialBackoffRetryStrategyCreate;
    pKvsRetryStrategyCallbacks->freeRetryStrategyFn = exponentialBackoffRetryStrategyFree;
    pKvsRetryStrategyCallbacks->executeRetryStrategyFn = getExponentialBackoffRetryStrategyWaitTime;
    pKvsRetryStrategyCallbacks->getCurrentRetryAttemptNumberFn = getExponentialBackoffRetryCount;

    // Use a default exponential backoff config for state machine level retries
    pSignalingClient->clientInfo.signalingStateMachineRetryStrategy.pRetryStrategyConfig =
        (PRetryStrategyConfig) &DEFAULT_SIGNALING_STATE_MACHINE_EXPONENTIAL_BACKOFF_RETRY_CONFIGURATION;

    LEAVES();
    return retStatus;
}

STATUS configureRetryStrategyForSignalingStateMachine(PSignalingClient pSignalingClient)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    PKvsRetryStrategyCallbacks pKvsRetryStrategyCallbacks = NULL;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);
    pKvsRetryStrategyCallbacks = &(pSignalingClient->clientInfo.signalingStateMachineRetryStrategyCallbacks);

    // If the callbacks for retry strategy are already set, then use that otherwise
    // build the client with a default retry strategy.
    if (pKvsRetryStrategyCallbacks->createRetryStrategyFn == NULL || pKvsRetryStrategyCallbacks->freeRetryStrategyFn == NULL ||
        pKvsRetryStrategyCallbacks->executeRetryStrategyFn == NULL || pKvsRetryStrategyCallbacks->getCurrentRetryAttemptNumberFn == NULL) {
        CHK_STATUS(setupDefaultRetryStrategyForSignalingStateMachine(pSignalingClient));
    }

    CHK_STATUS(pKvsRetryStrategyCallbacks->createRetryStrategyFn(&(pSignalingClient->clientInfo.signalingStateMachineRetryStrategy)));

CleanUp:

    LEAVES();
    return retStatus;
}

STATUS freeClientRetryStrategy(PSignalingClient pSignalingClient)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    PKvsRetryStrategyCallbacks pKvsRetryStrategyCallbacks = NULL;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    pKvsRetryStrategyCallbacks = &(pSignalingClient->clientInfo.signalingStateMachineRetryStrategyCallbacks);
    CHK(pKvsRetryStrategyCallbacks->freeRetryStrategyFn != NULL, STATUS_SUCCESS);

    CHK_STATUS(pKvsRetryStrategyCallbacks->freeRetryStrategyFn(&(pSignalingClient->clientInfo.signalingStateMachineRetryStrategy)));

CleanUp:

    LEAVES();
    return retStatus;
}

/* waitForAllThreads is TRUE only from freeSignaling() (see Signaling.h). It
 * adds the bounded drain of queued message jobs. Every caller gets the bounded
 * wait for the reconnect thread, so a caller that is itself that thread still
 * returns. */
STATUS terminateOngoingOperations(PSignalingClient pSignalingClient, BOOL waitForAllThreads)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    // Terminate the listener thread if alive
    terminateLwsListenerLoop(pSignalingClient);

    // Await for the reconnect thread to exit
    if (STATUS_FAILED(awaitForThreadTermination(&pSignalingClient->reconnecterTracker, SIGNALING_CLIENT_SHUTDOWN_TIMEOUT))) {
        DLOGW("Reconnect thread still alive after %" PRIu64 " s; continuing",
              (UINT64) (SIGNALING_CLIENT_SHUTDOWN_TIMEOUT / HUNDREDS_OF_NANOS_IN_A_SECOND));
    }

    if (waitForAllThreads) {
        // The websocket is stopped, so no message job can be queued any more; let the queued
        // ones run, since they read the client. The ESP counterpart of upstream counting its
        // receive workers. Not running is fine: nothing is queued then. Anything else (a
        // timeout, no memory for the barrier) has not waited for the jobs.
        esp_err_t drained = esp_work_queue_sync(ESP_SIGNALING_FREE_DRAIN_TIMEOUT_MS);
        CHK_ERR(drained == ESP_OK || drained == ESP_ERR_INVALID_STATE, STATUS_OPERATION_TIMED_OUT,
                "Signaling message jobs not drained (%s); not freeing the client under them", esp_err_to_name(drained));
    }

CleanUp:

    CHK_LOG_ERR(retStatus);

    LEAVES();
    return retStatus;
}

STATUS signalingSendMessageSync(PSignalingClient pSignalingClient, PSignalingMessage pSignalingMessage)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    BOOL removeFromList = FALSE;

    CHK(pSignalingClient != NULL && pSignalingMessage != NULL, STATUS_NULL_ARG);
    CHK(pSignalingMessage->peerClientId != NULL && pSignalingMessage->payload != NULL, STATUS_INVALID_ARG);
    CHK(pSignalingMessage->version <= SIGNALING_MESSAGE_CURRENT_VERSION, STATUS_SIGNALING_INVALID_SIGNALING_MESSAGE_VERSION);

    // Store the signaling message
    CHK_STATUS(signalingStoreOngoingMessage(pSignalingClient, pSignalingMessage));
    removeFromList = TRUE;

    // Perform the call - use ESP implementation instead of LWS
    CHK_STATUS(sendEspSignalingMessage(pSignalingClient, pSignalingMessage));

    MUTEX_LOCK(pSignalingClient->offerSendReceiveTimeLock);
    if (pSignalingMessage->messageType == SIGNALING_MESSAGE_TYPE_OFFER) {
        pSignalingClient->offerSentTime = GETTIME();
    } else if (pSignalingMessage->messageType == SIGNALING_MESSAGE_TYPE_ANSWER) {
        PROFILE_WITH_START_END_TIME_OBJ(pSignalingClient->offerReceivedTime, pSignalingClient->answerTime,
                                        pSignalingClient->diagnostics.offerToAnswerTime, "Offer Received to Answer Sent time");
    }
    MUTEX_UNLOCK(pSignalingClient->offerSendReceiveTimeLock);
    // Update the internal diagnostics only after successfully sending
    ATOMIC_INCREMENT(&pSignalingClient->diagnostics.numberOfMessagesSent);

CleanUp:

    CHK_LOG_ERR(retStatus);

    // Remove from the list if previously added
    if (removeFromList) {
        signalingRemoveOngoingMessage(pSignalingClient, pSignalingMessage->correlationId);
    }

    LEAVES();
    return retStatus;
}

STATUS signalingGetIceConfigInfoCount(PSignalingClient pSignalingClient, PUINT32 pIceConfigCount)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(pSignalingClient != NULL && pIceConfigCount != NULL, STATUS_NULL_ARG);

    CHK_STATUS(refresh_ice_configuration(pSignalingClient));

    *pIceConfigCount = pSignalingClient->iceConfigCount;

CleanUp:

    CHK_LOG_ERR(retStatus);

    LEAVES();
    return retStatus;
}

STATUS signalingGetIceConfigInfo(PSignalingClient pSignalingClient, UINT32 index, PIceConfigInfo* ppIceConfigInfo)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(pSignalingClient != NULL && ppIceConfigInfo != NULL, STATUS_NULL_ARG);

    // Refresh the ICE configuration first
    CHK_STATUS(refresh_ice_configuration(pSignalingClient));

    CHK(index < pSignalingClient->iceConfigCount, STATUS_INVALID_ARG);

    *ppIceConfigInfo = &pSignalingClient->iceConfigs[index];

CleanUp:

    CHK_LOG_ERR(retStatus);

    LEAVES();
    return retStatus;
}

STATUS signalingFetchSync(PSignalingClient pSignalingClient)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    SIZE_T result;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    // Another thread is inside freeSignaling(); the client is about to disappear and freeSignaling() may be
    // waiting for the very thread making this call (a signaling callback). Return instead of waiting.
    CHK_WARN(!ATOMIC_LOAD_BOOL(&pSignalingClient->shutdown), STATUS_SIGNALING_FREE_IN_PROGRESS,
             "signalingClientFetchSync() refused: the client is shutting down");

    // Check if we are already not connected
    if (ATOMIC_LOAD_BOOL(&pSignalingClient->connected)) {
        CHK_STATUS(terminateOngoingOperations(pSignalingClient, FALSE));
    }

    // move to the fromGetToken() so we can move to the necessary step
    // We start from get token to keep the design consistent with how it was when the constructor (create)
    // would bring you to the READY state, but this is a two-way door and can be redone later.
    setStateMachineCurrentState(pSignalingClient->pStateMachine, SIGNALING_STATE_GET_TOKEN);

    // if we're not failing from a bad token, set the result to OK to that fromGetToken will move
    // to getEndpoint, describe, or create. If it is bad, keep reiterating on token.
    result = ATOMIC_LOAD(&pSignalingClient->result);
    if (result != SERVICE_CALL_NOT_AUTHORIZED) {
        ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_OK);
    }
    CHK_STATUS(signalingStateMachineIterator(pSignalingClient, SIGNALING_GET_CURRENT_TIME(pSignalingClient) + ESP_SIGNALING_CONNECT_SYNC_TIMEOUT,
                                             SIGNALING_STATE_READY));

CleanUp:

    /* A terminate stopped the client mid-fetch (see abortKvsSignalingClient()).
     * The iterator then returns whatever its last step did, so report the
     * shutdown instead: Client.c stops retrying on it, without a backoff. */
    if (pSignalingClient != NULL && ATOMIC_LOAD_BOOL(&pSignalingClient->shutdown)) {
        retStatus = STATUS_SIGNALING_FREE_IN_PROGRESS;
    }
    // An expected outcome during freeSignalingClient(), already logged at WARN above. The state
    // machine belongs to freeSignaling() by then, so leave it alone.
    if (retStatus != STATUS_SIGNALING_FREE_IN_PROGRESS) {
        if (STATUS_FAILED(retStatus)) {
            resetStateMachineRetryCount(pSignalingClient->pStateMachine);
        }
        CHK_LOG_ERR(retStatus);
    }
    LEAVES();
    return retStatus;
}

STATUS signalingConnectSync(PSignalingClient pSignalingClient)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    PStateMachineState pState = NULL;
    BOOL wasConnected = FALSE;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);
    CHK_WARN(!ATOMIC_LOAD_BOOL(&pSignalingClient->shutdown), STATUS_SIGNALING_FREE_IN_PROGRESS,
             "signalingClientConnectSync() refused: the client is shutting down");

    // Validate the state
    CHK_STATUS(acceptSignalingStateMachineState(pSignalingClient,
                                                SIGNALING_STATE_READY | SIGNALING_STATE_CONNECT | SIGNALING_STATE_DISCONNECTED |
                                                    SIGNALING_STATE_CONNECTED | SIGNALING_STATE_JOIN_SESSION | SIGNALING_STATE_JOIN_SESSION_WAITING |
                                                    SIGNALING_STATE_JOIN_SESSION_CONNECTED));

    // Check if we are already connected
    wasConnected = ATOMIC_LOAD_BOOL(&pSignalingClient->connected);
    CHK(!wasConnected || pSignalingClient->mediaStorageConfig.storageStatus, retStatus);

    // Store the signaling state in case we error/timeout so we can re-set it on exit
    CHK_STATUS(getStateMachineCurrentState(pSignalingClient->pStateMachine, &pState));

    // If media storage is enabled we keep going until join session connected, otherwise stop at connected.
    CHK_STATUS(signalingStateMachineIterator(pSignalingClient, SIGNALING_GET_CURRENT_TIME(pSignalingClient) + ESP_SIGNALING_CONNECT_SYNC_TIMEOUT,
                                             pSignalingClient->mediaStorageConfig.storageStatus ? SIGNALING_STATE_JOIN_SESSION_CONNECTED
                                                                                                : SIGNALING_STATE_CONNECTED));

CleanUp:

    // As in signalingFetchSync(): a shutdown during the connect ends it
    if (pSignalingClient != NULL && ATOMIC_LOAD_BOOL(&pSignalingClient->shutdown)) {
        retStatus = STATUS_SIGNALING_FREE_IN_PROGRESS;
    }
    // Re-set the state if we failed, unless a free is under way: the state machine belongs to
    // freeSignaling() then (the network wait returns FREE_IN_PROGRESS from inside it)
    if (retStatus != STATUS_SIGNALING_FREE_IN_PROGRESS) {
        CHK_LOG_ERR(retStatus);
    }
    if (STATUS_FAILED(retStatus) && retStatus != STATUS_SIGNALING_FREE_IN_PROGRESS && (pState != NULL)) {
        /* A WebSocket can still connect after the deadline. Close it, or
         * pSignalingClient->connected stays set while the state machine is
         * back where it started, and every later connect returns at once.
         * Clear the result too: whatever the late connection stored would
         * otherwise keep the restored state (READY on OK) where it is. A
         * media-storage join that started connected keeps its WebSocket. */
        if (!wasConnected) {
            terminateLwsListenerLoop(pSignalingClient);
            ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_NOT_SET);
        }
        resetStateMachineRetryCount(pSignalingClient->pStateMachine);
        setStateMachineCurrentState(pSignalingClient->pStateMachine, pState->state);
    }

    LEAVES();
    return retStatus;
}

STATUS signalingDisconnectSync(PSignalingClient pSignalingClient)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    // The client is shutting down: an abort or a free set shutdown, and freeSignaling() disconnects the client anyway.
    // Return success without waiting, as for a client that is not connected; see signalingFetchSync() for why this
    // call must not wait. Every terminate after an abort comes here, so this is not a warning.
    if (ATOMIC_LOAD_BOOL(&pSignalingClient->shutdown)) {
        DLOGI("signalingClientDisconnectSync() skipped: the client is shutting down");
        CHK(FALSE, STATUS_SUCCESS);
    }

    // Check if we are already not connected
    CHK(ATOMIC_LOAD_BOOL(&pSignalingClient->connected), retStatus);

    CHK_STATUS(terminateOngoingOperations(pSignalingClient, FALSE));

    ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_OK);

    CHK_STATUS(signalingStateMachineIterator(pSignalingClient, SIGNALING_GET_CURRENT_TIME(pSignalingClient) + SIGNALING_DISCONNECT_STATE_TIMEOUT,
                                             SIGNALING_STATE_READY));

CleanUp:

    CHK_LOG_ERR(retStatus);

    LEAVES();
    return retStatus;
}

STATUS signalingDeleteSync(PSignalingClient pSignalingClient)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    // Check if we are already deleting
    CHK(!ATOMIC_LOAD_BOOL(&pSignalingClient->deleted), retStatus);

    // Another thread is inside freeSignaling(); see signalingFetchSync(). Checked before the deleting flag and
    // the state machine are touched so the refusal leaves the client exactly as freeSignaling() expects it.
    CHK_WARN(!ATOMIC_LOAD_BOOL(&pSignalingClient->shutdown), STATUS_SIGNALING_FREE_IN_PROGRESS,
             "signalingClientDeleteSync() refused: the client is shutting down");

    // Mark as being deleted
    ATOMIC_STORE_BOOL(&pSignalingClient->deleting, TRUE);

    CHK_STATUS(terminateOngoingOperations(pSignalingClient, FALSE));

    // Set the state directly
    setStateMachineCurrentState(pSignalingClient->pStateMachine, SIGNALING_STATE_DELETE);

    CHK_STATUS(signalingStateMachineIterator(pSignalingClient, SIGNALING_GET_CURRENT_TIME(pSignalingClient) + SIGNALING_DELETE_TIMEOUT,
                                             SIGNALING_STATE_DELETED));

CleanUp:

    // An expected outcome during freeSignalingClient(), already logged at WARN above.
    if (retStatus != STATUS_SIGNALING_FREE_IN_PROGRESS) {
        CHK_LOG_ERR(retStatus);
    }

    LEAVES();
    return retStatus;
}

STATUS validateSignalingCallbacks(PSignalingClient pSignalingClient, PSignalingClientCallbacks pCallbacks)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(pSignalingClient != NULL && pCallbacks != NULL, STATUS_NULL_ARG);
    CHK(pCallbacks->version <= SIGNALING_CLIENT_CALLBACKS_CURRENT_VERSION, STATUS_SIGNALING_INVALID_SIGNALING_CALLBACKS_VERSION);

    // Store and validate
    pSignalingClient->signalingClientCallbacks = *pCallbacks;

CleanUp:

    CHK_LOG_ERR(retStatus);

    LEAVES();
    return retStatus;
}

STATUS validateSignalingClientInfo(PSignalingClient pSignalingClient, PSignalingClientInfoInternal pClientInfo)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(pSignalingClient != NULL && pClientInfo != NULL, STATUS_NULL_ARG);
    CHK(pClientInfo->signalingClientInfo.version <= SIGNALING_CLIENT_INFO_CURRENT_VERSION, STATUS_SIGNALING_INVALID_CLIENT_INFO_VERSION);
    CHK(STRNLEN(pClientInfo->signalingClientInfo.clientId, MAX_SIGNALING_CLIENT_ID_LEN + 1) <= MAX_SIGNALING_CLIENT_ID_LEN,
        STATUS_SIGNALING_INVALID_CLIENT_INFO_CLIENT_LENGTH);

    // Copy and store internally
    pSignalingClient->clientInfo = *pClientInfo;

    // V1 features
    switch (pSignalingClient->clientInfo.signalingClientInfo.version) {
        case 0:
            // Set the default path
            STRCPY(pSignalingClient->clientInfo.cacheFilePath, DEFAULT_CACHE_FILE_PATH);

            break;

        case 1:
            // explicit-fallthrough
        case 2:
            // If the path is specified and not empty then we validate and copy/store
            if (pSignalingClient->clientInfo.signalingClientInfo.cacheFilePath != NULL &&
                pSignalingClient->clientInfo.signalingClientInfo.cacheFilePath[0] != '\0') {
                CHK(STRNLEN(pSignalingClient->clientInfo.signalingClientInfo.cacheFilePath, MAX_PATH_LEN + 1) <= MAX_PATH_LEN,
                    STATUS_SIGNALING_INVALID_CLIENT_INFO_CACHE_FILE_PATH_LEN);
                STRCPY(pSignalingClient->clientInfo.cacheFilePath, pSignalingClient->clientInfo.signalingClientInfo.cacheFilePath);
            } else {
                // Set the default path
                STRCPY(pSignalingClient->clientInfo.cacheFilePath, DEFAULT_CACHE_FILE_PATH);
            }

            break;

        default:
            CHK_ERR(FALSE, STATUS_INTERNAL_ERROR, "Internal error checking and validating the ClientInfo version");
    }

CleanUp:

    CHK_LOG_ERR(retStatus);
    LEAVES();
    return retStatus;
}

STATUS validateIceConfiguration(PSignalingClient pSignalingClient)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    UINT32 i;
    UINT64 minTtl = MAX_UINT64;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);
    CHK(pSignalingClient->iceConfigCount <= MAX_ICE_CONFIG_COUNT, STATUS_SIGNALING_MAX_ICE_CONFIG_COUNT);
    CHK(pSignalingClient->iceConfigCount > 0, STATUS_SIGNALING_NO_CONFIG_SPECIFIED);

    for (i = 0; i < pSignalingClient->iceConfigCount; i++) {
        CHK(pSignalingClient->iceConfigs[i].version <= SIGNALING_ICE_CONFIG_INFO_CURRENT_VERSION, STATUS_SIGNALING_INVALID_ICE_CONFIG_INFO_VERSION);
        CHK(pSignalingClient->iceConfigs[i].uriCount > 0, STATUS_SIGNALING_NO_CONFIG_URI_SPECIFIED);
        CHK(pSignalingClient->iceConfigs[i].uriCount <= MAX_ICE_CONFIG_URI_COUNT, STATUS_SIGNALING_MAX_ICE_URI_COUNT);

        minTtl = MIN(minTtl, pSignalingClient->iceConfigs[i].ttl);
    }

    CHK(minTtl > ICE_CONFIGURATION_REFRESH_GRACE_PERIOD, STATUS_SIGNALING_ICE_TTL_LESS_THAN_GRACE_PERIOD);

    pSignalingClient->iceConfigTime = SIGNALING_GET_CURRENT_TIME(pSignalingClient);
    pSignalingClient->iceConfigExpiration = pSignalingClient->iceConfigTime + (minTtl - ICE_CONFIGURATION_REFRESH_GRACE_PERIOD);

CleanUp:

    CHK_LOG_ERR(retStatus);

    LEAVES();
    return retStatus;
}

/*
 * Is there a cached ICE configuration that can be handed out right now without
 * going on the wire?
 *
 * Do not substitute !signaling_is_ice_config_refresh_needed() for this: that
 * function also answers FALSE when a refresh is merely rate-limited, which can
 * happen with iceConfigCount == 0 after a failed fetch.
 */
BOOL signaling_has_valid_ice_config(PSignalingClient pSignalingClient)
{
    UINT64 curTime;

    if (pSignalingClient == NULL) {
        return FALSE;
    }

    curTime = SIGNALING_GET_CURRENT_TIME(pSignalingClient);

    return (pSignalingClient->iceConfigCount > 0 && curTime <= pSignalingClient->iceConfigExpiration);
}

VOID signalingIceConfigLock(VOID)
{
    MUTEX_LOCK(s_iceConfigLock);
}

VOID signalingIceConfigUnlock(VOID)
{
    MUTEX_UNLOCK(s_iceConfigLock);
}

/*
 * Copy one entry of the cached ICE config, under the ICE config lock. Fails when there is no
 * valid config. Never goes on the wire. pIceConfigInfo or pIceConfigCount may be NULL.
 */
STATUS signaling_copy_ice_config(PSignalingClient pSignalingClient, UINT32 index, PIceConfigInfo pIceConfigInfo,
                                 PUINT32 pIceConfigCount)
{
    STATUS retStatus = STATUS_SUCCESS;
    BOOL locked = FALSE;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    signalingIceConfigLock();
    locked = TRUE;

    CHK(signaling_has_valid_ice_config(pSignalingClient), STATUS_SIGNALING_NO_CONFIG_SPECIFIED);
    CHK(index < pSignalingClient->iceConfigCount, STATUS_INVALID_ARG);
    if (pIceConfigInfo != NULL) {
        MEMCPY(pIceConfigInfo, &pSignalingClient->iceConfigs[index], SIZEOF(IceConfigInfo));
    }
    if (pIceConfigCount != NULL) {
        *pIceConfigCount = pSignalingClient->iceConfigCount;
    }

CleanUp:
    if (locked) {
        signalingIceConfigUnlock();
    }
    return retStatus;
}

/*
 * One GetIceServerConfig call, outside the state machine. The caller holds the client's
 * stateLock: the call reads the endpoint and the credentials, and it sets `result`, which
 * the state machine owns. `result` is put back afterwards. Expired credentials are fetched
 * again first, as the GET_TOKEN state does. A failed HTTP call returns success and keeps
 * a config that is still valid; see getIceConfigEsp().
 */
STATUS signaling_fetch_ice_config(PSignalingClient pSignalingClient)
{
    STATUS retStatus = STATUS_SUCCESS;
    SIZE_T savedResult = (SIZE_T) SERVICE_CALL_RESULT_NOT_SET;
    UINT64 curTime;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);
    savedResult = ATOMIC_LOAD(&pSignalingClient->result);
    CHK(!ATOMIC_LOAD_BOOL(&pSignalingClient->shutdown), STATUS_INVALID_OPERATION);

    curTime = SIGNALING_GET_CURRENT_TIME(pSignalingClient);
    if (pSignalingClient->pAwsCredentials == NULL || curTime >= pSignalingClient->pAwsCredentials->expiration) {
        CHK(pSignalingClient->pCredentialProvider != NULL, STATUS_NULL_ARG);
        CHK_STATUS(pSignalingClient->pCredentialProvider->getCredentialsFn(pSignalingClient->pCredentialProvider,
                                                                           &pSignalingClient->pAwsCredentials));
        CHK(pSignalingClient->pAwsCredentials != NULL && curTime < pSignalingClient->pAwsCredentials->expiration,
            STATUS_SIGNALING_NO_CONFIG_SPECIFIED);
    }

    CHK_STATUS(getIceConfigEsp(pSignalingClient, curTime));
    pSignalingClient->getIceConfigTime = curTime;

CleanUp:
    if (pSignalingClient != NULL) {
        ATOMIC_STORE(&pSignalingClient->result, savedResult);
    }
    return retStatus;
}

BOOL signaling_is_ice_config_refresh_needed(PSignalingClient pSignalingClient)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    UINT64 curTime;
    BOOL refreshNeeded = FALSE;

    /* Minimum time between refresh attempts (30 seconds) to prevent rapid retries on transient failures */
#define MIN_ICE_REFRESH_INTERVAL_100NS (30 * HUNDREDS_OF_NANOS_IN_A_SECOND)

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    // Check whether we have a valid not-yet-expired ICE configuration
    curTime = SIGNALING_GET_CURRENT_TIME(pSignalingClient);

    /* Rate limiting: Don't refresh if we just attempted within the last 30 seconds.
     * This prevents rapid retry loops when ICE config requests fail (e.g., clock skew). */
    if (pSignalingClient->getIceConfigTime != 0 &&
        (curTime - pSignalingClient->getIceConfigTime) < MIN_ICE_REFRESH_INTERVAL_100NS) {
        DLOGD("ICE refresh rate limited: last attempt was %" PRIu64 "s ago (minimum: 30s)",
              (curTime - pSignalingClient->getIceConfigTime) / HUNDREDS_OF_NANOS_IN_A_SECOND);
        refreshNeeded = FALSE;
        goto CleanUp;
    }

    // Refresh is needed if:
    // 1. No ICE configuration exists yet, OR
    // 2. Current ICE configuration has expired
    if (pSignalingClient->iceConfigCount == 0 || curTime > pSignalingClient->iceConfigExpiration) {
        refreshNeeded = TRUE;
        DLOGD("ICE refresh needed: iceConfigCount=%" PRIu32 ", expired=%s",
                 pSignalingClient->iceConfigCount,
                 (curTime > pSignalingClient->iceConfigExpiration) ? "yes" : "no");
    } else {
        DLOGD("ICE refresh not needed: valid config available");
    }

CleanUp:

    CHK_LOG_ERR(retStatus);
    LEAVES();
    return refreshNeeded;
}

STATUS refresh_ice_configuration(PSignalingClient pSignalingClient)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    PStateMachineState pStateMachineState = NULL;
    CHAR iceRefreshErrMsg[SIGNALING_MAX_ERROR_MESSAGE_LEN + 1];
    UINT32 iceRefreshErrLen;
    UINT64 curTime;
    BOOL locked = FALSE;
    BOOL resultChanged = FALSE;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    DLOGD("Refreshing the ICE Server Configuration");

    // Check whether we have a valid not-yet-expired ICE configuration and if so early exit
    curTime = SIGNALING_GET_CURRENT_TIME(pSignalingClient);
    CHK(pSignalingClient->iceConfigCount == 0 || curTime > pSignalingClient->iceConfigExpiration, retStatus);

    // ICE config can be retrieved in specific states only
    CHK_STATUS(acceptSignalingStateMachineState(pSignalingClient,
                                                SIGNALING_STATE_READY | SIGNALING_STATE_CONNECT | SIGNALING_STATE_CONNECTED |
                                                    SIGNALING_STATE_JOIN_SESSION | SIGNALING_STATE_JOIN_SESSION_WAITING |
                                                    SIGNALING_STATE_JOIN_SESSION_CONNECTED | SIGNALING_STATE_DISCONNECTED));

    MUTEX_LOCK(pSignalingClient->stateLock);
    locked = TRUE;
    // Another caller may have refreshed the configuration while we waited for the lock. Check again,
    // else both callers fetch it and the second one waits for two GetIceServerConfig calls (awslabs#2455).
    CHK(pSignalingClient->iceConfigCount == 0 || SIGNALING_GET_CURRENT_TIME(pSignalingClient) > pSignalingClient->iceConfigExpiration, retStatus);
    // Get and store the current state to re-set to if we fail
    CHK_STATUS(getStateMachineCurrentState(pSignalingClient->pStateMachine, &pStateMachineState));

    // Force the state machine to revert back to get ICE configuration without re-connection
    ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_SIGNALING_RECONNECT_ICE);
    ATOMIC_STORE(&pSignalingClient->refreshIceConfig, TRUE);
    resultChanged = TRUE;
    DLOGI("Retrieving ICE config through getIceServerConfig call again");
    // Iterate the state machinery in steady states only - ready / connected / join session connected
    if (pStateMachineState->state == SIGNALING_STATE_READY || pStateMachineState->state == SIGNALING_STATE_CONNECTED ||
        pStateMachineState->state == SIGNALING_STATE_JOIN_SESSION_CONNECTED) {
        CHK_STATUS(signalingStateMachineIterator(pSignalingClient, curTime + SIGNALING_REFRESH_ICE_CONFIG_STATE_TIMEOUT, pStateMachineState->state));
    }

CleanUp:

    if (locked) {
        MUTEX_UNLOCK(pSignalingClient->stateLock);
    }

    CHK_LOG_ERR(retStatus);

    // Notify the client in case of an error
    if (pSignalingClient != NULL && STATUS_FAILED(retStatus)) {
        // Update the diagnostics info prior calling the error callback
        ATOMIC_INCREMENT(&pSignalingClient->diagnostics.numberOfRuntimeErrors);

        // Reset the stored state as we could have been connected prior to the ICE refresh and we still need to be connected
        if (pStateMachineState != NULL) {
            setStateMachineCurrentState(pSignalingClient->pStateMachine, pStateMachineState->state);
        }

        /* Undo our forced RECONNECT_ICE, or the restored state keeps
         * transitioning on it. The replacement has to suit that state:
         * connected stays connected on OK, but ready only moves on to connect
         * with no result set - ready with OK stays ready, and signaling never
         * reconnects. If we failed before forcing anything, the result belongs
         * to whatever call is in flight and is left alone. */
        if (resultChanged) {
            BOOL wasConnected = pStateMachineState != NULL &&
                                (pStateMachineState->state == SIGNALING_STATE_CONNECTED ||
                                 pStateMachineState->state == SIGNALING_STATE_JOIN_SESSION_CONNECTED);
            ATOMIC_STORE(&pSignalingClient->result,
                         (SIZE_T) (wasConnected ? SERVICE_CALL_RESULT_OK : SERVICE_CALL_RESULT_NOT_SET));
        }

        // Need to invoke the error handler callback
        if (pSignalingClient->signalingClientCallbacks.errorReportFn != NULL) {
            iceRefreshErrLen = SNPRINTF(iceRefreshErrMsg, SIGNALING_MAX_ERROR_MESSAGE_LEN, SIGNALING_ICE_CONFIG_REFRESH_ERROR_MSG, (unsigned int)retStatus);
            iceRefreshErrMsg[SIGNALING_MAX_ERROR_MESSAGE_LEN] = '\0';
            pSignalingClient->signalingClientCallbacks.errorReportFn(pSignalingClient->signalingClientCallbacks.customData,
                                                                     STATUS_SIGNALING_ICE_CONFIG_REFRESH_FAILED, iceRefreshErrMsg, iceRefreshErrLen);
        }
    }

    LEAVES();
    return retStatus;
}

STATUS signalingStoreOngoingMessage(PSignalingClient pSignalingClient, PSignalingMessage pSignalingMessage)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    BOOL locked = FALSE;
    PSignalingMessage pExistingMessage = NULL;

    CHK(pSignalingClient != NULL && pSignalingMessage != NULL, STATUS_NULL_ARG);
    MUTEX_LOCK(pSignalingClient->messageQueueLock);
    locked = TRUE;

    CHK_STATUS(signalingGetOngoingMessage(pSignalingClient, pSignalingMessage->correlationId, pSignalingMessage->peerClientId, &pExistingMessage));
    CHK(pExistingMessage == NULL, STATUS_SIGNALING_DUPLICATE_MESSAGE_BEING_SENT);
    CHK_STATUS(stackQueueEnqueue(pSignalingClient->pMessageQueue, (UINT64) pSignalingMessage));

CleanUp:

    if (locked) {
        MUTEX_UNLOCK(pSignalingClient->messageQueueLock);
    }

    LEAVES();
    return retStatus;
}

STATUS signalingRemoveOngoingMessage(PSignalingClient pSignalingClient, PCHAR correlationId)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    BOOL locked = FALSE;
    PSignalingMessage pExistingMessage;
    StackQueueIterator iterator;
    UINT64 data;

    CHK(pSignalingClient != NULL && correlationId != NULL, STATUS_NULL_ARG);
    MUTEX_LOCK(pSignalingClient->messageQueueLock);
    locked = TRUE;

    CHK_STATUS(stackQueueGetIterator(pSignalingClient->pMessageQueue, &iterator));
    while (IS_VALID_ITERATOR(iterator)) {
        CHK_STATUS(stackQueueIteratorGetItem(iterator, &data));

        pExistingMessage = (PSignalingMessage) data;
        CHK(pExistingMessage != NULL, STATUS_INTERNAL_ERROR);

        if ((correlationId[0] == '\0' && pExistingMessage->correlationId[0] == '\0') || 0 == STRCMP(pExistingMessage->correlationId, correlationId)) {
            // Remove the match
            CHK_STATUS(stackQueueRemoveItem(pSignalingClient->pMessageQueue, data));

            // Early return
            CHK(FALSE, retStatus);
        }

        CHK_STATUS(stackQueueIteratorNext(&iterator));
    }

    // Didn't find a match
    CHK(FALSE, STATUS_NOT_FOUND);

CleanUp:

    if (locked) {
        MUTEX_UNLOCK(pSignalingClient->messageQueueLock);
    }

    LEAVES();
    return retStatus;
}

STATUS signalingGetOngoingMessage(PSignalingClient pSignalingClient, PCHAR correlationId, PCHAR peerClientId, PSignalingMessage* ppSignalingMessage)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    BOOL locked = FALSE, checkPeerClientId = TRUE;
    PSignalingMessage pExistingMessage = NULL;
    StackQueueIterator iterator;
    UINT64 data;

    CHK(pSignalingClient != NULL && correlationId != NULL && ppSignalingMessage != NULL, STATUS_NULL_ARG);
    if (peerClientId == NULL || IS_EMPTY_STRING(peerClientId)) {
        checkPeerClientId = FALSE;
    }

    MUTEX_LOCK(pSignalingClient->messageQueueLock);
    locked = TRUE;

    CHK_STATUS(stackQueueGetIterator(pSignalingClient->pMessageQueue, &iterator));
    while (IS_VALID_ITERATOR(iterator)) {
        CHK_STATUS(stackQueueIteratorGetItem(iterator, &data));

        pExistingMessage = (PSignalingMessage) data;
        CHK(pExistingMessage != NULL, STATUS_INTERNAL_ERROR);

        if (((correlationId[0] == '\0' && pExistingMessage->correlationId[0] == '\0') ||
             0 == STRCMP(pExistingMessage->correlationId, correlationId)) &&
            (!checkPeerClientId || 0 == STRCMP(pExistingMessage->peerClientId, peerClientId))) {
            *ppSignalingMessage = pExistingMessage;

            // Early return
            CHK(FALSE, retStatus);
        }

        CHK_STATUS(stackQueueIteratorNext(&iterator));
    }

CleanUp:

    if (ppSignalingMessage != NULL) {
        *ppSignalingMessage = pExistingMessage;
    }

    if (locked) {
        MUTEX_UNLOCK(pSignalingClient->messageQueueLock);
    }

    LEAVES();
    return retStatus;
}

STATUS initializeThreadTracker(PThreadTracker pThreadTracker)
{
    STATUS retStatus = STATUS_SUCCESS;
    CHK(pThreadTracker != NULL, STATUS_NULL_ARG);

    pThreadTracker->threadId = INVALID_TID_VALUE;

    pThreadTracker->lock = MUTEX_CREATE(FALSE);
    CHK(IS_VALID_MUTEX_VALUE(pThreadTracker->lock), STATUS_INVALID_OPERATION);

    pThreadTracker->await = CVAR_CREATE();
    CHK(IS_VALID_CVAR_VALUE(pThreadTracker->await), STATUS_INVALID_OPERATION);

    ATOMIC_STORE_BOOL(&pThreadTracker->terminated, TRUE);

CleanUp:
    return retStatus;
}

STATUS uninitializeThreadTracker(PThreadTracker pThreadTracker)
{
    STATUS retStatus = STATUS_SUCCESS;
    CHK(pThreadTracker != NULL, STATUS_NULL_ARG);

    if (IS_VALID_MUTEX_VALUE(pThreadTracker->lock)) {
        MUTEX_FREE(pThreadTracker->lock);
    }

    if (IS_VALID_CVAR_VALUE(pThreadTracker->await)) {
        CVAR_FREE(pThreadTracker->await);
    }

CleanUp:
    return retStatus;
}

STATUS awaitForThreadTermination(PThreadTracker pThreadTracker, UINT64 timeout)
{
    STATUS retStatus = STATUS_SUCCESS;
    BOOL locked = FALSE;

    CHK(pThreadTracker != NULL, STATUS_NULL_ARG);

    MUTEX_LOCK(pThreadTracker->lock);
    locked = TRUE;
    // Await for the termination
    while (!ATOMIC_LOAD_BOOL(&pThreadTracker->terminated)) {
        CHK_STATUS(CVAR_WAIT(pThreadTracker->await, pThreadTracker->lock, timeout));
    }

    MUTEX_UNLOCK(pThreadTracker->lock);
    locked = FALSE;

CleanUp:

    if (locked) {
        MUTEX_UNLOCK(pThreadTracker->lock);
    }

    return retStatus;
}

STATUS describeChannel(PSignalingClient pSignalingClient, UINT64 time)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    BOOL apiCall = TRUE;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    signalingSleepUntilUnlessShutdown(pSignalingClient, time);
    // Check for the stale credentials
    CHK(pSignalingClient->pAwsCredentials != NULL, STATUS_NULL_ARG);
    CHECK_SIGNALING_CREDENTIALS_EXPIRATION(pSignalingClient);

    ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_NOT_SET);

    switch (pSignalingClient->pChannelInfo->cachingPolicy) {
        case SIGNALING_API_CALL_CACHE_TYPE_NONE:
            break;

        case SIGNALING_API_CALL_CACHE_TYPE_DESCRIBE_GETENDPOINT:
            /* explicit fall-through */
        case SIGNALING_API_CALL_CACHE_TYPE_FILE:
            /* explicit fall-through */
        case SIGNALING_API_CALL_CACHE_TYPE_FILE_EXCEPT_DESCRIBE_MEDIA:
            if (IS_VALID_TIMESTAMP(pSignalingClient->describeTime) &&
                time <= pSignalingClient->describeTime + pSignalingClient->pChannelInfo->cachingPeriod) {
                apiCall = FALSE;
            }

            break;
    }

    // Call DescribeChannel API
    if (STATUS_SUCCEEDED(retStatus)) {
        if (apiCall) {
            DLOGI("Calling because call is uncached");
            // Call pre hook func
            if (pSignalingClient->clientInfo.describePreHookFn != NULL) {
                retStatus = pSignalingClient->clientInfo.describePreHookFn(pSignalingClient->clientInfo.hookCustomData);
            }

            if (STATUS_SUCCEEDED(retStatus)) {
                // Use ESP implementation instead of LWS
                retStatus = describeChannelEsp(pSignalingClient, time);
                // Store the last call time on success
                if (STATUS_SUCCEEDED(retStatus)) {
                    pSignalingClient->describeTime = time;
                }

                // Calculate the latency whether the call succeeded or not
                SIGNALING_API_LATENCY_CALCULATION(pSignalingClient, time, TRUE);
            }

            // Call post hook func
            if (pSignalingClient->clientInfo.describePostHookFn != NULL) {
                retStatus = pSignalingClient->clientInfo.describePostHookFn(pSignalingClient->clientInfo.hookCustomData);
            }
        } else {
            ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_OK);
        }
    }

CleanUp:

    LEAVES();
    return retStatus;
}

STATUS createChannel(PSignalingClient pSignalingClient, UINT64 time)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    signalingSleepUntilUnlessShutdown(pSignalingClient, time);

    // Check for the stale credentials
    CHK(pSignalingClient->pAwsCredentials != NULL, STATUS_NULL_ARG);
    CHECK_SIGNALING_CREDENTIALS_EXPIRATION(pSignalingClient);

    ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_NOT_SET);

    // We are not caching create calls

    if (pSignalingClient->clientInfo.createPreHookFn != NULL) {
        retStatus = pSignalingClient->clientInfo.createPreHookFn(pSignalingClient->clientInfo.hookCustomData);
    }

    if (STATUS_SUCCEEDED(retStatus)) {
        // Use ESP implementation instead of LWS
        retStatus = createChannelEsp(pSignalingClient, time);

        // Store the time of the call on success
        if (STATUS_SUCCEEDED(retStatus)) {
            pSignalingClient->createTime = time;
        }

        // Calculate the latency whether the call succeeded or not
        SIGNALING_API_LATENCY_CALCULATION(pSignalingClient, time, TRUE);
    }

    if (pSignalingClient->clientInfo.createPostHookFn != NULL) {
        retStatus = pSignalingClient->clientInfo.createPostHookFn(pSignalingClient->clientInfo.hookCustomData);
    }

CleanUp:

    LEAVES();
    return retStatus;
}

STATUS getChannelEndpoint(PSignalingClient pSignalingClient, UINT64 time)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    BOOL apiCall = TRUE;
    SignalingFileCacheEntry signalingFileCacheEntry;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    signalingSleepUntilUnlessShutdown(pSignalingClient, time);

    // Check for the stale credentials
    CHK(pSignalingClient->pAwsCredentials != NULL, STATUS_NULL_ARG);
    CHECK_SIGNALING_CREDENTIALS_EXPIRATION(pSignalingClient);

    ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_NOT_SET);

    switch (pSignalingClient->pChannelInfo->cachingPolicy) {
        case SIGNALING_API_CALL_CACHE_TYPE_NONE:
            break;

        case SIGNALING_API_CALL_CACHE_TYPE_DESCRIBE_GETENDPOINT:
            /* explicit fall-through */
        case SIGNALING_API_CALL_CACHE_TYPE_FILE:
            /* explicit fall-through */
        case SIGNALING_API_CALL_CACHE_TYPE_FILE_EXCEPT_DESCRIBE_MEDIA:
            DLOGD("time: %" PRIu64 ", endpoint time: %" PRIu64 ",  Caching Period:  %" PRIu64, time, pSignalingClient->getEndpointTime,
                  pSignalingClient->pChannelInfo->cachingPeriod);
            if (IS_VALID_TIMESTAMP(pSignalingClient->getEndpointTime) &&
                time <= pSignalingClient->getEndpointTime + pSignalingClient->pChannelInfo->cachingPeriod) {
                apiCall = FALSE;
            }
            break;
    }

    if (STATUS_SUCCEEDED(retStatus)) {
        if (apiCall) {
            if (pSignalingClient->clientInfo.getEndpointPreHookFn != NULL) {
                retStatus = pSignalingClient->clientInfo.getEndpointPreHookFn(pSignalingClient->clientInfo.hookCustomData);
            }

            if (STATUS_SUCCEEDED(retStatus)) {
                // Use ESP implementation instead of LWS
                retStatus = getChannelEndpointEsp(pSignalingClient, time);

                if (STATUS_SUCCEEDED(retStatus)) {
                    pSignalingClient->getEndpointTime = time;

                    if (pSignalingClient->pChannelInfo->cachingPolicy == SIGNALING_API_CALL_CACHE_TYPE_FILE) {
                        signalingFileCacheEntry.creationTsEpochSeconds = time / HUNDREDS_OF_NANOS_IN_A_SECOND;
                        signalingFileCacheEntry.role = pSignalingClient->pChannelInfo->channelRoleType;
                        // In case of pre-created channels, the channel name can be NULL in which case we will use ARN.
                        // The validation logic in the channel info validates that both can't be NULL at the same time.
                        STRCPY(signalingFileCacheEntry.channelName,
                               pSignalingClient->pChannelInfo->pChannelName != NULL ? pSignalingClient->pChannelInfo->pChannelName
                                                                                    : pSignalingClient->pChannelInfo->pChannelArn);
                        STRCPY(signalingFileCacheEntry.region, pSignalingClient->pChannelInfo->pRegion);
                        STRCPY(signalingFileCacheEntry.channelArn, pSignalingClient->channelDescription.channelArn);
                        STRCPY(signalingFileCacheEntry.storageEnabled, pSignalingClient->mediaStorageConfig.storageStatus ? "1" : "0");
                        STRCPY(signalingFileCacheEntry.storageStreamArn, pSignalingClient->mediaStorageConfig.storageStreamArn);
                        STRCPY(signalingFileCacheEntry.httpsEndpoint, pSignalingClient->channelEndpointHttps);
                        STRCPY(signalingFileCacheEntry.wssEndpoint, pSignalingClient->channelEndpointWss);
                        STRCPY(signalingFileCacheEntry.webrtcEndpoint, pSignalingClient->channelEndpointWebrtc);
                        STRCPY(signalingFileCacheEntry.controlPlaneUrl,
                               pSignalingClient->pChannelInfo->pControlPlaneUrl != NULL ? pSignalingClient->pChannelInfo->pControlPlaneUrl : "");
                        STRCPY(signalingFileCacheEntry.useDualStackEndpoints, "0");
                        // Use NVS-based caching instead of file-based caching for ESP platform
                        if (STATUS_FAILED(signalingCacheSaveToNvs(&signalingFileCacheEntry))) {
                            DLOGW("Failed to save signaling cache to NVS");
                        }
                    }
                }

                // Calculate the latency whether the call succeeded or not
                SIGNALING_API_LATENCY_CALCULATION(pSignalingClient, time, TRUE);
            }

            if (pSignalingClient->clientInfo.getEndpointPostHookFn != NULL) {
                retStatus = pSignalingClient->clientInfo.getEndpointPostHookFn(pSignalingClient->clientInfo.hookCustomData);
            }
        } else {
            // Verify cached endpoints are valid
            if (pSignalingClient->channelEndpointHttps[0] == '\0' || pSignalingClient->channelEndpointWss[0] == '\0') {
                DLOGE("Cached endpoints are invalid! HTTPS empty=%d, WSS empty=%d",
                      pSignalingClient->channelEndpointHttps[0] == '\0', pSignalingClient->channelEndpointWss[0] == '\0');
                // Invalidate cache and delete corrupted entry to force API call on next retry
                pSignalingClient->getEndpointTime = INVALID_TIMESTAMP_VALUE;
                // Clear corrupted endpoint strings
                pSignalingClient->channelEndpointHttps[0] = '\0';
                pSignalingClient->channelEndpointWss[0] = '\0';
                pSignalingClient->channelEndpointWebrtc[0] = '\0';
                // Delete corrupted cache entry from NVS
                PCHAR channelName = pSignalingClient->pChannelInfo->pChannelName != NULL ?
                                    pSignalingClient->pChannelInfo->pChannelName :
                                    pSignalingClient->pChannelInfo->pChannelArn;
                if (channelName != NULL) {
                    signalingCacheDeleteFromNvs(channelName, pSignalingClient->pChannelInfo->pRegion,
                                                pSignalingClient->pChannelInfo->channelRoleType);
                }
                // Set error - state machine will retry and see invalid timestamp, forcing API call
                retStatus = STATUS_SIGNALING_MISSING_ENDPOINTS_IN_GET_ENDPOINT;
                ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_BAD_REQUEST);
            } else {
                ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_OK);
            }
        }
    }

CleanUp:

    LEAVES();
    return retStatus;
}

STATUS getIceConfig(PSignalingClient pSignalingClient, UINT64 time)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    signalingSleepUntilUnlessShutdown(pSignalingClient, time);

    // Check for the stale credentials
    CHK(pSignalingClient->pAwsCredentials != NULL, STATUS_NULL_ARG);
    CHECK_SIGNALING_CREDENTIALS_EXPIRATION(pSignalingClient);

    ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_NOT_SET);

    // We are not caching ICE server config calls

    if (pSignalingClient->clientInfo.getIceConfigPreHookFn != NULL) {
        retStatus = pSignalingClient->clientInfo.getIceConfigPreHookFn(pSignalingClient->clientInfo.hookCustomData);
    }

    if (STATUS_SUCCEEDED(retStatus)) {
        // Use ESP implementation instead of LWS
        retStatus = getIceConfigEsp(pSignalingClient, time);

        if (STATUS_SUCCEEDED(retStatus)) {
            pSignalingClient->getIceConfigTime = time;
        }

        // Calculate the latency whether the call succeeded or not
        SIGNALING_API_LATENCY_CALCULATION(pSignalingClient, time, FALSE);
    }

    if (pSignalingClient->clientInfo.getIceConfigPostHookFn != NULL) {
        retStatus = pSignalingClient->clientInfo.getIceConfigPostHookFn(pSignalingClient->clientInfo.hookCustomData);
    }

CleanUp:

    LEAVES();
    return retStatus;
}

STATUS deleteChannel(PSignalingClient pSignalingClient, UINT64 time)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    signalingSleepUntilUnlessShutdown(pSignalingClient, time);

    // Check for the stale credentials
    CHK(pSignalingClient->pAwsCredentials != NULL, STATUS_NULL_ARG);
    CHECK_SIGNALING_CREDENTIALS_EXPIRATION(pSignalingClient);

    ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_NOT_SET);

    // We are not caching delete calls

    if (pSignalingClient->clientInfo.deletePreHookFn != NULL) {
        retStatus = pSignalingClient->clientInfo.deletePreHookFn(pSignalingClient->clientInfo.hookCustomData);
    }

    if (STATUS_SUCCEEDED(retStatus)) {
        // Use ESP implementation instead of LWS
        retStatus = deleteChannelEsp(pSignalingClient, time);

        // Store the time of the call on success
        if (STATUS_SUCCEEDED(retStatus)) {
            pSignalingClient->deleteTime = time;
        }

        // Calculate the latency whether the call succeeded or not
        SIGNALING_API_LATENCY_CALCULATION(pSignalingClient, time, TRUE);
    }

    if (pSignalingClient->clientInfo.deletePostHookFn != NULL) {
        retStatus = pSignalingClient->clientInfo.deletePostHookFn(pSignalingClient->clientInfo.hookCustomData);
    }

CleanUp:

    LEAVES();
    return retStatus;
}

STATUS connectSignalingChannel(PSignalingClient pSignalingClient, UINT64 time)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    signalingSleepUntilUnlessShutdown(pSignalingClient, time);

    // Check for the stale credentials
    CHK(pSignalingClient->pAwsCredentials != NULL, STATUS_NULL_ARG);
    CHECK_SIGNALING_CREDENTIALS_EXPIRATION(pSignalingClient);

    ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_NOT_SET);

    // We are not caching connect calls

    if (pSignalingClient->clientInfo.connectPreHookFn != NULL) {
        retStatus = pSignalingClient->clientInfo.connectPreHookFn(pSignalingClient->clientInfo.hookCustomData);
    }

    if (STATUS_SUCCEEDED(retStatus)) {
        // No need to reconnect again if already connected. This can happen if we get to this state after ice refresh
        if (!ATOMIC_LOAD_BOOL(&pSignalingClient->connected)) {
            ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_NOT_SET);
            // Use ESP implementation instead of LWS
            retStatus = connectSignalingChannelEsp(pSignalingClient, time);

            // Store the time of the call on success
            if (STATUS_SUCCEEDED(retStatus)) {
                pSignalingClient->connectTime = time;
            }
        } else {
            ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_OK);
        }
    }

    if (pSignalingClient->clientInfo.connectPostHookFn != NULL) {
        retStatus = pSignalingClient->clientInfo.connectPostHookFn(pSignalingClient->clientInfo.hookCustomData);
    }

CleanUp:

    LEAVES();
    return retStatus;
}

STATUS joinStorageSession(PSignalingClient pSignalingClient, UINT64 time)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    signalingSleepUntilUnlessShutdown(pSignalingClient, time);

    CHK(pSignalingClient->mediaStorageConfig.storageStatus == TRUE, STATUS_SIGNALING_MEDIA_STORAGE_DISABLED);
    // Check for the stale credentials
    CHK(pSignalingClient->pAwsCredentials != NULL, STATUS_NULL_ARG);
    CHECK_SIGNALING_CREDENTIALS_EXPIRATION(pSignalingClient);

    ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_NOT_SET);

    // We are not caching connect calls
    if (pSignalingClient->clientInfo.joinSessionPreHookFn != NULL) {
        retStatus = pSignalingClient->clientInfo.joinSessionPreHookFn(pSignalingClient->clientInfo.hookCustomData);
    }

    if (STATUS_SUCCEEDED(retStatus)) {
        if (ATOMIC_LOAD_BOOL(&pSignalingClient->connected)) {
            // Use ESP implementation instead of LWS
            retStatus = joinStorageSessionEsp(pSignalingClient, time);

            // Store the time of the call on success
            if (STATUS_SUCCEEDED(retStatus)) {
                pSignalingClient->joinSessionTime = time;
            }
            // Calculate the latency whether the call succeeded or not
            SIGNALING_API_LATENCY_CALCULATION(pSignalingClient, time, TRUE);
        } else {
            ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_INVALID_ARG); //!< TBD
        }
    }

    if (pSignalingClient->clientInfo.joinSessionPostHookFn != NULL) {
        retStatus = pSignalingClient->clientInfo.joinSessionPostHookFn(pSignalingClient->clientInfo.hookCustomData);
    }

CleanUp:

    LEAVES();
    return retStatus;
}

STATUS describeMediaStorageConf(PSignalingClient pSignalingClient, UINT64 time)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    BOOL apiCall = TRUE;

    CHK(pSignalingClient != NULL, STATUS_NULL_ARG);

    signalingSleepUntilUnlessShutdown(pSignalingClient, time);
    // Check for the stale credentials
    CHK(pSignalingClient->pAwsCredentials != NULL, STATUS_NULL_ARG);
    CHECK_SIGNALING_CREDENTIALS_EXPIRATION(pSignalingClient);

    ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_NOT_SET);

    switch (pSignalingClient->pChannelInfo->cachingPolicy) {
        case SIGNALING_API_CALL_CACHE_TYPE_NONE:
            /* explicit fall-through — _FILE_EXCEPT_DESCRIBE_MEDIA always calls
             * DescribeMediaStorageConfiguration fresh, like _NONE */
        case SIGNALING_API_CALL_CACHE_TYPE_FILE_EXCEPT_DESCRIBE_MEDIA:
            break;

        case SIGNALING_API_CALL_CACHE_TYPE_DESCRIBE_GETENDPOINT:
            /* explicit fall-through */
        case SIGNALING_API_CALL_CACHE_TYPE_FILE:
            if (IS_VALID_TIMESTAMP(pSignalingClient->describeMediaTime) &&
                time <= pSignalingClient->describeMediaTime + pSignalingClient->pChannelInfo->cachingPeriod) {
                apiCall = FALSE;
            }

            break;
    }

    // Call API
    if (STATUS_SUCCEEDED(retStatus)) {
        if (apiCall) {
            // Call pre hook func
            if (pSignalingClient->clientInfo.describeMediaStorageConfPreHookFn != NULL) {
                retStatus = pSignalingClient->clientInfo.describeMediaStorageConfPreHookFn(pSignalingClient->clientInfo.hookCustomData);
            }

            if (STATUS_SUCCEEDED(retStatus)) {
                // Use ESP implementation instead of LWS
                retStatus = describeMediaStorageConfEsp(pSignalingClient, time);
                // Store the last call time on success
                if (STATUS_SUCCEEDED(retStatus)) {
                    pSignalingClient->describeMediaTime = time;
                }
                // Calculate the latency whether the call succeeded or not
                SIGNALING_API_LATENCY_CALCULATION(pSignalingClient, time, TRUE);
            }

            // Call post hook func
            if (pSignalingClient->clientInfo.describeMediaStorageConfPostHookFn != NULL) {
                retStatus = pSignalingClient->clientInfo.describeMediaStorageConfPostHookFn(pSignalingClient->clientInfo.hookCustomData);
            }
        } else {
            ATOMIC_STORE(&pSignalingClient->result, (SIZE_T) SERVICE_CALL_RESULT_OK);
        }
    }

CleanUp:

    LEAVES();
    return retStatus;
}

UINT64 signalingGetCurrentTime(UINT64 customData)
{
    UNUSED_PARAM(customData);
    return GETTIME();
}

STATUS signalingGetMetrics(PSignalingClient pSignalingClient, PSignalingClientMetrics pSignalingClientMetrics)
{
    ENTERS();
    STATUS retStatus = STATUS_SUCCESS;
    UINT64 curTime;

    curTime = SIGNALING_GET_CURRENT_TIME(pSignalingClient);

    CHK(pSignalingClient != NULL && pSignalingClientMetrics != NULL, STATUS_NULL_ARG);

    if (pSignalingClientMetrics->version > SIGNALING_CLIENT_METRICS_CURRENT_VERSION) {
        DLOGW("Invalid signaling client metrics version...setting to highest supported by default version %d",
              SIGNALING_CLIENT_METRICS_CURRENT_VERSION);
        pSignalingClientMetrics->version = SIGNALING_CLIENT_METRICS_CURRENT_VERSION;
    }

    // Interlock the threading due to data race possibility
    MUTEX_LOCK(pSignalingClient->diagnosticsLock);

    MEMSET(&pSignalingClientMetrics->signalingClientStats, 0x00, SIZEOF(pSignalingClientMetrics->signalingClientStats));

    switch (pSignalingClientMetrics->version) {
        case 1:
            pSignalingClientMetrics->signalingClientStats.getTokenCallTime = pSignalingClient->diagnostics.getTokenCallTime;
            pSignalingClientMetrics->signalingClientStats.describeCallTime = pSignalingClient->diagnostics.describeCallTime;
            pSignalingClientMetrics->signalingClientStats.describeMediaCallTime = pSignalingClient->diagnostics.describeMediaCallTime;
            pSignalingClientMetrics->signalingClientStats.createCallTime = pSignalingClient->diagnostics.createCallTime;
            pSignalingClientMetrics->signalingClientStats.getEndpointCallTime = pSignalingClient->diagnostics.getEndpointCallTime;
            pSignalingClientMetrics->signalingClientStats.getIceConfigCallTime = pSignalingClient->diagnostics.getIceConfigCallTime;
            pSignalingClientMetrics->signalingClientStats.connectCallTime = pSignalingClient->diagnostics.connectCallTime;
            pSignalingClientMetrics->signalingClientStats.createClientTime = pSignalingClient->diagnostics.createClientTime;
            pSignalingClientMetrics->signalingClientStats.fetchClientTime = pSignalingClient->diagnostics.fetchClientTime;
            pSignalingClientMetrics->signalingClientStats.connectClientTime = pSignalingClient->diagnostics.connectClientTime;
            pSignalingClientMetrics->signalingClientStats.joinSessionCallTime = pSignalingClient->diagnostics.joinSessionCallTime;
            pSignalingClientMetrics->signalingClientStats.offerToAnswerTime = pSignalingClient->diagnostics.offerToAnswerTime;
            pSignalingClientMetrics->signalingClientStats.answerTime = pSignalingClient->answerTime;
            pSignalingClientMetrics->signalingClientStats.offerReceivedTime = pSignalingClient->offerReceivedTime;
            pSignalingClientMetrics->signalingClientStats.describeChannelStartTime = pSignalingClient->diagnostics.describeChannelStartTime;
            pSignalingClientMetrics->signalingClientStats.describeChannelEndTime = pSignalingClient->diagnostics.describeChannelEndTime;
            pSignalingClientMetrics->signalingClientStats.getSignalingChannelEndpointStartTime =
                pSignalingClient->diagnostics.getSignalingChannelEndpointStartTime;
            pSignalingClientMetrics->signalingClientStats.getSignalingChannelEndpointEndTime =
                pSignalingClient->diagnostics.getSignalingChannelEndpointEndTime;
            pSignalingClientMetrics->signalingClientStats.getIceServerConfigStartTime = pSignalingClient->diagnostics.getIceServerConfigStartTime;
            pSignalingClientMetrics->signalingClientStats.getIceServerConfigEndTime = pSignalingClient->diagnostics.getIceServerConfigEndTime;
            pSignalingClientMetrics->signalingClientStats.getTokenStartTime = pSignalingClient->diagnostics.getTokenStartTime;
            pSignalingClientMetrics->signalingClientStats.getTokenEndTime = pSignalingClient->diagnostics.getTokenEndTime;
            pSignalingClientMetrics->signalingClientStats.createChannelStartTime = pSignalingClient->diagnostics.createChannelStartTime;
            pSignalingClientMetrics->signalingClientStats.createChannelEndTime = pSignalingClient->diagnostics.createChannelEndTime;
            pSignalingClientMetrics->signalingClientStats.connectStartTime = pSignalingClient->diagnostics.connectStartTime;
            pSignalingClientMetrics->signalingClientStats.connectEndTime = pSignalingClient->diagnostics.connectEndTime;
            pSignalingClientMetrics->signalingClientStats.joinSessionToOfferRecvTime = pSignalingClient->diagnostics.joinSessionToOfferRecvTime;
            /* fall-through */
        case 0:
            // Fill in the data structures according to the version of the requested structure
            pSignalingClientMetrics->signalingClientStats.signalingClientUptime = curTime - pSignalingClient->diagnostics.createTime;
            pSignalingClientMetrics->signalingClientStats.numberOfMessagesSent = (UINT32) pSignalingClient->diagnostics.numberOfMessagesSent;
            pSignalingClientMetrics->signalingClientStats.numberOfMessagesReceived = (UINT32) pSignalingClient->diagnostics.numberOfMessagesReceived;
            pSignalingClientMetrics->signalingClientStats.iceRefreshCount = (UINT32) pSignalingClient->diagnostics.iceRefreshCount;
            pSignalingClientMetrics->signalingClientStats.numberOfErrors = (UINT32) pSignalingClient->diagnostics.numberOfErrors;
            pSignalingClientMetrics->signalingClientStats.numberOfRuntimeErrors = (UINT32) pSignalingClient->diagnostics.numberOfRuntimeErrors;
            pSignalingClientMetrics->signalingClientStats.numberOfReconnects = (UINT32) pSignalingClient->diagnostics.numberOfReconnects;
            pSignalingClientMetrics->signalingClientStats.cpApiCallLatency = pSignalingClient->diagnostics.cpApiLatency;
            pSignalingClientMetrics->signalingClientStats.dpApiCallLatency = pSignalingClient->diagnostics.dpApiLatency;

            pSignalingClientMetrics->signalingClientStats.connectionDuration =
                ATOMIC_LOAD_BOOL(&pSignalingClient->connected) ? curTime - pSignalingClient->diagnostics.connectTime : 0;
            pSignalingClientMetrics->signalingClientStats.apiCallRetryCount = pSignalingClient->diagnostics.stateMachineRetryCount;
            /* fall-through */
        default:
            break;
    }
    MUTEX_UNLOCK(pSignalingClient->diagnosticsLock);

CleanUp:

    LEAVES();
    return retStatus;
}
