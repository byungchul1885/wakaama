/*******************************************************************************
 *
 * Copyright (c) 2013, 2014 Intel Corporation and others.
 * All rights reserved. This program and the accompanying materials
 * are made available under the terms of the Eclipse Public License v2.0
 * and Eclipse Distribution License v1.0 which accompany this distribution.
 *
 * The Eclipse Public License is available at
 *    http://www.eclipse.org/legal/epl-v20.html
 * The Eclipse Distribution License is available at
 *    http://www.eclipse.org/org/documents/edl-v10.php.
 *
 * Contributors:
 *    David Navarro, Intel Corporation - initial API and implementation
 *    Simon Bernard - Please refer to git log
 *    Toby Jaffey - Please refer to git log
 *    Pascal Rieux - Please refer to git log
 *    Bosch Software Innovations GmbH - Please refer to git log
 *    Tuve Nordius, Husqvarna Group - Please refer to git log
 *
 *******************************************************************************/

/*
 Copyright (c) 2013, 2014 Intel Corporation

 Redistribution and use in source and binary forms, with or without modification,
 are permitted provided that the following conditions are met:

     * Redistributions of source code must retain the above copyright notice,
       this list of conditions and the following disclaimer.
     * Redistributions in binary form must reproduce the above copyright notice,
       this list of conditions and the following disclaimer in the documentation
       and/or other materials provided with the distribution.
     * Neither the name of Intel Corporation nor the names of its contributors
       may be used to endorse or promote products derived from this software
       without specific prior written permission.

 THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
 ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT,
 INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
 OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 THE POSSIBILITY OF SUCH DAMAGE.

 David Navarro <david.navarro@intel.com>

*/

/*
Contains code snippets which are:

 * Copyright (c) 2013, Institute for Pervasive Computing, ETH Zurich
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the Institute nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE INSTITUTE AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE INSTITUTE OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.

*/

/************************************************************************
 *  Function for communications transactions.
 *
 *  Basic specification: rfc7252
 *
 *  Transaction implements processing of piggybacked and separate response communication
 *  dialogs specified in section 2.2 of the above specification.
 *  The caller registers a callback function, which is called, when either the result is
 *  received or a timeout occurs.
 *
 *  Supported dialogs:
 * 요청(GET~iPATCH)의 완료는 session/Token이 일치하는 실제 응답으로 판정한다.
 * 빈 Token도 허용하지만 빈 ACK는 응답 완료가 아니며 별도 응답 timeout을 시작한다.
 * piggyback 응답은 요청 MID도 일치해야 한다. 별도 CON/NON 응답의 MID는 서버가 정한다.
 * 송신한 CON 응답 자체의 transaction은 대응하는 MID의 ACK로 완료한다.
 */

#include "internals.h"
#include <limits.h>

struct _lwm2m_payload_source_state {
    unsigned references;
    lwm2m_payload_source_t source;
};
static void prv_source_release(struct _lwm2m_payload_source_state *state)
{
    if (state != NULL && --state->references == 0) {
        state->source.close(state->source.userData);
        lwm2m_free(state);
    }
}


/*
 * Modulo mask (+1 and +0.5 for rounding) for a random number to get the tick number for the random
 * retransmission time between COAP_RESPONSE_TIMEOUT and COAP_RESPONSE_TIMEOUT*COAP_RESPONSE_RANDOM_FACTOR.
 */
#define COAP_RESPONSE_TIMEOUT_TICKS         (CLOCK_SECOND * COAP_RESPONSE_TIMEOUT)
#define COAP_RESPONSE_TIMEOUT_BACKOFF_MASK  ((CLOCK_SECOND * COAP_RESPONSE_TIMEOUT * (COAP_RESPONSE_RANDOM_FACTOR - 1)) + 1.5)

static uint8_t prv_randomByte(void)
{
    return (uint8_t)(rand() & 0xFF);
}

