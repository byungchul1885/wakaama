/*******************************************************************************
 * Copyright (c) 2026 AMI Tech.
 * All rights reserved.
 *******************************************************************************/

#include "CUnit/CUnit.h"
#include "connection.h"
#include "internals.h"
#include "tests.h"
#include "helper/deferred_completion.h"
#ifdef WAKAAMA_TEST_FAULTS
#include "helper/faults.h"
#endif

#include <string.h>

#if defined(LWM2M_CLIENT_MODE) && !defined(LWM2M_VERSION_1_0)

int registration_test_add_shared_update_transactions(lwm2m_context_t *contextP,
                                                      lwm2m_server_t *serverP,
                                                      void *sessionH);

typedef struct
{
    unsigned int calls;
    unsigned int writeCalls;
    unsigned int createCalls;
    unsigned int deleteCalls;
    lwm2m_deferred_request_id_t requestId;
    uint8_t callbackResult;
    uint8_t writeResult;
    uint8_t createResult;
    uint8_t deleteResult;
    int deferResult;
    int tokenCopyResult;
    int contentFormatResult;
    int identityResult;
    uint8_t token[LWM2M_COAP_TOKEN_MAX_LEN];
    size_t tokenLength;
    bool hasContentFormat;
    lwm2m_media_type_t contentFormat;
    uint16_t serverShortId;
    uint64_t sessionGeneration;
    uint16_t messageId;
    lwm2m_list_t createdInstance;
    lwm2m_server_t *serverP;
    bool closeSessionOnWrite;
    bool reenterDeleteOnWrite;
    bool attemptDeferOnWrite;
    int mutationDeferResult;
    int nestedResult;
    uint16_t nestedMessageId;
    uint16_t restoredMessageId;
    const uint8_t *expectedPayload;
    size_t expectedPayloadLength;
} execute_state_t;

typedef struct
{
    unsigned int calls;
    lwm2m_server_t *serverP;
} abort_state_t;

static void prv_capture_request(lwm2m_context_t *contextP, execute_state_t *stateP)
{
    stateP->tokenCopyResult =
        lwm2m_copy_current_request_token(contextP,
                                         stateP->token,
                                         sizeof(stateP->token),
                                         &stateP->tokenLength);
    stateP->contentFormatResult =
        lwm2m_get_current_request_content_format(contextP,
                                                 &stateP->hasContentFormat,
                                                 &stateP->contentFormat);
    stateP->identityResult =
        lwm2m_get_current_request_identity(contextP,
                                           &stateP->serverShortId,
                                           &stateP->sessionGeneration,
                                           &stateP->messageId);
}

static void prv_aborted_transaction(lwm2m_context_t *contextP,
                                    lwm2m_transaction_t *transactionP,
                                    void *message)
{
    abort_state_t *state = (abort_state_t *)transactionP->userData;

    (void)contextP;
    CU_ASSERT_PTR_NULL(message);
    CU_ASSERT_PTR_NOT_NULL_FATAL(state);
    CU_ASSERT_PTR_NULL(state->serverP->sessionH);
    state->calls++;
}

static uint8_t prv_execute(lwm2m_context_t *contextP,
                           uint16_t instanceId,
                           uint16_t resourceId,
                           uint8_t *buffer,
                           int length,
                           lwm2m_object_t *objectP)
{
    execute_state_t *state = (execute_state_t *)objectP->userData;

    CU_ASSERT_EQUAL(instanceId, 0);
    CU_ASSERT_EQUAL(resourceId, 103);
    CU_ASSERT_EQUAL(length, state->expectedPayloadLength);
    if (state->expectedPayloadLength > 0U)
        CU_ASSERT_NSTRING_EQUAL(buffer, state->expectedPayload, state->expectedPayloadLength);
    state->calls++;
    prv_capture_request(contextP, state);
    state->deferResult = lwm2m_defer_current_request(contextP, &state->requestId);
    if (state->deferResult != NO_ERROR)
        return (uint8_t)state->deferResult;
    return state->callbackResult;
}

static uint8_t prv_write(lwm2m_context_t *contextP,
                         uint16_t instanceId,
                         int numData,
                         lwm2m_data_t *dataArray,
                         lwm2m_object_t *objectP,
                         lwm2m_write_type_t writeType)
{
    execute_state_t *state = (execute_state_t *)objectP->userData;

    (void)instanceId;
    (void)numData;
    (void)dataArray;
    (void)writeType;
    state->writeCalls++;
    prv_capture_request(contextP, state);
    if (state->attemptDeferOnWrite)
        state->mutationDeferResult = lwm2m_defer_current_request(contextP, &state->requestId);
    if (state->reenterDeleteOnWrite)
    {
        lwm2m_uri_t nestedUri;
        coap_packet_t nestedMessage;
        coap_packet_t nestedResponse;

        LWM2M_URI_RESET(&nestedUri);
        nestedUri.objectId = objectP->objID;
        nestedUri.instanceId = instanceId;
        memset(&nestedMessage, 0, sizeof(nestedMessage));
        memset(&nestedResponse, 0, sizeof(nestedResponse));
        coap_init_message(&nestedMessage, COAP_TYPE_CON, COAP_DELETE, 0x8F02);
        state->nestedResult = dm_handleRequest(contextP,
                                               &nestedUri,
                                               state->serverP,
                                               &nestedMessage,
                                               &nestedResponse);
        state->nestedMessageId = state->messageId;
        prv_capture_request(contextP, state);
        state->restoredMessageId = state->messageId;
        coap_free_header(&nestedMessage);
        coap_free_header(&nestedResponse);
    }
    if (state->closeSessionOnWrite)
    {
        lwm2m_close_server_session(contextP, state->serverP);
        prv_capture_request(contextP, state);
    }
    return state->writeResult == NO_ERROR ? COAP_204_CHANGED : state->writeResult;
}

static uint8_t prv_create(lwm2m_context_t *contextP,
                          uint16_t instanceId,
                          int numData,
                          lwm2m_data_t *dataArray,
                          lwm2m_object_t *objectP)
{
    execute_state_t *state = (execute_state_t *)objectP->userData;

    (void)numData;
    (void)dataArray;
    memset(&state->createdInstance, 0, sizeof(state->createdInstance));
    state->createdInstance.id = instanceId;
    objectP->instanceList = LWM2M_LIST_ADD(objectP->instanceList, &state->createdInstance);
    state->createCalls++;
    prv_capture_request(contextP, state);
    return state->createResult == NO_ERROR ? COAP_201_CREATED : state->createResult;
}

static uint8_t prv_delete(lwm2m_context_t *contextP,
                          uint16_t instanceId,
                          lwm2m_object_t *objectP)
{
    execute_state_t *state = (execute_state_t *)objectP->userData;

    CU_ASSERT_EQUAL(instanceId, 0U);
    state->deleteCalls++;
    prv_capture_request(contextP, state);
    return state->deleteResult == NO_ERROR ? COAP_202_DELETED : state->deleteResult;
}

static lwm2m_context_t *prv_context(lwm2m_server_t *serverP,
                                    lwm2m_object_t *objectP,
                                    lwm2m_list_t *instanceP,
                                    execute_state_t *stateP)
{
    lwm2m_context_t *contextP = lwm2m_init(NULL);

    CU_ASSERT_PTR_NOT_NULL_FATAL(contextP);
    memset(serverP, 0, sizeof(*serverP));
    serverP->shortID = 1;
    serverP->sessionGeneration = 1U;
    serverP->status = STATE_REGISTERED;
    serverP->sessionH = (void *)(uintptr_t)1;
    contextP->serverList = serverP;
    stateP->serverP = serverP;

    memset(instanceP, 0, sizeof(*instanceP));
    memset(objectP, 0, sizeof(*objectP));
    objectP->objID = 27341;
    objectP->instanceList = instanceP;
    objectP->writeFunc = prv_write;
    objectP->executeFunc = prv_execute;
    objectP->createFunc = prv_create;
    objectP->deleteFunc = prv_delete;
    objectP->userData = stateP;
    contextP->objectList = objectP;
    return contextP;
}

static void prv_message(coap_packet_t *message, uint16_t mid)
{
    static uint8_t token[] = {'t', 'r', 'i', 'g'};

    coap_init_message(message, COAP_TYPE_CON, COAP_POST, mid);
    coap_set_header_token(message, token, sizeof(token));
}

static void prv_message_without_token(coap_packet_t *message, uint16_t mid)
{
    coap_init_message(message, COAP_TYPE_CON, COAP_POST, mid);
}

static void prv_uri(lwm2m_uri_t *uriP)
{
    LWM2M_URI_RESET(uriP);
    uriP->objectId = 27341;
    uriP->instanceId = 0;
    uriP->resourceId = 103;
}

static bool prv_metering_only_registration_filter(lwm2m_context_t *contextP,
                                                   uint16_t shortServerId,
                                                   const lwm2m_object_t *objectP,
                                                   const lwm2m_list_t *instanceP,
                                                   void *userData)
{
    (void)contextP;
    (void)userData;

    return shortServerId == 1U
        && objectP != NULL
        && objectP->objID == 27345U
        && instanceP != NULL
        && instanceP->id == 0U;
}

static void instance_mutations_update_only_servers_exposing_instance(void)
{
    static const uint8_t createPayload[] = {0xC1, 0x00, 0x01};
    lwm2m_server_t meteringServer;
    lwm2m_server_t dmsServer;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t state = {0};
    lwm2m_context_t *contextP = prv_context(&meteringServer, &object, &instance, &state);
    lwm2m_uri_t uri;
    coap_packet_t message;
    coap_packet_t response;

    object.objID = 27345U;
    memset(&dmsServer, 0, sizeof(dmsServer));
    dmsServer.shortID = 2U;
    dmsServer.status = STATE_REGISTERED;
    meteringServer.next = &dmsServer;
    lwm2m_set_registration_object_filter(contextP,
                                         prv_metering_only_registration_filter,
                                         NULL);

    LWM2M_URI_RESET(&uri);
    uri.objectId = object.objID;
    uri.instanceId = 0U;
    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    coap_init_message(&message, COAP_TYPE_CON, COAP_DELETE, 0x8000);
    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &meteringServer, &message, &response),
                    COAP_202_DELETED);
    CU_ASSERT_EQUAL(meteringServer.status, STATE_REG_FULL_UPDATE_NEEDED);
    CU_ASSERT_EQUAL(dmsServer.status, STATE_REGISTERED);
    coap_free_header(&message);
    coap_free_header(&response);

    meteringServer.status = STATE_REGISTERED;
    object.instanceList = NULL;
    LWM2M_URI_RESET(&uri);
    uri.objectId = object.objID;
    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    coap_init_message(&message, COAP_TYPE_CON, COAP_POST, 0x8001);
    coap_set_header_content_type(&message, LWM2M_CONTENT_TLV);
    coap_set_payload(&message, (uint8_t *)createPayload, sizeof(createPayload));
    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &meteringServer, &message, &response),
                    COAP_201_CREATED);
    CU_ASSERT_EQUAL(meteringServer.status, STATE_REG_FULL_UPDATE_NEEDED);
    CU_ASSERT_EQUAL(dmsServer.status, STATE_REGISTERED);
    coap_free_header(&message);
    coap_free_header(&response);

    object.instanceList = NULL;
    meteringServer.next = NULL;
    contextP->serverList = NULL;
    contextP->objectList = NULL;
    lwm2m_close(contextP);
}

