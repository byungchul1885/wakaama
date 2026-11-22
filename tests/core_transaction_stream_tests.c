#include "tests.h"
#include "connection.h"
#include "helper/faults.h"
#include "response_history.h"
#include <string.h>

#ifdef WAKAAMA_TEST_FAULTS
/* 실제 packet/transaction 경로에 불변 원본 구간을 공급한다. 전체 본문은 만들지 않는다. */
typedef struct {
    size_t length;
    size_t failAt;
    unsigned closes;
    unsigned reads;
} source_state_t;
static unsigned completed;
static uint8_t completionCode;
static size_t read_source(void *data, size_t offset, uint8_t *buffer, size_t length)
{
    source_state_t *s = data;
    size_t i;
    ++s->reads;
    if (offset >= s->failAt || offset > s->length || length > s->length - offset || length > 1024U) return 0;
    for (i = 0; i < length; ++i) buffer[i] = (uint8_t)((offset + i) ^ ((offset + i) >> 8) ^ 0xa7);
    return length;
}
static void close_source(void *data) { ++((source_state_t *)data)->closes; }
static void result(lwm2m_context_t *context, lwm2m_transaction_t *transaction, void *data)
{
    (void)context; (void)transaction;
    ++completed;
    completionCode = data == NULL ? 0 : ((coap_packet_t *)data)->code;
}
static void start(lwm2m_context_t *context)
{
    memset(context, 0, sizeof(*context)); context->nextMID = 11;
    completed = 0; completionCode = 0;
    test_clock_set(100); test_malloc_fail_after(SIZE_MAX); test_malloc_reset_maximum_size();
    test_reset_response_history();
    CU_ASSERT_TRUE(lwm2m_set_coap_block_size(1024));
}
static void finish(lwm2m_context_t *context)
{
    response_history_clear(context);
    while (context->transactionList != NULL) transaction_remove(context, context->transactionList);
    CU_ASSERT_EQUAL(test_malloc_live_allocations(), 0);
    test_malloc_fault_disable(); test_clock_reset();
    CU_ASSERT_TRUE(lwm2m_set_coap_block_size(LWM2M_COAP_DEFAULT_BLOCK_SIZE));
}
static lwm2m_transaction_t *request(lwm2m_context_t *context, source_state_t *state)
{
    const uint8_t token[] = {1, 0, 255, 128};
    lwm2m_payload_source_t source = {state->length, read_source, close_source, state};
    lwm2m_transaction_t *t = transaction_new((void *)(uintptr_t)1, COAP_PUT, NULL, NULL, context->nextMID++, sizeof(token), (uint8_t *)token);
    CU_ASSERT_PTR_NOT_NULL(t);
    if (t == NULL) return NULL;
    if (!transaction_set_stream(t, &source)) {transaction_free(t); return NULL;}
    coap_set_header_uri_path(t->message, "/3/0/1");
    t->callback = result;
    context->transactionList = (lwm2m_transaction_t *)LWM2M_LIST_ADD(context->transactionList, t);
    CU_ASSERT_EQUAL(transaction_send(context, t), NO_ERROR);
    return t;
}
static void deliver(lwm2m_context_t *context, coap_packet_t *ack)
{
    uint8_t wire[128]; size_t length = coap_serialize_message(ack, wire);
    lwm2m_handle_packet(context, wire, length, (void *)(uintptr_t)1);
    coap_free_header(ack);
}
static void clone_keeps_only_a_block_and_closes_after_the_last_owner(void)
{
    lwm2m_context_t context;
    source_state_t state = {64U * 1024U * 1024U, SIZE_MAX, 0, 0};
    lwm2m_transaction_t *first, *copy;
    start(&context); first = request(&context, &state); CU_ASSERT_PTR_NOT_NULL_FATAL(first);
    copy = transaction_clone(first, 20); CU_ASSERT_PTR_NOT_NULL_FATAL(copy);
    CU_ASSERT_PTR_NULL(copy->payload); CU_ASSERT_EQUAL(copy->payload_len, state.length);
    transaction_remove(&context, first); CU_ASSERT_EQUAL(state.closes, 0);
    CU_ASSERT_TRUE(transaction_set_payload_block(copy, 32U * 1024U * 1024U + 17U, 511));
    CU_ASSERT_EQUAL(((coap_packet_t *)copy->message)->payload_len, 511);
    CU_ASSERT(test_malloc_maximum_size() < 4096);
    transaction_free(copy); CU_ASSERT_EQUAL(state.closes, 1); finish(&context);
}
static void packet_large_source_is_complete_under_late_resize_and_retransmission(void)
{
    lwm2m_context_t context;
    source_state_t state = {64U * 1024U * 1024U + 17U, SIZE_MAX, 0, 0};
    size_t offset = 0; unsigned steps = 0; bool resized = false;
    start(&context); CU_ASSERT_PTR_NOT_NULL_FATAL(request(&context, &state));
    while (context.transactionList != NULL && offset < state.length && ++steps < 140000U) {
        coap_packet_t *sent = context.transactionList->message;
        coap_packet_t ack;
        size_t i; bool bytesMatch = true; bool retry = offset == 2048 && !resized;
        uint16_t blockSize = retry || resized ? 512 : 1024;
        CU_ASSERT_EQUAL((size_t)sent->block1_num * sent->block1_size, offset);
        for (i = 0; i < sent->payload_len; ++i) if (sent->payload[i] != (uint8_t)((offset + i) ^ ((offset + i) >> 8) ^ 0xa7)) bytesMatch = false;
        CU_ASSERT_TRUE(bytesMatch);
        if (offset == 0) {
            unsigned reads = state.reads;
            size_t length = context.transactionList->buffer_len;
            uint8_t old[1200];
            CU_ASSERT_TRUE_FATAL(length <= sizeof(old)); memcpy(old, context.transactionList->buffer, length);
            CU_ASSERT_EQUAL(transaction_send(&context, context.transactionList), NO_ERROR);
            CU_ASSERT_EQUAL(state.reads, reads); CU_ASSERT_EQUAL(memcmp(old, context.transactionList->buffer, length), 0);
        }
        coap_init_message(&ack, COAP_TYPE_ACK, retry ? COAP_413_ENTITY_TOO_LARGE : sent->block1_more ? COAP_231_CONTINUE : COAP_204_CHANGED, sent->mid);
        coap_set_header_token(&ack, sent->token, sent->token_len);
        coap_set_header_block1(&ack, retry ? 0 : sent->block1_num, !retry && sent->block1_more, blockSize);
        if (retry) resized = true; else offset += sent->payload_len;
        deliver(&context, &ack);
    }
    CU_ASSERT_EQUAL(offset, state.length); CU_ASSERT_EQUAL(completed, 1);
    CU_ASSERT_EQUAL(completionCode, COAP_204_CHANGED); CU_ASSERT_EQUAL(state.closes, 1);
    CU_ASSERT_PTR_NULL(context.transactionList); CU_ASSERT(test_malloc_maximum_size() < 4096);
    finish(&context);
}
static void read_error_and_session_abort_release_the_source_once(void)
{
    unsigned pass;
    for (pass = 0; pass < 2; ++pass) {
        lwm2m_context_t context;
        source_state_t state = {4096, pass == 0 ? 1024 : SIZE_MAX, 0, 0};
        coap_packet_t ack; coap_packet_t *sent;
        start(&context); CU_ASSERT_PTR_NOT_NULL_FATAL(request(&context, &state));
        if (pass == 0) {
            sent = context.transactionList->message;
            coap_init_message(&ack, COAP_TYPE_ACK, COAP_231_CONTINUE, sent->mid);
            coap_set_header_token(&ack, sent->token, sent->token_len); coap_set_header_block1(&ack, 0, true, 1024);
            deliver(&context, &ack); CU_ASSERT_EQUAL(completionCode, COAP_500_INTERNAL_SERVER_ERROR);
        } else {CU_ASSERT_EQUAL(transaction_abort_session(&context, (void *)(uintptr_t)1), 1);}
        CU_ASSERT_EQUAL(completed, 1); CU_ASSERT_EQUAL(state.closes, 1); CU_ASSERT_PTR_NULL(context.transactionList); finish(&context);
    }
}
static void source_setup_allocation_failures_always_consume_once(void)
{
    size_t fail;
    for (fail = 0; fail < 3; ++fail) {
        lwm2m_context_t context;
        source_state_t state = {4096, SIZE_MAX, 0, 0};
        lwm2m_payload_source_t source = {state.length, read_source, close_source, &state};
        lwm2m_transaction_t *t;
        start(&context); t = transaction_new((void *)(uintptr_t)1, COAP_PUT, NULL, NULL, 1, 0, NULL);
        CU_ASSERT_PTR_NOT_NULL_FATAL(t); test_malloc_fail_after(fail);
        if (fail < 2) {CU_ASSERT_FALSE(transaction_set_stream(t, &source));}
        else {CU_ASSERT_TRUE(transaction_set_stream(t, &source));}
        transaction_free(t); CU_ASSERT_EQUAL(state.closes, 1); finish(&context);
    }
}
#ifdef LWM2M_SERVER_MODE
static void dm_result(lwm2m_context_t *context, uint16_t client, lwm2m_uri_t *uri, int status,
                      block_info_t *block, lwm2m_media_type_t format,
                      uint8_t *bytes, size_t length, void *data)
{
    (void)context; (void)client; (void)uri; (void)block; (void)format;
    (void)bytes; (void)length; (void)data; ++completed; completionCode = (uint8_t)status;
}
static void public_apis_consume_invalid_and_unavailable_sources(void)
{
    unsigned pass;
    for (pass = 0; pass < 6; ++pass) {
        lwm2m_context_t context;
        lwm2m_uri_t uri;
        source_state_t state = {4096, SIZE_MAX, 0, 0};
        lwm2m_payload_source_t source = {state.length, read_source, close_source, &state};
        const uint8_t token[] = {0xff, 0, 0x80};
        int status;
        start(&context); CU_ASSERT(lwm2m_stringToUri("/3/0/1", 6, &uri) != 0);
        if (pass == 0) status = lwm2m_dm_write_stream(NULL, 1, &uri, LWM2M_CONTENT_OPAQUE, false, &source, token, sizeof(token), dm_result, NULL);
        else if (pass == 1) status = lwm2m_dm_write_stream(&context, 1, NULL, LWM2M_CONTENT_OPAQUE, false, &source, token, sizeof(token), dm_result, NULL);
        else if (pass == 2) status = lwm2m_dm_write_stream(&context, 1, &uri, LWM2M_CONTENT_OPAQUE, false, &source, token, 9, dm_result, NULL);
        else if (pass == 3) status = lwm2m_dm_write_stream(&context, 1, &uri, LWM2M_CONTENT_OPAQUE, false, &source, token, sizeof(token), dm_result, NULL);
#ifndef LWM2M_VERSION_1_0
        else if (pass == 4) status = lwm2m_dm_composite_stream(&context, 1, true, LWM2M_CONTENT_OPAQUE, &source, token, sizeof(token), dm_result, NULL);
        else status = lwm2m_dm_composite_stream(&context, 1, true, LWM2M_CONTENT_SENML_CBOR, &source, token, sizeof(token), dm_result, NULL);
#else
        else {source.length = 0; status = lwm2m_dm_write_stream(&context, 1, &uri, LWM2M_CONTENT_OPAQUE, false, &source, token, sizeof(token), dm_result, NULL);}
#endif
        CU_ASSERT(status != NO_ERROR); CU_ASSERT_EQUAL(state.closes, 1);
        CU_ASSERT_EQUAL(state.reads, 0); CU_ASSERT_PTR_NULL(context.transactionList); finish(&context);
    }
}
static void public_apis_own_source_through_allocation_failures_and_abort(void)
{
    unsigned composite; size_t fail;
    for (composite = 0; composite < 2; ++composite) for (fail = 0; fail < 32; ++fail) {
        lwm2m_context_t context;
        lwm2m_client_t client;
        lwm2m_uri_t uri;
        source_state_t state = {64U * 1024U * 1024U, SIZE_MAX, 0, 0};
        lwm2m_payload_source_t source = {state.length, read_source, close_source, &state};
        const uint8_t token[] = {0xff, 0, 0x80}; int status;
        start(&context); memset(&client, 0, sizeof(client));
        client.internalID = 1; client.sessionH = (void *)(uintptr_t)1; context.clientList = &client;
        CU_ASSERT(lwm2m_stringToUri("/3/0/1", 6, &uri) != 0);
        test_malloc_fail_once_after(fail);
#ifndef LWM2M_VERSION_1_0
        if (composite) status = lwm2m_dm_composite_stream(&context, 1, true, LWM2M_CONTENT_SENML_CBOR, &source, token, sizeof(token), dm_result, NULL);
        else
#endif
            status = lwm2m_dm_write_stream(&context, 1, &uri, LWM2M_CONTENT_OPAQUE, false, &source, token, sizeof(token), dm_result, NULL);
        if (status == NO_ERROR) {
            coap_packet_t *sent = context.transactionList->message;
            CU_ASSERT_EQUAL(state.closes, 0); CU_ASSERT_EQUAL(sent->token_len, sizeof(token));
            CU_ASSERT_EQUAL(memcmp(sent->token, token, sizeof(token)), 0);
#ifndef LWM2M_VERSION_1_0
            CU_ASSERT_EQUAL(sent->code, composite ? COAP_IPATCH : COAP_PUT);
#endif
        }
        /* DM wrapper 소유 userData도 terminal callback을 통해 해제한다. */
        transaction_abort_session(&context, client.sessionH);
        CU_ASSERT_EQUAL(state.closes, 1); CU_ASSERT(completed <= 1);
        CU_ASSERT(test_malloc_maximum_size() < 4096); context.clientList = NULL; finish(&context);
    }
}
#endif

#endif
CU_ErrorCode create_transaction_stream_test_suit(void)
{
#ifdef WAKAAMA_TEST_FAULTS
    CU_pSuite suite = CU_add_suite("transaction stream", NULL, NULL);
    struct TestTable tests[] = {
        {"shared source lifetime and bounded allocation", clone_keeps_only_a_block_and_closes_after_the_last_owner},
        {"64 MiB plus tail with resize and retransmission", packet_large_source_is_complete_under_late_resize_and_retransmission},
        {"read failure and session abort", read_error_and_session_abort_release_the_source_once},
        {"allocation failure consumes the source", source_setup_allocation_failures_always_consume_once},
        #ifdef LWM2M_SERVER_MODE
        {"public stream validation consumes once", public_apis_consume_invalid_and_unavailable_sources},
        {"public stream allocation and abort ownership", public_apis_own_source_through_allocation_failures_and_abort},
#endif
        {NULL, NULL}
    };
    if (suite == NULL) return CU_get_error();
    return add_tests(suite, tests);
#else
    return CUE_SUCCESS;
#endif
}