void transaction_generate_device_token(uint8_t token[COAP_TOKEN_LEN])
{
    size_t i;

    if (token == NULL) return;

    token[0] = LWM2M_DEVICE_TOKEN_PREFIX;
    for (i = 1; i < COAP_TOKEN_LEN; i++)
    {
        token[i] = prv_randomByte();
    }
}

void transaction_generate_server_token(uint8_t token[COAP_TOKEN_LEN], uint8_t token_len)
{
    uint8_t length = token_len > COAP_TOKEN_LEN ? COAP_TOKEN_LEN : token_len;
    uint8_t i;

    if (token == NULL) return;

    for (i = 0; i < length; i++)
    {
        token[i] = prv_randomByte();
    }
    if (length > 0 && token[0] == LWM2M_DEVICE_TOKEN_PREFIX)
    {
        token[0] = 0xFE;
    }
}

static int prv_checkFinished(lwm2m_transaction_t * transacP,
                             coap_packet_t * receivedMessage)
{
    int len;
    uint8_t* token;
    coap_packet_t * transactionMessage = (coap_packet_t *) transacP->message;

    if (transactionMessage->code < COAP_GET || transactionMessage->code > COAP_IPATCH)
        return transactionMessage->mid == receivedMessage->mid && transacP->ack_received;
    /* FETCH/iPATCH도 요청이다. 빈 ACK는 Token 길이와 무관하게 응답 본문 완료가 아니다. */
    if (receivedMessage->code >= COAP_201_CREATED &&
        (receivedMessage->type != COAP_TYPE_ACK || transactionMessage->mid == receivedMessage->mid)) {
        len = coap_get_header_token(receivedMessage, &token);
        if (transactionMessage->token_len == len) {
            if (len == 0 || memcmp(transactionMessage->token, token, len) == 0)
                return 1;
        }
    }

    return 0;
}

static bool prv_addPathSegment(coap_packet_t *packet, const char *segment)
{
    multi_option_t **tail = &packet->uri_path;
    while (*tail != NULL) tail = &(*tail)->next;
    coap_set_header_uri_path_segment(packet, segment);
    /* option 할당 실패로 잘린 URI를 외부로 보내지 않는다. */
    return *tail != NULL;
}