static void prv_assert_request_inactive(lwm2m_context_t *contextP)
{
    uint8_t token[LWM2M_COAP_TOKEN_MAX_LEN];
    size_t tokenLength = 0U;
    bool hasContentFormat = false;
    lwm2m_media_type_t format = LWM2M_CONTENT_TEXT;
    uint16_t serverShortId = 0U;
    uint64_t sessionGeneration = 0U;
    uint16_t messageId = 0U;

    CU_ASSERT_EQUAL(lwm2m_copy_current_request_token(contextP,
                                                     token,
                                                     sizeof(token),
                                                     &tokenLength),
                    COAP_400_BAD_REQUEST);
    CU_ASSERT_EQUAL(lwm2m_get_current_request_content_format(contextP,
                                                             &hasContentFormat,
                                                             &format),
                    COAP_400_BAD_REQUEST);
    CU_ASSERT_EQUAL(lwm2m_get_current_request_identity(contextP,
                                                       &serverShortId,
                                                       &sessionGeneration,
                                                       &messageId),
                    COAP_400_BAD_REQUEST);
}

static void prv_assert_captured_request(const execute_state_t *stateP,
                                        const uint8_t *token,
                                        size_t tokenLength,
                                        bool hasContentFormat,
                                        lwm2m_media_type_t format,
                                        uint16_t messageId)
{
    CU_ASSERT_EQUAL(stateP->tokenCopyResult, NO_ERROR);
    CU_ASSERT_EQUAL(stateP->tokenLength, tokenLength);
    if (tokenLength > 0U)
        CU_ASSERT_NSTRING_EQUAL(stateP->token, token, tokenLength);
    CU_ASSERT_EQUAL(stateP->contentFormatResult, NO_ERROR);
    CU_ASSERT_EQUAL(stateP->hasContentFormat, hasContentFormat);
    CU_ASSERT_EQUAL(stateP->contentFormat, format);
    CU_ASSERT_EQUAL(stateP->identityResult, NO_ERROR);
    CU_ASSERT_EQUAL(stateP->serverShortId, 1U);
    CU_ASSERT_EQUAL(stateP->sessionGeneration, 1U);
    CU_ASSERT_EQUAL(stateP->messageId, messageId);
}

static void mutation_callbacks_expose_borrowed_request_metadata(void)
{
    static const uint8_t createToken[] = {'c', 'r', 't'};
    static const uint8_t writeToken[] = {'w', 'r'};
    static const uint8_t createPayload[] = {0xC1, 0x00, 0x01};
    static const uint8_t writePayload[] = {0xC1, 0x67, 0x01};
    lwm2m_server_t server;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t state = {0};
    lwm2m_context_t *contextP = prv_context(&server, &object, &instance, &state);
    lwm2m_uri_t uri;
    coap_packet_t message;
    coap_packet_t response;

    object.instanceList = NULL;
    LWM2M_URI_RESET(&uri);
    uri.objectId = object.objID;
    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    coap_init_message(&message, COAP_TYPE_CON, COAP_POST, 0x8100);
    coap_set_header_token(&message, createToken, sizeof(createToken));
    coap_set_header_content_type(&message, LWM2M_CONTENT_TLV);
    coap_set_payload(&message, (uint8_t *)createPayload, sizeof(createPayload));
    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &message, &response),
                    COAP_201_CREATED);
    CU_ASSERT_EQUAL(state.createCalls, 1U);
    prv_assert_captured_request(&state,
                                createToken,
                                sizeof(createToken),
                                true,
                                LWM2M_CONTENT_TLV,
                                0x8100U);
    prv_assert_request_inactive(contextP);
    coap_free_header(&message);
    coap_free_header(&response);

    LWM2M_URI_RESET(&uri);
    uri.objectId = object.objID;
    uri.instanceId = 0U;
    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    coap_init_message(&message, COAP_TYPE_CON, COAP_PUT, 0x8101);
    coap_set_header_token(&message, writeToken, sizeof(writeToken));
    coap_set_header_content_type(&message, LWM2M_CONTENT_TLV);
    coap_set_payload(&message, (uint8_t *)writePayload, sizeof(writePayload));
    state.attemptDeferOnWrite = true;
    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &message, &response),
                    COAP_204_CHANGED);
    CU_ASSERT_EQUAL(state.writeCalls, 1U);
    CU_ASSERT_EQUAL(state.mutationDeferResult, COAP_400_BAD_REQUEST);
    prv_assert_captured_request(&state,
                                writeToken,
                                sizeof(writeToken),
                                true,
                                LWM2M_CONTENT_TLV,
                                0x8101U);
    prv_assert_request_inactive(contextP);
    coap_free_header(&message);
    coap_free_header(&response);

    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    coap_init_message(&message, COAP_TYPE_CON, COAP_DELETE, 0x8102);
    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &message, &response),
                    COAP_202_DELETED);
    CU_ASSERT_EQUAL(state.deleteCalls, 1U);
    prv_assert_captured_request(&state,
                                NULL,
                                0U,
                                false,
                                LWM2M_CONTENT_TLV,
                                0x8102U);
    prv_assert_request_inactive(contextP);

    coap_free_header(&message);
    coap_free_header(&response);
    object.instanceList = NULL;
    contextP->serverList = NULL;
    contextP->objectList = NULL;
    lwm2m_close(contextP);
}

static void mutation_callback_failure_restores_inactive_scope(void)
{
    static const uint8_t token[] = {'f', 'a', 'i', 'l'};
    static const uint8_t payload[] = {0xC1, 0x67, 0x01};
    lwm2m_server_t server;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t state = {.writeResult = COAP_503_SERVICE_UNAVAILABLE};
    lwm2m_context_t *contextP = prv_context(&server, &object, &instance, &state);
    lwm2m_uri_t uri;
    coap_packet_t message;
    coap_packet_t response;

    LWM2M_URI_RESET(&uri);
    uri.objectId = object.objID;
    uri.instanceId = 0U;
    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    coap_init_message(&message, COAP_TYPE_CON, COAP_PUT, 0x8200);
    coap_set_header_token(&message, token, sizeof(token));
    coap_set_header_content_type(&message, LWM2M_CONTENT_TLV);
    coap_set_payload(&message, (uint8_t *)payload, sizeof(payload));
    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &message, &response),
                    COAP_503_SERVICE_UNAVAILABLE);
    prv_assert_captured_request(&state,
                                token,
                                sizeof(token),
                                true,
                                LWM2M_CONTENT_TLV,
                                0x8200U);
    prv_assert_request_inactive(contextP);

    coap_free_header(&message);
    coap_free_header(&response);
    contextP->serverList = NULL;
    contextP->objectList = NULL;
    lwm2m_close(contextP);
}

static void nested_mutation_callback_restores_outer_scope(void)
{
    static const uint8_t token[] = {'o', 'u', 't'};
    static const uint8_t payload[] = {0xC1, 0x67, 0x01};
    lwm2m_server_t server;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t state = {.reenterDeleteOnWrite = true};
    lwm2m_context_t *contextP = prv_context(&server, &object, &instance, &state);
    lwm2m_uri_t uri;
    coap_packet_t message;
    coap_packet_t response;

    LWM2M_URI_RESET(&uri);
    uri.objectId = object.objID;
    uri.instanceId = 0U;
    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    coap_init_message(&message, COAP_TYPE_CON, COAP_PUT, 0x8F01);
    coap_set_header_token(&message, token, sizeof(token));
    coap_set_header_content_type(&message, LWM2M_CONTENT_TLV);
    coap_set_payload(&message, (uint8_t *)payload, sizeof(payload));
    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &message, &response),
                    COAP_204_CHANGED);
    CU_ASSERT_EQUAL(state.nestedResult, COAP_202_DELETED);
    CU_ASSERT_EQUAL(state.deleteCalls, 1U);
    CU_ASSERT_EQUAL(state.nestedMessageId, 0x8F02U);
    CU_ASSERT_EQUAL(state.restoredMessageId, 0x8F01U);
    prv_assert_captured_request(&state,
                                token,
                                sizeof(token),
                                true,
                                LWM2M_CONTENT_TLV,
                                0x8F01U);
    prv_assert_request_inactive(contextP);

    coap_free_header(&message);
    coap_free_header(&response);
    contextP->serverList = NULL;
    contextP->objectList = NULL;
    lwm2m_close(contextP);
}

static void closing_session_inside_callback_keeps_copied_identity_safe(void)
{
    static const uint8_t token[] = {'c', 'l', 'o', 's', 'e'};
    static const uint8_t payload[] = {0xC1, 0x67, 0x01};
    lwm2m_server_t server;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t state = {.closeSessionOnWrite = true};
    lwm2m_context_t *contextP = prv_context(&server, &object, &instance, &state);
    lwm2m_uri_t uri;
    coap_packet_t message;
    coap_packet_t response;

    LWM2M_URI_RESET(&uri);
    uri.objectId = object.objID;
    uri.instanceId = 0U;
    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    coap_init_message(&message, COAP_TYPE_CON, COAP_PUT, 0x8300);
    coap_set_header_token(&message, token, sizeof(token));
    coap_set_header_content_type(&message, LWM2M_CONTENT_TLV);
    coap_set_payload(&message, (uint8_t *)payload, sizeof(payload));
    test_reset_close_connection_count();
    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &message, &response),
                    COAP_204_CHANGED);
    CU_ASSERT_PTR_NULL(server.sessionH);
    CU_ASSERT_EQUAL(test_get_close_connection_count(), 1U);
    prv_assert_captured_request(&state,
                                token,
                                sizeof(token),
                                true,
                                LWM2M_CONTENT_TLV,
                                0x8300U);
    prv_assert_request_inactive(contextP);

    coap_free_header(&message);
    coap_free_header(&response);
    contextP->serverList = NULL;
    contextP->objectList = NULL;
    lwm2m_close(contextP);
}

#ifdef WAKAAMA_TEST_FAULTS
static const void *prv_pending_deferred(lwm2m_context_t *contextP)
{
    return contextP->deferredRequestList;
}
#endif