lwm2m_transaction_t * transaction_new(void * sessionH,
                                      coap_method_t method,
                                      char * altPath,
                                      lwm2m_uri_t * uriP,
                                      uint16_t mID,
                                      uint8_t token_len,
                                      uint8_t* token)
{
    lwm2m_transaction_t * transacP;
    int result;

    LOG_ARG_DBG("method: %d, altPath: \"%s\", mID: %d, token_len: %d", method, STR_NULL2EMPTY(altPath), mID, token_len);
    LOG_ARG_DBG("%s", LOG_URI_TO_STRING(uriP));

    // no transactions without peer
    if (NULL == sessionH) return NULL;

    transacP = (lwm2m_transaction_t *)lwm2m_malloc(sizeof(lwm2m_transaction_t));

    if (NULL == transacP) return NULL;
    memset(transacP, 0, sizeof(lwm2m_transaction_t));

    transacP->message = lwm2m_malloc(sizeof(coap_packet_t));
    if (NULL == transacP->message) goto error;

    coap_init_message(transacP->message, COAP_TYPE_CON, method, mID);

    transacP->peerH = sessionH;

    transacP->mID = mID;

    if (altPath != NULL)
    {
        // TODO: Support multi-segment alternative path
        if (!prv_addPathSegment(transacP->message, altPath + 1)) goto error;
    }
    if (NULL != uriP && LWM2M_URI_IS_SET_OBJECT(uriP))
    {
        char stringID[LWM2M_STRING_ID_MAX_LEN];

        result = utils_intToText(uriP->objectId, (uint8_t*)stringID, LWM2M_STRING_ID_MAX_LEN);
        if (result == 0) goto error;
        stringID[result] = 0;
        if (!prv_addPathSegment(transacP->message, stringID)) goto error;

        if (LWM2M_URI_IS_SET_INSTANCE(uriP))
        {
            result = utils_intToText(uriP->instanceId, (uint8_t*)stringID, LWM2M_STRING_ID_MAX_LEN);
            if (result == 0) goto error;
            stringID[result] = 0;
            if (!prv_addPathSegment(transacP->message, stringID)) goto error;
            if (LWM2M_URI_IS_SET_RESOURCE(uriP))
            {
                result = utils_intToText(uriP->resourceId, (uint8_t*)stringID, LWM2M_STRING_ID_MAX_LEN);
                if (result == 0) goto error;
                stringID[result] = 0;
                if (!prv_addPathSegment(transacP->message, stringID)) goto error;
#ifndef LWM2M_VERSION_1_0
                if (LWM2M_URI_IS_SET_RESOURCE_INSTANCE(uriP))
                {
                    result = utils_intToText(uriP->resourceInstanceId, (uint8_t*)stringID, LWM2M_STRING_ID_MAX_LEN);
                    if (result == 0) goto error;
                    stringID[result] = 0;
                    if (!prv_addPathSegment(transacP->message, stringID)) goto error;
                }
#endif
            }
        }
    }
    if (0 < token_len)
    {
        if (NULL != token)
        {
            coap_set_header_token(transacP->message, token, token_len);
        }
        else {
            uint8_t temp_token[COAP_TOKEN_LEN];
            transaction_generate_server_token(temp_token, token_len);
            coap_set_header_token(transacP->message, temp_token, token_len);
        }
    }

    LOG_ARG_DBG("Exiting on success. new transac=%p", (void *)transacP);
    return transacP;

error:
    LOG_DBG("Exiting on failure");
    if(transacP->message)
    {
        coap_free_header(transacP->message);
        lwm2m_free(transacP->message);
    }
    lwm2m_free(transacP);
    return NULL;
}

static void prv_destroy(lwm2m_transaction_t *transacP)
{
    LOG_ARG_DBG("Entering. transaction=%p", (void *)transacP);
    if (transacP->message)
    {
       coap_free_header(transacP->message);
       lwm2m_free(transacP->message);
       transacP->message = NULL;
    }

    if (transacP->payload) {
        lwm2m_free(transacP->payload);
        transacP->payload = NULL;
    }

    if (transacP->buffer) {
        lwm2m_free(transacP->buffer);
        transacP->buffer = NULL;
    }
    lwm2m_free(transacP->optionBuffer);
    lwm2m_free(transacP->payloadBlock);
    prv_source_release(transacP->payloadSource);

    lwm2m_free(transacP);
}

void transaction_free(lwm2m_transaction_t *transacP)
{
    if (transacP == NULL) return;
    transacP->retired = true;
    if (transacP->holdCount == 0) prv_destroy(transacP);
}

lwm2m_transaction_t *transaction_clone(const lwm2m_transaction_t *source, uint16_t mid)
{
    lwm2m_transaction_t *copy;
    coap_packet_t *message;
    if (source == NULL || source->retired || source->buffer == NULL || source->buffer_len < COAP_HEADER_LEN ||
        (source->payload_len != 0 && source->payload == NULL && source->payloadSource == NULL)) return NULL;
    copy = transaction_new(source->peerH, COAP_GET, NULL, NULL, mid, 0, NULL);
    if (copy == NULL) return NULL;
    /* parser의 옵션 문자열/분할 본문은 이 사본을 빌린다. 원본의 다음 해제/재시도를 참조하지 않는다. */
    copy->optionBuffer = lwm2m_malloc(source->buffer_len);
    if (copy->optionBuffer == NULL) goto failed;
    memcpy(copy->optionBuffer, source->buffer, source->buffer_len);
    message = copy->message;
    if (coap_parse_message(message, copy->optionBuffer, source->buffer_len) != NO_ERROR) goto failed;
    message->mid = mid;
    if (source->payloadSource != NULL) {
        if (source->payloadSource->references == UINT_MAX) goto failed;
        copy->payloadSource = source->payloadSource;
        ++copy->payloadSource->references;
        copy->payload_len = source->payload_len;
    } else if (source->payload_len != 0) {
        copy->payload = lwm2m_malloc(source->payload_len);
        if (copy->payload == NULL) goto failed;
        memcpy(copy->payload, source->payload, source->payload_len);
        copy->payload_len = source->payload_len;
    }
    copy->callback = source->callback;
    copy->userData = source->userData;
    copy->hasPreviousResponseMid = source->hasPreviousResponseMid;
    copy->previousResponseMid = source->previousResponseMid;
    return copy;
failed:
    transaction_free(copy);
    return NULL;
}