static void deferred_execute_deduplicates_and_completes(void)
{
    lwm2m_server_t server;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t state = {.callbackResult = COAP_IGNORE};
    lwm2m_context_t *contextP = prv_context(&server, &object, &instance, &state);
    lwm2m_uri_t uri;
    coap_packet_t message;
    coap_packet_t response;
    coap_packet_t finalResponse;
    size_t responseLength;
    uint8_t *responseBuffer;

    prv_uri(&uri);
    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    prv_message(&message, 0x2468);

    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &message, &response), NO_ERROR);
    CU_ASSERT_EQUAL(state.calls, 1);
    CU_ASSERT_EQUAL(state.writeCalls, 0);
    CU_ASSERT_NOT_EQUAL(state.requestId, 0);
    CU_ASSERT_EQUAL(state.tokenCopyResult, NO_ERROR);
    CU_ASSERT_EQUAL(state.tokenLength, 4U);
    CU_ASSERT_NSTRING_EQUAL(state.token, "trig", 4U);
    CU_ASSERT_EQUAL(state.contentFormatResult, NO_ERROR);
    CU_ASSERT_FALSE(state.hasContentFormat);
    CU_ASSERT_EQUAL(state.identityResult, NO_ERROR);
    CU_ASSERT_EQUAL(state.serverShortId, 1U);
    CU_ASSERT_EQUAL(state.sessionGeneration, 1U);
    CU_ASSERT_EQUAL(state.messageId, 0x2468U);
    CU_ASSERT_EQUAL(response.type, COAP_TYPE_ACK);
    CU_ASSERT_EQUAL(response.code, COAP_EMPTY_MESSAGE_CODE);
    CU_ASSERT_EQUAL(response.mid, 0x2468);
    CU_ASSERT_EQUAL(lwm2m_copy_current_request_token(contextP,
                                                     state.token,
                                                     sizeof(state.token),
                                                     &state.tokenLength),
                    COAP_400_BAD_REQUEST);
    CU_ASSERT_EQUAL(lwm2m_get_current_request_content_format(contextP,
                                                             &state.hasContentFormat,
                                                             &state.contentFormat),
                    COAP_400_BAD_REQUEST);
    CU_ASSERT_EQUAL(lwm2m_get_current_request_identity(contextP,
                                                       &state.serverShortId,
                                                       &state.sessionGeneration,
                                                       &state.messageId),
                    COAP_400_BAD_REQUEST);

    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &message, &response), NO_ERROR);
    CU_ASSERT_EQUAL(state.calls, 1);

#ifdef WAKAAMA_TEST_FAULTS
    test_deferred_completion_failures(contextP, state.requestId, lwm2m_complete_deferred_request,
                                     prv_pending_deferred, server.sessionH);
#endif
    CU_ASSERT_EQUAL(lwm2m_complete_deferred_request(contextP, state.requestId, COAP_204_CHANGED), NO_ERROR);
    CU_ASSERT_EQUAL(lwm2m_complete_deferred_request(contextP, state.requestId, COAP_204_CHANGED), COAP_404_NOT_FOUND);

    responseBuffer = test_get_response_buffer(&responseLength);
    memset(&finalResponse, 0, sizeof(finalResponse));
    CU_ASSERT_EQUAL(coap_parse_message(&finalResponse, responseBuffer, (uint16_t)responseLength), NO_ERROR);
    CU_ASSERT_EQUAL(finalResponse.type, COAP_TYPE_CON);
    CU_ASSERT_EQUAL(finalResponse.code, COAP_204_CHANGED);
    CU_ASSERT_EQUAL(finalResponse.token_len, 4);
    CU_ASSERT_NSTRING_EQUAL(finalResponse.token, "trig", 4);

    coap_free_header(&finalResponse);
    coap_free_header(&message);
    coap_free_header(&response);
    contextP->serverList = NULL;
    contextP->objectList = NULL;
    lwm2m_close(contextP);
}

static void non_deferred_result_cancels_pending_request(void)
{
    lwm2m_server_t server;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t state = {.callbackResult = COAP_503_SERVICE_UNAVAILABLE};
    lwm2m_context_t *contextP = prv_context(&server, &object, &instance, &state);
    lwm2m_uri_t uri;
    coap_packet_t message;
    coap_packet_t response;

    prv_uri(&uri);
    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    prv_message(&message, 0x1357);

    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &message, &response),
                    COAP_503_SERVICE_UNAVAILABLE);
    CU_ASSERT_EQUAL(state.calls, 1);
    CU_ASSERT_PTR_NULL(contextP->deferredRequestList);
    CU_ASSERT_EQUAL(lwm2m_cancel_deferred_request(contextP, state.requestId), COAP_404_NOT_FOUND);

    coap_free_header(&message);
    coap_free_header(&response);
    contextP->serverList = NULL;
    contextP->objectList = NULL;
    lwm2m_close(contextP);
}

static void senml_json_resource_post_uses_execute(void)
{
    static const uint8_t payload[] = "[{\"n\":\"/27341/0/103\",\"vs\":\"00000000000\"}]";
    lwm2m_server_t server;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t state = {
        .callbackResult = COAP_204_CHANGED,
        .expectedPayload = payload,
        .expectedPayloadLength = sizeof(payload) - 1U,
    };
    lwm2m_context_t *contextP = prv_context(&server, &object, &instance, &state);
    lwm2m_uri_t uri;
    coap_packet_t message;
    coap_packet_t response;

    prv_uri(&uri);
    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    prv_message(&message, 0x1111);
    coap_set_header_content_type(&message, LWM2M_CONTENT_SENML_JSON);
    coap_set_payload(&message, (uint8_t *)payload, sizeof(payload) - 1U);

    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &message, &response),
                    COAP_204_CHANGED);
    CU_ASSERT_EQUAL(state.calls, 1U);
    CU_ASSERT_EQUAL(state.writeCalls, 0U);
    CU_ASSERT_EQUAL(state.tokenCopyResult, NO_ERROR);
    CU_ASSERT_EQUAL(state.tokenLength, 4U);
    CU_ASSERT_NSTRING_EQUAL(state.token, "trig", 4U);
    CU_ASSERT_EQUAL(state.contentFormatResult, NO_ERROR);
    CU_ASSERT_TRUE(state.hasContentFormat);
    CU_ASSERT_EQUAL(state.contentFormat, LWM2M_CONTENT_SENML_JSON);
    CU_ASSERT_PTR_NULL(contextP->deferredRequestList);

    coap_free_header(&message);
    coap_free_header(&response);
    contextP->serverList = NULL;
    contextP->objectList = NULL;
    lwm2m_close(contextP);
}

static void explicit_empty_token_is_preserved(void)
{
    lwm2m_server_t server;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t state = {.callbackResult = COAP_IGNORE};
    lwm2m_context_t *contextP = prv_context(&server, &object, &instance, &state);
    lwm2m_uri_t uri;
    coap_packet_t message;
    coap_packet_t response;
    coap_packet_t finalResponse;
    size_t responseLength;
    uint8_t *responseBuffer;

    prv_uri(&uri);
    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    prv_message_without_token(&message, 0x2222);

    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &message, &response), NO_ERROR);
    CU_ASSERT_EQUAL(state.calls, 1U);
    CU_ASSERT_EQUAL(state.writeCalls, 0U);
    CU_ASSERT_EQUAL(state.tokenCopyResult, NO_ERROR);
    CU_ASSERT_EQUAL(state.tokenLength, 0U);
    CU_ASSERT_EQUAL(state.contentFormatResult, NO_ERROR);
    CU_ASSERT_FALSE(state.hasContentFormat);
    CU_ASSERT_NOT_EQUAL(state.requestId, 0U);
    CU_ASSERT_EQUAL(lwm2m_complete_deferred_request(contextP, state.requestId, COAP_204_CHANGED),
                    NO_ERROR);

    responseBuffer = test_get_response_buffer(&responseLength);
    memset(&finalResponse, 0, sizeof(finalResponse));
    CU_ASSERT_EQUAL(coap_parse_message(&finalResponse, responseBuffer, (uint16_t)responseLength),
                    NO_ERROR);
    CU_ASSERT_EQUAL(finalResponse.code, COAP_204_CHANGED);
    CU_ASSERT_EQUAL(finalResponse.token_len, 0U);

    coap_free_header(&finalResponse);
    coap_free_header(&message);
    coap_free_header(&response);
    contextP->serverList = NULL;
    contextP->objectList = NULL;
    lwm2m_close(contextP);
}

static void concurrent_empty_token_is_rejected(void)
{
    lwm2m_server_t server;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t state = {.callbackResult = COAP_IGNORE};
    lwm2m_context_t *contextP = prv_context(&server, &object, &instance, &state);
    lwm2m_uri_t uri;
    coap_packet_t first;
    coap_packet_t second;
    coap_packet_t response;

    prv_uri(&uri);
    memset(&first, 0, sizeof(first));
    memset(&second, 0, sizeof(second));
    memset(&response, 0, sizeof(response));
    prv_message_without_token(&first, 0x3333);
    prv_message_without_token(&second, 0x3334);

    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &first, &response), NO_ERROR);
    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &second, &response),
                    COAP_412_PRECONDITION_FAILED);
    CU_ASSERT_EQUAL(state.calls, 2U);
    CU_ASSERT_EQUAL(state.deferResult, COAP_412_PRECONDITION_FAILED);
    CU_ASSERT_EQUAL(state.writeCalls, 0U);

    CU_ASSERT_EQUAL(lwm2m_cancel_deferred_request(contextP, state.requestId), NO_ERROR);
    coap_free_header(&first);
    coap_free_header(&second);
    coap_free_header(&response);
    contextP->serverList = NULL;
    contextP->objectList = NULL;
    lwm2m_close(contextP);
}

static void empty_token_request_is_scoped_to_session_generation(void)
{
    lwm2m_server_t server;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t state = {.callbackResult = COAP_IGNORE};
    lwm2m_context_t *contextP = prv_context(&server, &object, &instance, &state);
    lwm2m_uri_t uri;
    coap_packet_t first;
    coap_packet_t second;
    coap_packet_t response;
    lwm2m_deferred_request_id_t firstRequestId;

    prv_uri(&uri);
    memset(&first, 0, sizeof(first));
    memset(&second, 0, sizeof(second));
    memset(&response, 0, sizeof(response));
    prv_message_without_token(&first, 0x4444);
    prv_message_without_token(&second, 0x4444);

    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &first, &response), NO_ERROR);
    firstRequestId = state.requestId;
    CU_ASSERT_NOT_EQUAL(firstRequestId, 0U);
    CU_ASSERT_EQUAL(state.sessionGeneration, 1U);

    server.sessionGeneration = 2U;
    server.sessionH = (void *)(uintptr_t)2;
    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &second, &response), NO_ERROR);
    CU_ASSERT_EQUAL(state.calls, 2U);
    CU_ASSERT_EQUAL(state.deferResult, NO_ERROR);
    CU_ASSERT_EQUAL(state.sessionGeneration, 2U);
    CU_ASSERT_EQUAL(state.messageId, 0x4444U);
    CU_ASSERT_NOT_EQUAL(state.requestId, firstRequestId);

    CU_ASSERT_EQUAL(lwm2m_complete_deferred_request(contextP,
                                                    firstRequestId,
                                                    COAP_204_CHANGED),
                    COAP_404_NOT_FOUND);
    CU_ASSERT_EQUAL(lwm2m_complete_deferred_request(contextP,
                                                    state.requestId,
                                                    COAP_204_CHANGED),
                    NO_ERROR);

    coap_free_header(&first);
    coap_free_header(&second);
    coap_free_header(&response);
    contextP->serverList = NULL;
    contextP->objectList = NULL;
    lwm2m_close(contextP);
}

static void closing_server_session_aborts_owned_work_before_raw_close(void)
{
    lwm2m_server_t server;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t executeState = {.callbackResult = COAP_IGNORE};
    abort_state_t abortState = {.serverP = &server};
    lwm2m_context_t *contextP = prv_context(&server, &object, &instance, &executeState);
    lwm2m_uri_t uri;
    coap_packet_t message;
    coap_packet_t response;
    lwm2m_deferred_request_id_t requestId;
    lwm2m_transaction_t *firstP;
    lwm2m_transaction_t *secondP;
    lwm2m_transaction_t *otherP;
    static const uint8_t firstBlock[16] = {'o', 'l', 'd'};
    static const uint8_t secondBlock[] = {'n', 'e', 'w'};
    uint8_t *blockOutput = NULL;
    size_t blockOutputLength = 0U;

    prv_uri(&uri);
    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    prv_message_without_token(&message, 0x5151);
    CU_ASSERT_EQUAL(dm_handleRequest(contextP, &uri, &server, &message, &response),
                    NO_ERROR);
    requestId = executeState.requestId;

    firstP = transaction_new(server.sessionH, COAP_GET, NULL, NULL, 0x1001, 0, NULL);
    secondP = transaction_new(server.sessionH, COAP_GET, NULL, NULL, 0x1002, 0, NULL);
    otherP = transaction_new((void *)(uintptr_t)2,
                             COAP_GET,
                             NULL,
                             NULL,
                             0x1003,
                             0,
                             NULL);
    CU_ASSERT_PTR_NOT_NULL_FATAL(firstP);
    CU_ASSERT_PTR_NOT_NULL_FATAL(secondP);
    CU_ASSERT_PTR_NOT_NULL_FATAL(otherP);
    firstP->callback = prv_aborted_transaction;
    firstP->userData = &abortState;
    secondP->callback = prv_aborted_transaction;
    secondP->userData = &abortState;
    contextP->transactionList =
        (lwm2m_transaction_t *)LWM2M_LIST_ADD(contextP->transactionList, firstP);
    contextP->transactionList =
        (lwm2m_transaction_t *)LWM2M_LIST_ADD(contextP->transactionList, secondP);
    contextP->transactionList =
        (lwm2m_transaction_t *)LWM2M_LIST_ADD(contextP->transactionList, otherP);

#ifdef LWM2M_RAW_BLOCK1_REQUESTS
    CU_ASSERT_EQUAL(coap_block1_handler(&server.blockData,
                                        "/27341/0/103",
                                        NULL,
                                        0,
                                        0x5151,
                                        firstBlock,
                                        sizeof(firstBlock),
                                        16,
                                        0,
                                        true,
                                        false,
                                        &blockOutput,
                                        &blockOutputLength),
                    COAP_231_CONTINUE);
#else
    CU_ASSERT_EQUAL(coap_block1_handler(&server.blockData,
                                        "/27341/0/103",
                                        NULL,
                                        0,
                                        0x5151,
                                        firstBlock,
                                        sizeof(firstBlock),
                                        16,
                                        0,
                                        true,
                                        &blockOutput,
                                        &blockOutputLength),
                    COAP_231_CONTINUE);
#endif
    CU_ASSERT_PTR_NOT_NULL(server.blockData);

    test_reset_close_connection_count();
    lwm2m_close_server_session(contextP, &server);
    CU_ASSERT_PTR_NULL(server.sessionH);
    CU_ASSERT_PTR_NULL(server.blockData);
    CU_ASSERT_EQUAL(abortState.calls, 2U);
    CU_ASSERT_PTR_EQUAL(contextP->transactionList, otherP);
    CU_ASSERT_EQUAL(test_get_close_connection_count(), 1U);
    CU_ASSERT_EQUAL(lwm2m_complete_deferred_request(contextP,
                                                    requestId,
                                                    COAP_204_CHANGED),
                    COAP_404_NOT_FOUND);

    lwm2m_close_server_session(contextP, &server);
    CU_ASSERT_EQUAL(test_get_close_connection_count(), 1U);

    server.sessionH = (void *)(uintptr_t)3;
#ifdef LWM2M_RAW_BLOCK1_REQUESTS
    CU_ASSERT_EQUAL(coap_block1_handler(&server.blockData,
                                        "/27341/0/103",
                                        NULL,
                                        0,
                                        0x5152,
                                        secondBlock,
                                        sizeof(secondBlock),
                                        16,
                                        1,
                                        false,
                                        false,
                                        &blockOutput,
                                        &blockOutputLength),
                    COAP_408_REQ_ENTITY_INCOMPLETE);
#else
    CU_ASSERT_EQUAL(coap_block1_handler(&server.blockData,
                                        "/27341/0/103",
                                        NULL,
                                        0,
                                        0x5152,
                                        secondBlock,
                                        sizeof(secondBlock),
                                        16,
                                        1,
                                        false,
                                        &blockOutput,
                                        &blockOutputLength),
                    COAP_408_REQ_ENTITY_INCOMPLETE);
#endif
    CU_ASSERT_PTR_NULL(server.blockData);
    server.sessionH = NULL;

    transaction_remove(contextP, otherP);
    coap_free_header(&message);
    coap_free_header(&response);
    contextP->serverList = NULL;
    contextP->objectList = NULL;
    lwm2m_close(contextP);
}

static void closing_server_session_releases_shared_registration_update_data(void)
{
    lwm2m_context_t *contextP = lwm2m_init(NULL);
    lwm2m_server_t server;

    CU_ASSERT_PTR_NOT_NULL_FATAL(contextP);
    memset(&server, 0, sizeof(server));
    server.shortID = 1U;
    server.sessionH = (void *)(uintptr_t)1;
    server.sessionGeneration = 9U;
    server.status = STATE_REG_UPDATE_PENDING;
    contextP->serverList = &server;
    CU_ASSERT_EQUAL(registration_test_add_shared_update_transactions(contextP,
                                                                      &server,
                                                                      server.sessionH),
                    0);
    CU_ASSERT_PTR_NOT_NULL(contextP->transactionList);
    CU_ASSERT_PTR_NOT_NULL(contextP->transactionList->next);

    test_reset_close_connection_count();
    lwm2m_close_server_session(contextP, &server);
    CU_ASSERT_PTR_NULL(server.sessionH);
    CU_ASSERT_PTR_NULL(contextP->transactionList);
    CU_ASSERT_EQUAL(server.status, STATE_REG_FAILED);
    CU_ASSERT_EQUAL(test_get_close_connection_count(), 1U);

    contextP->serverList = NULL;
    lwm2m_close(contextP);
}

static void execute_with_token_preserves_caller_token(void)
{
    lwm2m_context_t *contextP = lwm2m_init(NULL);
    lwm2m_client_t client;
    lwm2m_uri_t uri;
    coap_packet_t request;
    static const uint8_t token[] = {0x01, 0x23, 0x45, 0x67, 0x89};
    size_t requestLength;
    uint8_t *requestBuffer;

    CU_ASSERT_PTR_NOT_NULL_FATAL(contextP);
    memset(&client, 0, sizeof(client));
    client.internalID = 7;
    client.sessionH = (void *)(uintptr_t)1;
    contextP->clientList = &client;
    prv_uri(&uri);

    CU_ASSERT_EQUAL(lwm2m_dm_execute_with_token(contextP,
                                                client.internalID,
                                                &uri,
                                                LWM2M_CONTENT_TEXT,
                                                NULL,
                                                0U,
                                                token,
                                                sizeof(token),
                                                NULL,
                                                NULL),
                    NO_ERROR);
    requestBuffer = test_get_response_buffer(&requestLength);
    memset(&request, 0, sizeof(request));
    CU_ASSERT_EQUAL(coap_parse_message(&request, requestBuffer, (uint16_t)requestLength), NO_ERROR);
    CU_ASSERT_EQUAL(request.code, COAP_POST);
    CU_ASSERT_EQUAL(request.token_len, sizeof(token));
    CU_ASSERT_NSTRING_EQUAL(request.token, token, sizeof(token));

    coap_free_header(&request);
    CU_ASSERT_EQUAL(lwm2m_dm_execute_with_token(contextP,
                                                client.internalID,
                                                &uri,
                                                LWM2M_CONTENT_TEXT,
                                                NULL,
                                                0U,
                                                token,
                                                0U,
                                                NULL,
                                                NULL),
                    NO_ERROR);
    requestBuffer = test_get_response_buffer(&requestLength);
    memset(&request, 0, sizeof(request));
    CU_ASSERT_EQUAL(coap_parse_message(&request, requestBuffer, (uint16_t)requestLength), NO_ERROR);
    CU_ASSERT_EQUAL(request.code, COAP_POST);
    CU_ASSERT_EQUAL(request.token_len, 0U);

    coap_free_header(&request);
    contextP->clientList = NULL;
    lwm2m_close(contextP);
}

static void send_payload_preserves_explicit_empty_token(void)
{
    static const uint8_t payload[] = {0x81, 0xA2, 0x00, 0x64, 't', 'e', 's', 't', 0x02, 0x01};
    static const uint8_t emptyTokenMarker = 0U;
    lwm2m_context_t *contextP = lwm2m_init(NULL);
    lwm2m_server_t server;
    coap_packet_t request;
    uint8_t *requestBuffer;
    size_t requestLength;

    CU_ASSERT_PTR_NOT_NULL_FATAL(contextP);
    memset(&server, 0, sizeof(server));
    server.shortID = 1U;
    server.status = STATE_REGISTERED;
    server.sessionH = (void *)(uintptr_t)1;
    contextP->serverList = &server;

    CU_ASSERT_EQUAL(lwm2m_send_payload_with_token(contextP,
                                                  server.shortID,
                                                  LWM2M_CONTENT_SENML_CBOR,
                                                  payload,
                                                  sizeof(payload),
                                                  &emptyTokenMarker,
                                                  0U,
                                                  NULL,
                                                  NULL),
                    NO_ERROR);
    requestBuffer = test_get_response_buffer(&requestLength);
    memset(&request, 0, sizeof(request));
    CU_ASSERT_EQUAL(coap_parse_message(&request, requestBuffer, (uint16_t)requestLength), NO_ERROR);
    CU_ASSERT_EQUAL(request.code, COAP_POST);
    CU_ASSERT_EQUAL(request.token_len, 0U);
    CU_ASSERT_EQUAL(request.content_type, LWM2M_CONTENT_SENML_CBOR);
    CU_ASSERT_EQUAL(request.payload_len, sizeof(payload));
    CU_ASSERT_EQUAL(memcmp(request.payload, payload, sizeof(payload)), 0);

    coap_free_header(&request);

    contextP->currentDmRequestActive = true;
    contextP->currentRequestTokenLen = 0U;
    CU_ASSERT_EQUAL(lwm2m_send_payload_with_token(contextP,
                                                  server.shortID,
                                                  LWM2M_CONTENT_SENML_CBOR,
                                                  payload,
                                                  sizeof(payload),
                                                  NULL,
                                                  0U,
                                                  NULL,
                                                  NULL),
                    NO_ERROR);
    requestBuffer = test_get_response_buffer(&requestLength);
    memset(&request, 0, sizeof(request));
    CU_ASSERT_EQUAL(coap_parse_message(&request, requestBuffer, (uint16_t)requestLength), NO_ERROR);
    CU_ASSERT_EQUAL(request.token_len, 0U);
    coap_free_header(&request);

    contextP->currentDmRequestActive = false;
    CU_ASSERT_EQUAL(lwm2m_send_payload_with_token(contextP,
                                                  server.shortID,
                                                  LWM2M_CONTENT_SENML_CBOR,
                                                  payload,
                                                  sizeof(payload),
                                                  NULL,
                                                  0U,
                                                  NULL,
                                                  NULL),
                    NO_ERROR);
    requestBuffer = test_get_response_buffer(&requestLength);
    memset(&request, 0, sizeof(request));
    CU_ASSERT_EQUAL(coap_parse_message(&request, requestBuffer, (uint16_t)requestLength), NO_ERROR);
    CU_ASSERT_EQUAL(request.token_len, COAP_TOKEN_LEN);
    CU_ASSERT_EQUAL(request.token[0], LWM2M_DEVICE_TOKEN_PREFIX);

    coap_free_header(&request);
    contextP->serverList = NULL;
    lwm2m_close(contextP);
}