static void prv_hold(lwm2m_transaction_t *transacP)
{
    ++transacP->holdCount;
}

static void prv_release(lwm2m_transaction_t *transacP)
{
    --transacP->holdCount;
    if (transacP->holdCount == 0 && transacP->retired) prv_destroy(transacP);
}

static void prv_clear_block_response(lwm2m_context_t *context, lwm2m_transaction_t *transaction)
{
#ifdef LWM2M_CLIENT_MODE
    lwm2m_server_t *peer = utils_findServer(context, transaction->peerH);
#ifdef LWM2M_BOOTSTRAP
    if (peer == NULL) peer = utils_findBootstrapServer(context, transaction->peerH);
#endif
#elif defined(LWM2M_SERVER_MODE)
    lwm2m_client_t *peer = utils_findClient(context, transaction->peerH);
#else
    (void)context;
    (void)transaction;
    return;
#endif
#if defined(LWM2M_CLIENT_MODE) || defined(LWM2M_SERVER_MODE)
    if (peer != NULL) block2_delete(&peer->blockData, transaction->mID);
#endif
}

void transaction_remove(lwm2m_context_t * contextP,
                        lwm2m_transaction_t * transacP)
{
    lwm2m_transaction_t **link;
    if (contextP == NULL || transacP == NULL) return;
    LOG_ARG_DBG("Entering. transaction=%p", (void *)transacP);
    /* MID는 다른 session/새 교환에서 재사용될 수 있으므로 정확한 owner 항목만 분리한다. */
    link = &contextP->transactionList;
    while (*link != NULL && *link != transacP) link = &(*link)->next;
    if (*link != NULL) {
        if (!transacP->completing) prv_clear_block_response(contextP, transacP);
        *link = transacP->next;
        transacP->next = NULL;
    }
    transaction_free(transacP);
}

void transaction_complete(lwm2m_context_t *contextP, lwm2m_transaction_t *transacP, void *message)
{
    if (transacP->retired || transacP->completing) return;
    prv_hold(transacP);
    transacP->completing = true;
    /* 취소/timeout의 prefix는 callback 전에 회수한다. callback이 새 같은 MID를 만들 수 있다. */
    prv_clear_block_response(contextP, transacP);
    if (transacP->callback != NULL) transacP->callback(contextP, transacP, message);
    transaction_remove(contextP, transacP);
    prv_release(transacP);
}

size_t transaction_abort_session(lwm2m_context_t *contextP, void *sessionH)
{
    size_t aborted = 0U;
    lwm2m_transaction_t *transactionP;

    if (contextP == NULL || sessionH == NULL)
        return 0U;
    /* 진입 당시 대상만 표시한다. 콜백에서 새로 만든 같은 session 요청은 재귀적으로 쫓지 않는다. */
    for (transactionP = contextP->transactionList; transactionP != NULL; transactionP = transactionP->next) {
        if (!transactionP->completing &&
            lwm2m_session_is_equal(transactionP->peerH, sessionH, contextP->userData))
            transactionP->abortRequested = true;
    }
    while (true)
    {
        transactionP = contextP->transactionList;
        while (transactionP != NULL && (!transactionP->abortRequested || transactionP->completing ||
               !lwm2m_session_is_equal(transactionP->peerH, sessionH, contextP->userData)))
            transactionP = transactionP->next;
        if (transactionP == NULL)
            break;

        transactionP->abortRequested = false;
        transaction_complete(contextP, transactionP, NULL);
        aborted++;
    }
    return aborted;
}

bool transaction_ack_response(lwm2m_context_t *context, lwm2m_transaction_t *transaction, coap_packet_t *message)
{
    coap_packet_t ack;
    bool active;
    uint8_t result;
    if (transaction == NULL || transaction->retired || transaction->completing || transaction->acknowledgingResponse)
        return false;
    prv_hold(transaction);
    transaction->acknowledgingResponse = true;
    coap_init_message(&ack, COAP_TYPE_ACK, COAP_EMPTY_MESSAGE_CODE, message->mid);
    result = message_send(context, &ack, transaction->peerH);
    active = !transaction->retired && !transaction->completing && result == NO_ERROR;
    transaction->acknowledgingResponse = false;
    prv_release(transaction);
    return active;
}

bool transaction_handleResponse(lwm2m_context_t * contextP,
                                 void * fromSessionH,
                                 coap_packet_t * message,
                                 coap_packet_t * response)
{
    bool found = false;
    bool reset = false;
    lwm2m_transaction_t * transacP;

    LOG_DBG("Entering");
    transacP = contextP->transactionList;

    while (NULL != transacP)
    {
        if (!transacP->completing && !transacP->acknowledgingResponse &&
            lwm2m_session_is_equal(fromSessionH, transacP->peerH, contextP->userData) == true)
        {
            if (!transacP->ack_received)
            {
                if ((COAP_TYPE_ACK == message->type) || (COAP_TYPE_RST == message->type))
                {
                    if (transacP->mID == message->mid)
                    {
                        found = true;
                        transacP->ack_received = true;
                        reset = COAP_TYPE_RST == message->type;
                    }
                }
            }

            if (reset || prv_checkFinished(transacP, message))
            {
                /* 별도 CON 응답의 ACK 송신에서도 transport 콜백이 항목을 취소할 수 있다. */
                prv_hold(transacP);
                // HACK: If a message is sent from the monitor callback,
                // it will arrive before the registration ACK.
                // So we resend transaction that were denied for authentication reason.
                if (!reset)
                {
                    if (COAP_TYPE_CON == message->type && NULL != response)
                    {
                        coap_init_message(response, COAP_TYPE_ACK, 0, message->mid);
                        message_send(contextP, response, fromSessionH);
                        if (transacP->retired) {
                            prv_release(transacP);
                            return true;
                        }
                    }

                    if ((COAP_401_UNAUTHORIZED == message->code) && (COAP_MAX_RETRANSMIT > transacP->retrans_counter))
                    {
                        transacP->ack_received = false;
                        transacP->retrans_time += COAP_RESPONSE_TIMEOUT;
                        prv_release(transacP);
                        return true;
                    }
                }
                transaction_complete(contextP, transacP, message);
                prv_release(transacP);
                return true;
            }
            // if we found our guy, exit
            if (found)
            {
                time_t tv_sec = lwm2m_gettime();
                if (0 <= tv_sec)
                {
                    transacP->retrans_time = tv_sec;
                }
                if (message->code == COAP_EMPTY_MESSAGE_CODE) {
                    // if empty ack received, set timeout for separate response
                    transacP->retrans_time += COAP_SEPARATE_TIMEOUT;
                } else {
                    transacP->retrans_time += COAP_RESPONSE_TIMEOUT * transacP->retrans_counter;
                }
                return true;
            }
        }

        transacP = transacP->next;
    }
    return false;
}