#ifdef LWM2M_SERVER_MODE
typedef struct
{
    unsigned int calls;
    int status;
} result_state_t;

static void prv_result(lwm2m_context_t *contextP,
                       uint16_t clientID,
                       lwm2m_uri_t *uriP,
                       int status,
                       block_info_t *blockInfoP,
                       lwm2m_media_type_t format,
                       uint8_t *data,
                       size_t dataLength,
                       void *userData)
{
    result_state_t *stateP = (result_state_t *)userData;

    (void)contextP;
    (void)clientID;
    (void)uriP;
    (void)blockInfoP;
    (void)format;
    (void)data;
    (void)dataLength;
    stateP->calls++;
    stateP->status = status;
}

static lwm2m_context_t *prv_server_context(lwm2m_client_t *clientP)
{
    lwm2m_context_t *contextP = lwm2m_init(NULL);

    CU_ASSERT_PTR_NOT_NULL_FATAL(contextP);
    memset(clientP, 0, sizeof(*clientP));
    clientP->internalID = 7;
    clientP->sessionH = (void *)(uintptr_t)1;
    clientP->format = LWM2M_CONTENT_TLV;
    contextP->clientList = clientP;
    return contextP;
}

static void block1_progress_tracks_confirmed_bytes(void)
{
    lwm2m_client_t client;
    lwm2m_context_t *contextP = prv_server_context(&client);
    lwm2m_uri_t uri;
    result_state_t resultState = {0U, 0};
    uint8_t payload[1536];
    uint8_t ackBuffer[64];
    coap_packet_t request;
    coap_packet_t ack;
    uint8_t *requestBuffer;
    size_t requestLength;
    size_t confirmedBytes = 99U;
    size_t totalBytes = 99U;
    uint16_t ackLength;
    uint32_t blockNum = 99U;
    uint8_t blockMore = 0U;
    uint16_t blockSize = 0U;

    memset(payload, 0xA5, sizeof(payload));
    LWM2M_URI_RESET(&uri);
    uri.objectId = 27348;
    uri.instanceId = 0;
    uri.resourceId = 14;
    CU_ASSERT_EQUAL(lwm2m_dm_write(contextP,
                                   client.internalID,
                                   &uri,
                                   LWM2M_CONTENT_OPAQUE,
                                   payload,
                                   sizeof(payload),
                                   false,
                                   prv_result,
                                   &resultState),
                    NO_ERROR);
    CU_ASSERT_EQUAL(lwm2m_dm_get_block1_progress(contextP,
                                                 prv_result,
                                                 &resultState,
                                                 &confirmedBytes,
                                                 &totalBytes),
                    1);
    CU_ASSERT_EQUAL(confirmedBytes, 0U);
    CU_ASSERT_EQUAL(totalBytes, sizeof(payload));

    requestBuffer = test_get_response_buffer(&requestLength);
    memset(&request, 0, sizeof(request));
    CU_ASSERT_EQUAL(coap_parse_message(&request, requestBuffer, (uint16_t)requestLength), NO_ERROR);
    CU_ASSERT_TRUE(coap_get_header_block1(&request, &blockNum, &blockMore, &blockSize, NULL));
    CU_ASSERT_EQUAL(blockNum, 0U);
    CU_ASSERT_TRUE(blockMore);

    coap_init_message(&ack, COAP_TYPE_ACK, COAP_231_CONTINUE, request.mid);
    coap_set_header_token(&ack, request.token, request.token_len);
    coap_set_header_block1(&ack, blockNum, blockMore, blockSize);
    ackLength = coap_serialize_message(&ack, ackBuffer);
    CU_ASSERT_NOT_EQUAL(ackLength, 0U);
    lwm2m_handle_packet(contextP, ackBuffer, ackLength, client.sessionH);

    CU_ASSERT_EQUAL(lwm2m_dm_get_block1_progress(contextP,
                                                 prv_result,
                                                 &resultState,
                                                 &confirmedBytes,
                                                 &totalBytes),
                    1);
    CU_ASSERT_EQUAL(confirmedBytes, blockSize);
    CU_ASSERT_EQUAL(totalBytes, sizeof(payload));

    coap_free_header(&ack);
    coap_free_header(&request);
    contextP->clientList = NULL;
    lwm2m_close(contextP);
    CU_ASSERT_EQUAL(resultState.calls, 1U);
    CU_ASSERT_EQUAL(resultState.status, COAP_503_SERVICE_UNAVAILABLE);
}

static void create_releases_serialized_source_after_queue(void)
{
    lwm2m_client_t client;
    lwm2m_context_t *contextP = prv_server_context(&client);
    lwm2m_uri_t uri;
    lwm2m_data_t *instanceP = lwm2m_data_new(1);
    result_state_t resultState = {0U, 0};

    CU_ASSERT_PTR_NOT_NULL_FATAL(instanceP);
    instanceP[0].id = 0;
    instanceP[0].type = LWM2M_TYPE_OBJECT_INSTANCE;
    instanceP[0].value.asChildren.count = 1;
    instanceP[0].value.asChildren.array = lwm2m_data_new(1);
    CU_ASSERT_PTR_NOT_NULL_FATAL(instanceP[0].value.asChildren.array);
    instanceP[0].value.asChildren.array[0].id = 0;
    lwm2m_data_encode_string("5100A030200815", &instanceP[0].value.asChildren.array[0]);

    LWM2M_URI_RESET(&uri);
    uri.objectId = 27348;
    CU_ASSERT_EQUAL(lwm2m_dm_create(contextP,
                                    client.internalID,
                                    &uri,
                                    1,
                                    instanceP,
                                    prv_result,
                                    &resultState),
                    NO_ERROR);
    lwm2m_data_free(1, instanceP);

    contextP->clientList = NULL;
    lwm2m_close(contextP);
    CU_ASSERT_EQUAL(resultState.calls, 1U);
    CU_ASSERT_EQUAL(resultState.status, COAP_503_SERVICE_UNAVAILABLE);
}
#endif

#ifdef LWM2M_SUPPORT_SENML_JSON
static uint8_t prv_write_composite(lwm2m_context_t *contextP, size_t count,
                                    const lwm2m_data_t *instances, lwm2m_object_t *objectP)
{
    execute_state_t *state = objectP->userData;
    CU_ASSERT_EQUAL(count, 2U);
    CU_ASSERT_EQUAL(instances[0].type, LWM2M_TYPE_OBJECT_INSTANCE);
    CU_ASSERT_EQUAL(instances[0].id, 0U);
    CU_ASSERT_EQUAL(instances[1].id, 1U);
    state->writeCalls++;
    prv_capture_request(contextP, state);
    return state->writeResult;
}

static void write_composite_dispatches_one_atomic_owner(void)
{
    static const char payload[] = "[{\"n\":\"/27341/0/0\",\"v\":1},{\"n\":\"/27341/1/0\",\"v\":2}]";
    static const char mixed[] = "[{\"n\":\"/27341/0/0\",\"v\":1},{\"n\":\"/3/0/0\",\"v\":2}]";
    lwm2m_server_t server;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t state = {0};
    lwm2m_context_t *ctx = prv_context(&server, &object, &instance, &state);
    lwm2m_uri_t uri;
    coap_packet_t message = {0}, response = {0};
    LWM2M_URI_RESET(&uri);
    object.writeCompositeFunc = prv_write_composite;
    state.writeResult = COAP_204_CHANGED;
    coap_init_message(&message, COAP_TYPE_CON, COAP_IPATCH, 900U);
    coap_set_header_content_type(&message, LWM2M_CONTENT_SENML_JSON);
    coap_set_payload(&message, (uint8_t *)payload, strlen(payload));
    CU_ASSERT_EQUAL(dm_handleRequest(ctx, &uri, &server, &message, &response), COAP_204_CHANGED);
    CU_ASSERT_EQUAL(state.writeCalls, 1U);
    CU_ASSERT_EQUAL(state.identityResult, NO_ERROR);
    CU_ASSERT_EQUAL(state.messageId, 900U);
    CU_ASSERT_TRUE(state.hasContentFormat);
    CU_ASSERT_FALSE(ctx->currentDmRequestActive);

    coap_set_payload(&message, (uint8_t *)mixed, strlen(mixed));
    CU_ASSERT_EQUAL(dm_handleRequest(ctx, &uri, &server, &message, &response), COAP_405_METHOD_NOT_ALLOWED);
    CU_ASSERT_EQUAL(state.writeCalls, 1U);
    coap_set_payload(&message, (uint8_t *)payload, strlen(payload));
    object.writeCompositeFunc = NULL;
    CU_ASSERT_EQUAL(dm_handleRequest(ctx, &uri, &server, &message, &response), COAP_405_METHOD_NOT_ALLOWED);
    object.writeCompositeFunc = prv_write_composite;
    uri.objectId = object.objID;
    CU_ASSERT_EQUAL(dm_handleRequest(ctx, &uri, &server, &message, &response), COAP_400_BAD_REQUEST);
    LWM2M_URI_RESET(&uri);
    coap_set_header_content_type(&message, LWM2M_CONTENT_TLV);
    CU_ASSERT_EQUAL(dm_handleRequest(ctx, &uri, &server, &message, &response), COAP_415_UNSUPPORTED_CONTENT_FORMAT);
    CU_ASSERT_EQUAL(state.writeCalls, 1U);
    coap_free_header(&message);
    coap_free_header(&response);
    ctx->serverList = NULL;
    ctx->objectList = NULL;
    lwm2m_close(ctx);
}
#endif

static uint8_t prv_delete_owned_instance(lwm2m_context_t *ctx, uint16_t id, lwm2m_object_t *object)
{
    lwm2m_list_t *removed = NULL;
    (void)ctx;
    object->instanceList = lwm2m_list_remove(object->instanceList, id, &removed);
    CU_ASSERT_PTR_NOT_NULL_FATAL(removed);
    /* 반환 뒤 이전 노드의 ID를 읽는 결함을 드러낸다. */
    memset(removed, 0xDD, sizeof(*removed));
    lwm2m_free(removed);
    return COAP_202_DELETED;
}

static void delete_replay_preserves_new_instance_observation_and_owned_list_lifetime(void)
{
    lwm2m_server_t server;
    lwm2m_object_t object;
    lwm2m_list_t instance;
    execute_state_t state = {0};
    lwm2m_context_t *ctx = prv_context(&server, &object, &instance, &state);
    lwm2m_observed_t *observed = lwm2m_malloc(sizeof(*observed));
    lwm2m_uri_t uri;
    lwm2m_list_t *owned;
    CU_ASSERT_PTR_NOT_NULL_FATAL(observed);
    memset(observed, 0, sizeof(*observed));
    LWM2M_URI_RESET(&uri);
    uri.objectId = object.objID;
    uri.instanceId = 0U;
    observed->uri = uri;
    observed->uri.resourceId = 0U;
    ctx->observedList = observed;
    object.flags |= LWM2M_OBJECT_FLAG_REPLAY_AWARE_INSTANCE_ADMISSION;
    /* prv_delete는 이전 교환 응답만 돌려주며 현재 세대는 보존한다. */
    CU_ASSERT_EQUAL(object_delete(ctx, &uri), COAP_202_DELETED);
    CU_ASSERT_PTR_EQUAL(ctx->observedList, observed);
    LWM2M_URI_RESET(&uri);
    uri.objectId = object.objID;
    CU_ASSERT_EQUAL(object_delete(ctx, &uri), COAP_405_METHOD_NOT_ALLOWED);
    CU_ASSERT_PTR_EQUAL(ctx->observedList, observed);
    CU_ASSERT_EQUAL(state.deleteCalls, 2U);

    owned = lwm2m_malloc(sizeof(*owned));
    CU_ASSERT_PTR_NOT_NULL_FATAL(owned);
    memset(owned, 0, sizeof(*owned));
    object.instanceList = owned;
    object.deleteFunc = prv_delete_owned_instance;
    CU_ASSERT_EQUAL(object_delete(ctx, &uri), COAP_202_DELETED);
    CU_ASSERT_PTR_NULL(object.instanceList);
    CU_ASSERT_PTR_NULL(ctx->observedList);
    ctx->serverList = NULL;
    ctx->objectList = NULL;
    lwm2m_close(ctx);
}

#ifdef LWM2M_SERVER_MODE
static void composite_server_method_format_root_and_owned_payload(void)
{
    unsigned form, writing;
    for (form = 0; form < 2; ++form) for (writing = 0; writing < 2; ++writing)
    {
        lwm2m_context_t *context = lwm2m_init(NULL);
        lwm2m_client_t client = {0};
        coap_packet_t request = {0};
        uint8_t payload[64];
        const uint8_t cborRead[] = {0x81,0xa1,0x00,0x6b,'/','2','7','3','4','3','/','0','/','1','6'};
        const uint8_t cborWrite[] = {0x81,0xa2,0x00,0x6a,'/','2','7','3','4','6','/','0','/','0',0x03,0x61,'x'};
        const char *json = writing ? "[{\"n\":\"/27346/0/0\",\"vs\":\"x\"}]" : "[{\"n\":\"/27343/0/16\"}]";
        const uint8_t *expected = form ? (const uint8_t *)json : (writing ? cborWrite : cborRead);
        size_t payloadLength = form ? strlen(json) : (writing ? sizeof(cborWrite) : sizeof(cborRead));
        size_t length;
        uint8_t *wire;
        lwm2m_media_type_t format = form ? LWM2M_CONTENT_SENML_JSON : LWM2M_CONTENT_SENML_CBOR;
        CU_ASSERT_PTR_NOT_NULL_FATAL(context);
        memcpy(payload, expected, payloadLength);
        client.internalID = 7; client.sessionH = &client; context->clientList = &client;
        CU_ASSERT_EQUAL(lwm2m_dm_composite(context, 7, writing != 0, format, payload, payloadLength, NULL, NULL), NO_ERROR);
        memset(payload, 0, sizeof(payload));
        wire = test_get_response_buffer(&length);
        CU_ASSERT_EQUAL(coap_parse_message(&request, wire, (uint16_t)length), NO_ERROR);
        CU_ASSERT_EQUAL(request.code, writing ? COAP_IPATCH : COAP_FETCH);
        CU_ASSERT_PTR_NULL(request.uri_path);
        CU_ASSERT_EQUAL(request.content_type, format);
        CU_ASSERT_EQUAL(request.accept_num, writing ? 0 : 1);
        if (!writing) CU_ASSERT_EQUAL(request.accept[0], format);
        CU_ASSERT_EQUAL(request.payload_len, payloadLength);
        CU_ASSERT_EQUAL(memcmp(request.payload, expected, payloadLength), 0);
        CU_ASSERT_EQUAL(memcmp(context->transactionList->payload, expected, payloadLength), 0);
        CU_ASSERT_EQUAL(lwm2m_dm_composite(context, 8, false, format, payload, sizeof(payload), NULL, NULL), COAP_404_NOT_FOUND);
        CU_ASSERT_EQUAL(lwm2m_dm_composite(context, 7, false, LWM2M_CONTENT_TLV, payload, sizeof(payload), NULL, NULL), COAP_415_UNSUPPORTED_CONTENT_FORMAT);
        CU_ASSERT_EQUAL(lwm2m_dm_composite(context, 7, false, format, payload, 0, NULL, NULL), COAP_400_BAD_REQUEST);
        CU_ASSERT_EQUAL(lwm2m_dm_composite(context, 7, false, format, payload, 65537, NULL, NULL), COAP_413_ENTITY_TOO_LARGE);
        coap_free_header(&request); context->clientList = NULL; lwm2m_close(context);
    }
}
#endif

typedef struct {
    unsigned calls, applied, released, submitted, submitFailures;
    bool ready, failPrepare;
    lwm2m_deferred_request_id_t id;
    uint16_t expectedMid;
} async_io_state_t;

static void prv_async_event(lwm2m_context_t *context, lwm2m_dm_async_event_t event,
    lwm2m_deferred_request_id_t id, void *data)
{
    (void)context;
    async_io_state_t *state = data;
    if (event == LWM2M_DM_ASYNC_RELEASE) { CU_ASSERT_EQUAL(id, state->id); ++state->released; }
}

static uint8_t prv_async_write(lwm2m_context_t *context, uint16_t instance, int count,
    lwm2m_data_t *values, lwm2m_object_t *object, lwm2m_write_type_t type)
{
    (void)instance; (void)type;
    async_io_state_t *state = object->userData;
    ++state->calls;
    if (state->expectedMid) {
        uint16_t sid, mid; uint64_t generation;
        CU_ASSERT_EQUAL(lwm2m_get_current_request_identity(context, &sid, &generation, &mid), NO_ERROR);
        CU_ASSERT_EQUAL(mid, state->expectedMid);
    }
    CU_ASSERT_EQUAL(count, 1);
    int64_t value = 0;
    CU_ASSERT_TRUE(lwm2m_data_decode_int(values, &value));
    CU_ASSERT_EQUAL(value, 9);
    if (!state->ready) {
        CU_ASSERT_EQUAL(lwm2m_suspend_current_request(context, &state->id), NO_ERROR);
        return COAP_503_SERVICE_UNAVAILABLE;
    }
    ++state->applied;
#ifdef WAKAAMA_TEST_FAULTS
    if(state->failPrepare) {state->failPrepare=false;test_malloc_fail_once_after(0);}
#endif
    return COAP_204_CHANGED;
}

static uint8_t prv_async_read(lwm2m_context_t *context, uint16_t instance, int *count,
    lwm2m_data_t **values, lwm2m_object_t *object)
{
    (void)instance;
    async_io_state_t *state = object->userData;
    ++state->calls;
    if (!state->ready) {
        CU_ASSERT_EQUAL(lwm2m_suspend_current_request(context, &state->id), NO_ERROR);
        return COAP_503_SERVICE_UNAVAILABLE;
    }
    if (*count == 0) { *count = 1; *values = lwm2m_data_new(1); (*values)->id = 103; }
    lwm2m_data_encode_int(9, *values);
    return COAP_205_CONTENT;
}

static size_t prv_async_packet(uint8_t *bytes, uint8_t method, uint16_t mid)
{
    coap_packet_t message;
    uint8_t token[] = { 'a' }, value[] = { 0xc1, 0x67, 9 };
    coap_init_message(&message, COAP_TYPE_CON, method, mid);
    coap_set_header_uri_path(&message, "/27341/0/103");
    coap_set_header_token(&message, token, sizeof(token));
    if (method == COAP_PUT) {
        coap_set_header_content_type(&message, LWM2M_CONTENT_TLV);
        coap_set_payload(&message, value, sizeof(value));
    }
    return coap_serialize_message(&message, bytes);
}

static void suspended_write_copies_input_and_transport_retry_does_not_reapply(void)
{
    lwm2m_server_t server; lwm2m_object_t object; lwm2m_list_t instance;
    execute_state_t base = {0}; async_io_state_t state = {0};
    lwm2m_context_t *context = prv_context(&server, &object, &instance, &base);
    object.userData = &state; object.writeFunc = prv_async_write;
    lwm2m_set_dm_async_callback(context, prv_async_event, &state);
    uint8_t bytes[128]; size_t length = prv_async_packet(bytes, COAP_PUT, 0x9191);
    test_reset_response_history();
    lwm2m_handle_packet(context, bytes, length, server.sessionH);
    CU_ASSERT_NOT_EQUAL(state.id, 0); CU_ASSERT_EQUAL(state.calls, 1); CU_ASSERT_EQUAL(state.applied, 0);
    size_t size; void *session; const uint8_t *reply = test_response_at(0, &size, &session);
    CU_ASSERT_PTR_NOT_NULL_FATAL(reply); CU_ASSERT_EQUAL(reply[1], COAP_EMPTY_MESSAGE_CODE);
    length = prv_async_packet(bytes, COAP_PUT, 0x9191);
    lwm2m_handle_packet(context, bytes, length, server.sessionH);
    CU_ASSERT_EQUAL(state.calls, 1);
    memset(bytes, 0xee, sizeof(bytes)); state.ready = true;
    test_fail_next_response();
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context, state.id), NO_ERROR);
    CU_ASSERT_EQUAL(state.calls, 2); CU_ASSERT_EQUAL(state.applied, 1); CU_ASSERT_EQUAL(state.released, 0);
    CU_ASSERT_PTR_NULL(context->transactionList);
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context, state.id), NO_ERROR);
    CU_ASSERT_EQUAL(state.calls, 2); CU_ASSERT_EQUAL(state.applied, 1); CU_ASSERT_EQUAL(state.released, 1);
    CU_ASSERT_PTR_NOT_NULL_FATAL(context->transactionList);
    CU_ASSERT_EQUAL(transaction_send(context, context->transactionList), NO_ERROR);
    CU_ASSERT_EQUAL(state.calls, 2); CU_ASSERT_EQUAL(state.applied, 1);
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context, state.id), COAP_404_NOT_FOUND);
    CU_ASSERT_PTR_NOT_NULL_FATAL(context->transactionList);
    CU_ASSERT_EQUAL(((coap_packet_t *)context->transactionList->message)->type, COAP_TYPE_CON);
    CU_ASSERT_EQUAL(((coap_packet_t *)context->transactionList->message)->code, COAP_204_CHANGED);
    context->objectList = NULL; context->serverList = NULL; lwm2m_close(context);
}