bool transaction_fail(lwm2m_context_t * contextP, void * fromSessionH, uint16_t mid, uint8_t code)
{
    lwm2m_transaction_t * transacP;

    LOG_DBG("Entering");
    transacP = contextP->transactionList;

    while (NULL != transacP)
    {
        if (!transacP->completing &&
            lwm2m_session_is_equal(fromSessionH, transacP->peerH, contextP->userData) == true
         && transacP->mID == mid)
        {
            if (transacP->callback != NULL)
            {
                coap_packet_t message;
                coap_packet_t * transactionMessage = (coap_packet_t *)transacP->message;

                coap_init_message(&message, COAP_TYPE_ACK, code, mid);
                if (transactionMessage != NULL && transactionMessage->token_len > 0)
                {
                    coap_set_header_token(&message, transactionMessage->token, transactionMessage->token_len);
                }

                transaction_complete(contextP, transacP, &message);
                coap_free_header(&message);
            }
            else transaction_remove(contextP, transacP);
            return true;
        }

        transacP = transacP->next;
    }
    return false;
}

int transaction_prepare(lwm2m_transaction_t *transacP)
{
    if (transacP == NULL || transacP->retired || transacP->message == NULL) return COAP_500_INTERNAL_SERVER_ERROR;
    if (transacP->buffer == NULL)
    {
        size_t length = coap_serialize_get_size(transacP->message);
        if (length == 0 || length > UINT16_MAX)
        {
           return COAP_500_INTERNAL_SERVER_ERROR;
        }
        transacP->buffer_len = (uint16_t)length;
        transacP->buffer = (uint8_t*)lwm2m_malloc(transacP->buffer_len);
        if (transacP->buffer == NULL)
        {
           return COAP_500_INTERNAL_SERVER_ERROR;
        }

        transacP->buffer_len = coap_serialize_message(transacP->message, transacP->buffer);
        if (transacP->buffer_len == 0)
        {
            lwm2m_free(transacP->buffer);
            transacP->buffer = NULL;
            return COAP_500_INTERNAL_SERVER_ERROR;
        }
    }
    return NO_ERROR;
}

bool transaction_has_unacknowledged_con_response(const lwm2m_context_t *contextP, void *sessionH)
{
    /* NSTART=1: 요청 송신과 별개인 CoAP server의 미확인 CON 응답/Notify를 직렬화한다. */
    for (const lwm2m_transaction_t *other = contextP->transactionList; other != NULL; other = other->next)
    {
        const coap_packet_t *packet = other->message;
        if (!other->retired && !other->completing && !other->ack_received &&
            other->retrans_counter != 0 && packet != NULL && packet->type == COAP_TYPE_CON &&
            packet->code >= COAP_201_CREATED &&
            lwm2m_session_is_equal(other->peerH, sessionH, contextP->userData))
            return true;
    }
    return false;
}