static void suspended_block1_keeps_assembled_input_and_first_exchange_mid(void)
{
    lwm2m_server_t server; lwm2m_object_t object; lwm2m_list_t instance;
    execute_state_t base = {0}; async_io_state_t state = {.expectedMid = 0x9595};
    lwm2m_context_t *context = prv_context(&server, &object, &instance, &base);
    object.userData = &state; object.writeFunc = prv_async_write;
    lwm2m_set_dm_async_callback(context, prv_async_event, &state);
    uint8_t bytes[128], token[] = {'b'}, value[] = "00000000000000009";
    size_t length = 0;
    for (unsigned block = 0; block < 2; ++block) {
        coap_packet_t message;
        coap_init_message(&message, COAP_TYPE_CON, COAP_PUT, (uint16_t)(0x9595 + block));
        coap_set_header_uri_path(&message, "/27341/0/103");
        coap_set_header_token(&message, token, sizeof(token));
        coap_set_header_content_type(&message, LWM2M_CONTENT_TEXT);
        coap_set_header_block1(&message, block, block == 0, 16);
        coap_set_payload(&message, value + block * 16, block == 0 ? 16 : 1);
        length = coap_serialize_message(&message, bytes);
        lwm2m_handle_packet(context, bytes, length, server.sessionH);
        CU_ASSERT_EQUAL(state.calls, block);
    }
    CU_ASSERT_NOT_EQUAL(state.id, 0);
    lwm2m_handle_packet(context, bytes, length, server.sessionH);
    CU_ASSERT_EQUAL(state.calls, 1);
    memset(bytes, 0xee, sizeof(bytes)); state.ready = true;
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context, state.id), NO_ERROR);
    CU_ASSERT_EQUAL(state.calls, 2); CU_ASSERT_EQUAL(state.applied, 1);
    CU_ASSERT_EQUAL(state.released, 1);
    while (server.blockData) {
        lwm2m_block_data_t *block = server.blockData; server.blockData = block->next; free_block_data(block);
    }
    context->objectList = NULL; context->serverList = NULL; lwm2m_close(context);
}

static uint8_t prv_async_composite(lwm2m_context_t *context,lwm2m_media_type_t format,
    size_t count,const lwm2m_data_t *objects,void *data)
{
    async_io_state_t *state=data;(void)objects;
    CU_ASSERT_EQUAL(format,LWM2M_CONTENT_SENML_JSON);CU_ASSERT_EQUAL(count,1);
    ++state->calls;
    if(!state->ready) {
        CU_ASSERT_EQUAL(lwm2m_suspend_current_request(context,&state->id),NO_ERROR);
        return COAP_503_SERVICE_UNAVAILABLE;
    }
    ++state->applied;return COAP_204_CHANGED;
}
static void suspended_composite_keeps_configured_assembled_input_limit(void)
{
    lwm2m_server_t server; lwm2m_object_t object; lwm2m_list_t instance;
    execute_state_t base={0};async_io_state_t state={0};
    lwm2m_context_t *context=prv_context(&server,&object,&instance,&base);
    lwm2m_set_dm_async_callback(context,prv_async_event,&state);
    lwm2m_set_composite_write_callback(context,prv_async_composite,true,&state);
    const size_t size=8U*1024U*1024U;
    CU_ASSERT_TRUE(lwm2m_set_composite_write_max_size(context,size));
    uint8_t *body=lwm2m_malloc(size);
    CU_ASSERT_PTR_NOT_NULL_FATAL(body);
    const char prefix[]="[{\"n\":\"/27341/0/103\",\"v\":9}]";
    memset(body,' ',size);memcpy(body,prefix,sizeof(prefix)-1);
    coap_packet_t message,response;uint8_t token[]={'c'};
    coap_init_message(&message,COAP_TYPE_CON,COAP_IPATCH,0x9696);
    coap_set_header_token(&message,token,sizeof(token));
    coap_set_header_content_type(&message,LWM2M_CONTENT_SENML_JSON);
    coap_set_payload(&message,body,size);
    coap_init_message(&response,COAP_TYPE_ACK,COAP_204_CHANGED,message.mid);
    lwm2m_uri_t uri;LWM2M_URI_RESET(&uri);
    /* UDP 조립은 별도 Block1 fixture의 책임이다. 여기서는 조립된 입력의 소유권 한도를 검증한다. */
    CU_ASSERT_EQUAL(dm_handleRequest(context,&uri,&server,&message,&response),NO_ERROR);
    CU_ASSERT_NOT_EQUAL(state.id,0);CU_ASSERT_EQUAL(state.calls,1);
    lwm2m_free(body);coap_free_header(&message);coap_free_header(&response);state.ready=true;
    test_fail_next_response();
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context,state.id),NO_ERROR);
    CU_ASSERT_EQUAL(state.calls,2);CU_ASSERT_EQUAL(state.applied,1);CU_ASSERT_EQUAL(state.released,0);
#ifdef WAKAAMA_TEST_FAULTS
    test_malloc_reset_maximum_size();
#endif
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context,state.id),NO_ERROR);
#ifdef WAKAAMA_TEST_FAULTS
    CU_ASSERT_TRUE(test_malloc_maximum_size()<65536U);
#endif
    CU_ASSERT_EQUAL(state.calls,2);CU_ASSERT_EQUAL(state.applied,1);CU_ASSERT_EQUAL(state.released,1);
    context->objectList=NULL;context->serverList=NULL;lwm2m_close(context);
}

static void prv_async_submitted(lwm2m_context_t *context,const lwm2m_dm_response_submission_t *submission,void *data)
{
    (void)context;
    async_io_state_t *state = data;
    if (submission->sendResult != NO_ERROR) ++state->submitFailures;
    else if (submission->responseCode == COAP_205_CONTENT) ++state->submitted;
}
static void suspended_read_waits_for_actual_transport_submission(void)
{
    lwm2m_server_t server;lwm2m_object_t object;lwm2m_list_t instance;
    execute_state_t base={0};async_io_state_t state={0};
    lwm2m_context_t *context=prv_context(&server,&object,&instance,&base);
    object.userData=&state;object.readFunc=prv_async_read;
    lwm2m_set_dm_async_callback(context,prv_async_event,&state);
    lwm2m_set_dm_response_submitted_callback(context,prv_async_submitted,&state);
    uint8_t bytes[128];size_t length=prv_async_packet(bytes,COAP_GET,0x9797);
    lwm2m_handle_packet(context,bytes,length,server.sessionH);state.ready=true;
    test_fail_next_response();
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context,state.id),NO_ERROR);
    CU_ASSERT_EQUAL(state.submitted,0);CU_ASSERT_EQUAL(state.released,0);
    CU_ASSERT_EQUAL(state.submitFailures,1);
    CU_ASSERT_PTR_NULL(context->transactionList);
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context,state.id),NO_ERROR);
    CU_ASSERT_EQUAL(state.submitted,1);CU_ASSERT_EQUAL(state.released,1);CU_ASSERT_EQUAL(state.calls,2);
    context->objectList=NULL;context->serverList=NULL;lwm2m_close(context);
}

static void suspended_read_nstart_wait_does_not_publish_completion(void)
{
    lwm2m_server_t server;lwm2m_object_t object;lwm2m_list_t instance;
    execute_state_t base={0};async_io_state_t state={0};
    lwm2m_context_t *context=prv_context(&server,&object,&instance,&base);
    object.userData=&state;object.readFunc=prv_async_read;
    lwm2m_set_dm_async_callback(context,prv_async_event,&state);
    lwm2m_set_dm_response_submitted_callback(context,prv_async_submitted,&state);
    uint8_t bytes[128];size_t length=prv_async_packet(bytes,COAP_GET,0x9898);
    lwm2m_handle_packet(context,bytes,length,server.sessionH);state.ready=true;
    uint8_t token[]={'z'};
    lwm2m_transaction_t *active=transaction_new(server.sessionH,COAP_205_CONTENT,NULL,NULL,0x1111,1,token);
    CU_ASSERT_PTR_NOT_NULL_FATAL(active);active->retrans_counter=2;context->transactionList=active;
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context,state.id),NO_ERROR);
    CU_ASSERT_TRUE(lwm2m_suspended_request_waiting_for_ack(context, state.id));
    for (unsigned i = 0; i < 5; ++i)
        CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context, state.id), NO_ERROR);
    CU_ASSERT_EQUAL(state.submitted,0);CU_ASSERT_EQUAL(state.released,0);
    CU_ASSERT_EQUAL(state.submitFailures,0);CU_ASSERT_EQUAL(state.calls,2);
    CU_ASSERT_PTR_EQUAL(context->transactionList,active);CU_ASSERT_PTR_NULL(active->next);
    coap_packet_t ack = {0};
    coap_init_message(&ack, COAP_TYPE_ACK, COAP_EMPTY_MESSAGE_CODE, active->mID);
    size_t ackLength = coap_serialize_message(&ack, bytes);
    lwm2m_handle_packet(context, bytes, ackLength, server.sessionH);
    CU_ASSERT_FALSE(lwm2m_suspended_request_waiting_for_ack(context, state.id));
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context,state.id),NO_ERROR);
    CU_ASSERT_EQUAL(state.submitted,1);CU_ASSERT_EQUAL(state.released,1);CU_ASSERT_EQUAL(state.calls,2);
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context, state.id), COAP_404_NOT_FOUND);
    CU_ASSERT_EQUAL(state.submitFailures,0);CU_ASSERT_EQUAL(state.submitted,1);
    context->objectList=NULL;context->serverList=NULL;lwm2m_close(context);
}
static void suspended_observe_rebuilds_preparation_after_transport_failure(void)
{
    lwm2m_server_t server;lwm2m_object_t object;lwm2m_list_t instance;
    execute_state_t base={0};async_io_state_t state={0};
    lwm2m_context_t *context=prv_context(&server,&object,&instance,&base);
    object.userData=&state;object.readFunc=prv_async_read;
    lwm2m_set_dm_async_callback(context,prv_async_event,&state);
    coap_packet_t message;uint8_t bytes[128],token[]={'o'};
    coap_init_message(&message,COAP_TYPE_CON,COAP_GET,0x9999);
    coap_set_header_uri_path(&message,"/27341/0/103");coap_set_header_token(&message,token,1);
    coap_set_header_observe(&message,0);
    size_t length=coap_serialize_message(&message,bytes);
    lwm2m_handle_packet(context,bytes,length,server.sessionH);state.ready=true;
    test_fail_next_response();
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context,state.id),NO_ERROR);
    CU_ASSERT_EQUAL(state.released,0);CU_ASSERT_PTR_NULL(context->observedList);
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context,state.id),NO_ERROR);
    CU_ASSERT_EQUAL(state.released,1);CU_ASSERT_EQUAL(state.calls,3);
    CU_ASSERT_PTR_NOT_NULL_FATAL(context->observedList);
    CU_ASSERT_PTR_NOT_NULL_FATAL(context->observedList->watcherList);
    CU_ASSERT_TRUE(context->observedList->watcherList->active);
    context->objectList=NULL;context->serverList=NULL;lwm2m_close(context);
}