static int prv_send(lwm2m_context_t *contextP, lwm2m_transaction_t *transacP)
{
    bool maxRetriesReached = false;
    const coap_packet_t *outgoing = transacP->message;
    if (transacP->retrans_counter == 0 && outgoing != NULL && outgoing->type == COAP_TYPE_CON &&
        outgoing->code >= COAP_201_CREATED &&
        transaction_has_unacknowledged_con_response(contextP, transacP->peerH))
    {
        transacP->retrans_time = lwm2m_gettime(); /* step의 최소 wake-up 1초를 사용하여 덧셈 overflow를 피한다. */
        return NO_ERROR;
    }
    if (transacP->retrans_counter != 0 && !transacP->ack_received && transacP->prepareRetry != NULL)
    {
        transacP->prepareRetry(contextP, transacP, NULL);
        if (transacP->retired || transacP->completing) return -1;
    }
    if (transaction_prepare(transacP) != NO_ERROR) {
        transaction_complete(contextP, transacP, NULL);
        return COAP_500_INTERNAL_SERVER_ERROR;
    }

    if (!transacP->ack_received)
    {
        long unsigned timeout = 0;

        if (0 == transacP->retrans_counter)
        {
            time_t tv_sec = lwm2m_gettime();
            if (0 <= tv_sec)
            {
                transacP->retrans_time = tv_sec + COAP_RESPONSE_TIMEOUT;
                transacP->retrans_counter = 1;
            }
            else
            {
                maxRetriesReached = true;
            }
        }
        else if (COAP_MAX_RETRANSMIT + 1 >= transacP->retrans_counter)
        {
            timeout = COAP_RESPONSE_TIMEOUT << (transacP->retrans_counter - 1);
        }

        if (!maxRetriesReached && COAP_MAX_RETRANSMIT + 1 >= transacP->retrans_counter)
        {
            /* 재진입한 ACK/취소가 최신 전송 상태를 보게 하며 transport 반환 뒤에는 재차 덮어쓰지 않는다. */
            transacP->retrans_time += timeout;
            transacP->retrans_counter += 1;
            uint8_t sent = lwm2m_buffer_send(transacP->peerH, transacP->buffer, transacP->buffer_len, contextP->userData);
            if (transacP->reportSendErrors && sent != NO_ERROR) return sent;
        }
        else
        {
            maxRetriesReached = true;
        }
    }
    else
    {
        LOG_WARN("ACK received but separate response timed out!");
        goto error;
    }
    if (maxRetriesReached)
    {
        goto error;
    }

    return 0;
error:
    transaction_complete(contextP, transacP, NULL);
    return -1;
}

int transaction_send(lwm2m_context_t *contextP, lwm2m_transaction_t *transacP)
{
    int result;
    if (contextP == NULL || transacP == NULL || transacP->retired || transacP->completing) return -1;
    if (transacP->sending) return COAP_503_SERVICE_UNAVAILABLE;
    prv_hold(transacP);
    transacP->sending = true;
    result = prv_send(contextP, transacP);
    transacP->sending = false;
    prv_release(transacP);
    return result;
}

void transaction_step(lwm2m_context_t * contextP,
                      time_t currentTime,
                      time_t * timeoutP)
{
    lwm2m_transaction_t * transacP;

    LOG_DBG("Entering");
    if (contextP->transactionStepActive) {
        if (*timeoutP > 1) *timeoutP = 1;
        return;
    }
    contextP->transactionStepActive = true;
    /* 진입 당시 목록 전체를 borrow한다. 콜백에서 next를 삭제해도 별도 연결/메모리는 유효하다.
     * 새 요청은 이 pass에 합류시키지 않아 재진입/오래된 currentTime의 중복 재전송을 막는다. */
    for (transacP = contextP->transactionList; transacP != NULL; transacP = transacP->next) {
        prv_hold(transacP);
        transacP->stepNext = transacP->next;
    }
    transacP = contextP->transactionList;
    while (transacP != NULL)
    {
        lwm2m_transaction_t *nextP = transacP->stepNext;

        if (!transacP->retired && transacP->retrans_time <= currentTime)
        {
            (void)transaction_send(contextP, transacP);
        }
        if (transacP->retired && *timeoutP > 1) *timeoutP = 1;
        transacP->stepNext = NULL;
        prv_release(transacP);
        transacP = nextP;
    }
    contextP->transactionStepActive = false;
    /* callback이 추가한 요청까지 최신 owner에서 다음 wake-up을 계산한다. */
    for (transacP = contextP->transactionList; transacP != NULL; transacP = transacP->next) {
        time_t interval = transacP->retrans_time > currentTime ? transacP->retrans_time - currentTime : 1;
        if (*timeoutP > interval) *timeoutP = interval;
    }
}