static void suspended_observe_cancel_retry_keeps_a_new_observer(void)
{
    lwm2m_server_t server;lwm2m_object_t object;lwm2m_list_t instance;
    execute_state_t base={0};async_io_state_t state={.ready=true};
    lwm2m_context_t *context=prv_context(&server,&object,&instance,&base);
    object.userData=&state;object.readFunc=prv_async_read;
    lwm2m_set_dm_async_callback(context,prv_async_event,&state);
    uint8_t bytes[128],token[]={'c'};coap_packet_t message;
    for(unsigned step=0;step<3;++step) {
        state.ready=step!=1;
        coap_init_message(&message,COAP_TYPE_CON,COAP_GET,(uint16_t)(0x9a00+step));
        coap_set_header_uri_path(&message,"/27341/0/103");
        coap_set_header_token(&message,token,1);coap_set_header_observe(&message,step==1 ? 1 : 0);
        size_t length=coap_serialize_message(&message,bytes);
        lwm2m_handle_packet(context,bytes,length,server.sessionH);
        if(step==1) {
            state.ready=true;test_fail_next_response();
            CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context,state.id),NO_ERROR);
            CU_ASSERT_EQUAL(state.released,0);
        }
    }
    CU_ASSERT_EQUAL(state.calls,4);
    CU_ASSERT_PTR_NOT_NULL_FATAL(context->observedList);
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context,state.id),NO_ERROR);
    CU_ASSERT_EQUAL(state.calls,4);CU_ASSERT_EQUAL(state.released,1);
    CU_ASSERT_PTR_NOT_NULL_FATAL(context->observedList);
    CU_ASSERT_TRUE(context->observedList->watcherList->active);
    context->objectList=NULL;context->serverList=NULL;lwm2m_close(context);
}

static void suspended_read_preserves_payload_and_session_generation(void)
{
    for (unsigned stale = 0; stale < 2; ++stale) {
        lwm2m_server_t server; lwm2m_object_t object; lwm2m_list_t instance;
        execute_state_t base = {0}; async_io_state_t state = {0};
        lwm2m_context_t *context = prv_context(&server, &object, &instance, &base);
        object.userData = &state; object.readFunc = prv_async_read;
        lwm2m_set_dm_async_callback(context, prv_async_event, &state);
        uint8_t bytes[128]; size_t length = prv_async_packet(bytes, COAP_GET, 0x9292);
        lwm2m_handle_packet(context, bytes, length, server.sessionH);
        CU_ASSERT_NOT_EQUAL(state.id, 0); state.ready = true;
        if (stale) ++server.sessionGeneration;
        CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context, state.id), stale ? COAP_404_NOT_FOUND : NO_ERROR);
        CU_ASSERT_EQUAL(state.calls, stale ? 1 : 2); CU_ASSERT_EQUAL(state.released, 1);
        if (!stale) {
            CU_ASSERT_PTR_NOT_NULL_FATAL(context->transactionList);
            CU_ASSERT_EQUAL(((coap_packet_t *)context->transactionList->message)->code, COAP_205_CONTENT);
            CU_ASSERT_TRUE(((coap_packet_t *)context->transactionList->message)->payload_len > 0);
        }
        context->objectList = NULL; context->serverList = NULL; lwm2m_close(context);
    }
}

static uint8_t prv_async_execute(lwm2m_context_t *context,uint16_t iid,uint16_t rid,
    uint8_t *payload,int length,lwm2m_object_t *object)
{
    (void)iid;(void)rid;(void)payload;(void)length;
    async_io_state_t *state=object->userData;++state->calls;
    if(!state->ready) {
        CU_ASSERT_EQUAL(lwm2m_suspend_current_request(context,&state->id),NO_ERROR);
        return COAP_503_SERVICE_UNAVAILABLE;
    }
    lwm2m_deferred_request_id_t id=0;
    CU_ASSERT_EQUAL(lwm2m_defer_current_request(context,&id),NO_ERROR);
    CU_ASSERT_EQUAL(id,state->id);
    return COAP_IGNORE;
}
static void suspended_execute_hands_id_to_native_deferred_owner(void)
{
    lwm2m_server_t server;lwm2m_object_t object;lwm2m_list_t instance;
    execute_state_t base={0};async_io_state_t state={0};
    lwm2m_context_t *context=prv_context(&server,&object,&instance,&base);
    object.userData=&state;object.executeFunc=prv_async_execute;
    lwm2m_set_dm_async_callback(context,prv_async_event,&state);
    uint8_t bytes[128];size_t length=prv_async_packet(bytes,COAP_POST,0x9393);
    lwm2m_handle_packet(context,bytes,length,server.sessionH);
    CU_ASSERT_NOT_EQUAL(state.id,0);
    CU_ASSERT_EQUAL(lwm2m_complete_deferred_request(context,state.id,COAP_204_CHANGED),COAP_400_BAD_REQUEST);
    state.ready=true;
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context,state.id),NO_ERROR);
    CU_ASSERT_EQUAL(state.calls,2);CU_ASSERT_EQUAL(state.released,1);
    CU_ASSERT_EQUAL(lwm2m_complete_deferred_request(context,state.id,COAP_204_CHANGED),NO_ERROR);
    context->serverList=NULL;context->objectList=NULL;lwm2m_close(context);
}
#ifdef WAKAAMA_TEST_FAULTS
static void suspended_reply_allocation_failure_keeps_final_callback_result(void)
{
    lwm2m_server_t server;lwm2m_object_t object;lwm2m_list_t instance;
    execute_state_t base={0};async_io_state_t state={.failPrepare=true};
    lwm2m_context_t *context=prv_context(&server,&object,&instance,&base);
    object.userData=&state;object.writeFunc=prv_async_write;
    lwm2m_set_dm_async_callback(context,prv_async_event,&state);
    uint8_t bytes[128];size_t length=prv_async_packet(bytes,COAP_PUT,0x9494);
    lwm2m_handle_packet(context,bytes,length,server.sessionH);state.ready=true;
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context,state.id),NO_ERROR);
    test_malloc_fault_disable();
    CU_ASSERT_EQUAL(state.applied,1);CU_ASSERT_EQUAL(state.released,0);
    CU_ASSERT_EQUAL(lwm2m_resume_suspended_request(context,state.id),NO_ERROR);
    CU_ASSERT_EQUAL(state.calls,2);CU_ASSERT_EQUAL(state.applied,1);CU_ASSERT_EQUAL(state.released,1);
    context->serverList=NULL;context->objectList=NULL;lwm2m_close(context);
}
#endif

static struct TestTable table[] = {
    {"suspended Execute native owner handoff", suspended_execute_hands_id_to_native_deferred_owner},
#ifdef WAKAAMA_TEST_FAULTS
    {"suspended reply allocation retry", suspended_reply_allocation_failure_keeps_final_callback_result},
#endif
    {"suspended Write input ownership and transport retry", suspended_write_copies_input_and_transport_retry_does_not_reapply},
    {"suspended Block1 assembled input and logical MID", suspended_block1_keeps_assembled_input_and_first_exchange_mid},
    {"suspended Composite configured input limit", suspended_composite_keeps_configured_assembled_input_limit},
    {"suspended Read actual transport submission", suspended_read_waits_for_actual_transport_submission},
    {"suspended Read NSTART submission", suspended_read_nstart_wait_does_not_publish_completion},
    {"suspended Observe transport retry", suspended_observe_rebuilds_preparation_after_transport_failure},
    {"suspended Observe cancel preserves newer observer", suspended_observe_cancel_retry_keeps_a_new_observer},
    {"suspended Read payload and session generation", suspended_read_preserves_payload_and_session_generation},
#ifdef LWM2M_SUPPORT_SENML_JSON
    {"Write Composite atomic owner dispatch", write_composite_dispatches_one_atomic_owner},
#endif
    {"Delete replay and callback list ownership", delete_replay_preserves_new_instance_observation_and_owned_list_lifetime},
    {"filtered registration update after instance mutation",
     instance_mutations_update_only_servers_exposing_instance},
    {"DM mutation request metadata", mutation_callbacks_expose_borrowed_request_metadata},
    {"DM mutation failure scope restore", mutation_callback_failure_restores_inactive_scope},
    {"nested DM mutation scope restore", nested_mutation_callback_restores_outer_scope},
    {"DM callback session close identity", closing_session_inside_callback_keeps_copied_identity_safe},
    {"deferred Execute completion", deferred_execute_deduplicates_and_completes},
    {"deferred Execute immediate failure", non_deferred_result_cancels_pending_request},
    {"SenML JSON resource POST dispatch", senml_json_resource_post_uses_execute},
    {"explicit empty Token preservation", explicit_empty_token_is_preserved},
    {"concurrent empty Token rejection", concurrent_empty_token_is_rejected},
    {"empty Token session generation scope", empty_token_request_is_scoped_to_session_generation},
    {"server session close ownership", closing_server_session_aborts_owned_work_before_raw_close},
    {"server session registration update cleanup",
     closing_server_session_releases_shared_registration_update_data},
    {"Execute caller token", execute_with_token_preserves_caller_token},
    {"Send explicit empty Token", send_payload_preserves_explicit_empty_token},
#ifdef LWM2M_SERVER_MODE
    {"Composite server method format root and payload owner", composite_server_method_format_root_and_owned_payload},
    {"Block1 confirmed byte progress", block1_progress_tracks_confirmed_bytes},
    {"Create serialized source ownership", create_releases_serialized_source_after_queue},
#endif
    {NULL, NULL},
};

CU_ErrorCode create_management_deferred_test_suit(void)
{
    CU_pSuite suite = CU_add_suite("management deferred", NULL, NULL);
    if (suite == NULL)
        return CU_get_error();
    return add_tests(suite, table);
}

#endif