bool transaction_set_payload(lwm2m_transaction_t *transaction, uint8_t *buffer, size_t length) {
    // copy payload as we might need it beyond scope of the current request / method call (e.g. in case of
    // retransmissions or block transfer)
    uint8_t *transaction_payload = (uint8_t *)lwm2m_malloc(length);
    if (transaction_payload == NULL) {
        return false;
    }
    memcpy(transaction_payload, buffer, length);

    transaction->payload = transaction_payload;
    transaction->payload_len = length;
    const uint16_t lwm2m_coap_block_size = lwm2m_get_coap_block_size();
    if (length > lwm2m_coap_block_size) {
        coap_set_header_block1(transaction->message, 0, true, lwm2m_coap_block_size);
    }

    /* 첫 전송도 transaction 소유 사본을 참조한다. caller 버퍼는 이 함수 반환 뒤 해제 가능하다. */
    coap_set_payload(transaction->message, transaction_payload, MIN(length, lwm2m_coap_block_size));
    return true;
}

bool transaction_set_payload_block(lwm2m_transaction_t *transaction, size_t offset, size_t length)
{
    if (transaction == NULL || offset > transaction->payload_len || length > transaction->payload_len - offset)
        return false;
    if (transaction->payloadSource != NULL) {
        if (length == 0 || length > 1024U) return false;
        if (transaction->payloadBlockCapacity < length) {
            uint8_t *next = lwm2m_malloc(length);
            if (next == NULL) return false;
            lwm2m_free(transaction->payloadBlock);
            transaction->payloadBlock = next;
            transaction->payloadBlockCapacity = length;
        }
        if (transaction->payloadSource->source.read(transaction->payloadSource->source.userData,
                offset, transaction->payloadBlock, length) != length) return false;
        coap_set_payload(transaction->message, transaction->payloadBlock, length);
    } else {
        if (length != 0 && transaction->payload == NULL) return false;
        coap_set_payload(transaction->message, length == 0 ? NULL : transaction->payload + offset, length);
    }
    return true;
}

bool transaction_set_stream(lwm2m_transaction_t *transaction, const lwm2m_payload_source_t *source)
{
    struct _lwm2m_payload_source_state *state;
    uint16_t size = lwm2m_get_coap_block_size();
    if (source == NULL) return false;
    if (source->close == NULL) return false;
    if (transaction == NULL || transaction->payload != NULL || transaction->payloadSource != NULL ||
        source->read == NULL || source->length == 0 || source->length > UINT32_MAX ||
        size < 16U || size > 1024U || (size & (size - 1U)) != 0) {
        source->close(source->userData);
        return false;
    }
    state = lwm2m_malloc(sizeof(*state));
    if (state == NULL) { source->close(source->userData); return false; }
    state->references = 1;
    state->source = *source;
    transaction->payloadSource = state;
    transaction->payload_len = source->length;
    if (!transaction_set_payload_block(transaction, 0, MIN(source->length, size))) {
        transaction->payloadSource = NULL;
        transaction->payload_len = 0;
        prv_source_release(state);
        return false;
    }
    if (source->length > size) coap_set_header_block1(transaction->message, 0, true, size);
    return true;
}

bool transaction_free_userData(lwm2m_context_t * context, lwm2m_transaction_t * transaction)
{
    lwm2m_transaction_t * target = context->transactionList;
    while (target != NULL){
        if (target->userData == transaction->userData && target != transaction) return false;
        target = target->next;
    }
    lwm2m_free(transaction->userData);
    transaction->userData = NULL;
    return true;
}

/*
 * Remove transactions from a specific client.
 */
void transaction_remove_client(lwm2m_context_t *contextP, lwm2m_client_t *clientP) {
    if (contextP == NULL || clientP == NULL) return;
    /* 등록 해제도 terminal callback을 통보한다. callback 재진입 뒤에는 owner가
     * 최신 목록을 조회하며 진입 당시 요청만 종결한다. clientP는 다시 참조하지 않는다. */
    (void)transaction_abort_session(contextP, clientP->sessionH);
}
