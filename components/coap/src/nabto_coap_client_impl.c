#include "nabto_coap_client_impl.h"

// Stamps are ordered by their signed 32 bit difference, so no timeout
// may put a deadline 2^31 ms or more ahead. Timeouts are clamped to
// this before they are used.
#define NABTO_COAP_CLIENT_MAX_TIMEOUT (1u << 30)

static void nabto_coap_client_next_token(struct nabto_coap_client* client, nabto_coap_token* tokenOut);
static struct nabto_coap_client_request* nabto_coap_client_find_request(struct nabto_coap_client* client, struct nabto_coap_incoming_message* message, void* connection);

static bool nabto_coap_client_request_need_send(struct nabto_coap_client_request* request, uint32_t now);
static bool nabto_coap_client_request_need_wait(struct nabto_coap_client_request* requst);
static void nabto_coap_client_response_free(struct nabto_coap_client_response* response);
static void nabto_coap_client_request_drop_response(struct nabto_coap_client_request* request);

static uint8_t* nabto_coap_client_request_create_packet(struct nabto_coap_client_request* request, uint32_t now, uint8_t* buffer, uint8_t* end, void** connection, bool keepIfTooSmall);
static void nabto_coap_client_request_sent(struct nabto_coap_client_request* request, uint32_t now);
static uint32_t nabto_coap_client_ack_timeout(struct nabto_coap_client* client, uint8_t retransmissions);

static uint16_t nabto_coap_client_next_message_id(struct nabto_coap_client* client);

/**
 * Take the block size the server asked for. RFC 7959 section 2.5: "the
 * client SHOULD heed the preference indicated and, for all further
 * blocks, use the block size preferred by the server or a smaller one" --
 * so a smaller size is adopted and a larger one ignored. Only ever
 * shrinking is also what keeps block1Offset a multiple of the size in
 * force, which is what makes the block number below exact. A size small
 * enough to push the block number past its 20 bit field is refused
 * rather than encoded as a malformed option.
 *
 * @return true if the size was adopted.
 */
static bool nabto_coap_client_block1_adopt_size(struct nabto_coap_client_request* request, uint32_t szx)
{
    if (szx >= request->block1Size) {
        return false;
    }
    if ((request->payloadLength >> (szx + 4)) > NABTO_COAP_BLOCK_NUM_MAX) {
        return false;
    }
    request->block1Size = szx;
    return true;
}

enum nabto_coap_client_block1_result {
    NABTO_COAP_CLIENT_BLOCK1_ADVANCED, // the chunk in flight was acknowledged
    NABTO_COAP_CLIENT_BLOCK1_STALE,    // a repeat for a chunk already acknowledged
    NABTO_COAP_CLIENT_BLOCK1_BAD       // a chunk we never sent
};

/**
 * A success response carrying a Block1 option acknowledges one chunk of
 * the request body. The server echoes the block number it received with
 * the block size it wants used from here (RFC 7959 section 2.5, figure
 * 3), so the number counts in the size the chunk was sent with, not in
 * the one the response asks for: the offset advances by what was sent,
 * and only then is a smaller size adopted.
 */
static enum nabto_coap_client_block1_result nabto_coap_client_block1_advance(struct nabto_coap_client_request* request, uint32_t block1)
{
    size_t blockSize = nabto_coap_block_size_from_szx(request->block1Size);
    uint32_t current = (uint32_t)(request->block1Offset / blockSize);
    uint32_t num = NABTO_COAP_BLOCK_NUM(block1);

    if (num < current) {
        // The server resends its 2.31 Continue for a retransmitted chunk,
        // and responses are matched by token alone, so a Continue for an
        // earlier chunk arrives while the next one is in flight.
        return NABTO_COAP_CLIENT_BLOCK1_STALE;
    }
    if (num > current) {
        return NABTO_COAP_CLIENT_BLOCK1_BAD;
    }

    size_t rest = request->payloadLength - request->block1Offset;
    request->block1Offset += (rest > blockSize) ? blockSize : rest;

    nabto_coap_client_block1_adopt_size(request, NABTO_COAP_BLOCK_SIZE(block1));
    return NABTO_COAP_CLIENT_BLOCK1_ADVANCED;
}

/**
 * Queue the next packet of this request: another Block1 chunk, another
 * Block2 block, or the transfer restarted at block zero.
 */
static void nabto_coap_client_request_send_again(struct nabto_coap_client_request* request)
{
    request->state = NABTO_COAP_CLIENT_REQUEST_STATE_SEND_REQUEST;
    request->messageId = nabto_coap_client_next_message_id(request->client);
    request->retransmissions = 0;
}

/**
 * The request is an accepted observe registration and the response it
 * holds is a notification, so its callback keeps it waiting for the
 * next one rather than ending it.
 */
static bool nabto_coap_client_request_is_observing(struct nabto_coap_client_request* request)
{
    return request->isObserve && !request->observeDeregister &&
        request->response != NULL && request->response->hasObserve &&
        request->status != NABTO_COAP_CLIENT_STATUS_STOPPED &&
        request->status != NABTO_COAP_CLIENT_STATUS_TIMEOUT &&
        request->status != NABTO_COAP_CLIENT_STATUS_RESET;
}

/********************************************************************
 * Implementation of functions used from the coap client integrator *
 ********************************************************************/

nabto_coap_error nabto_coap_client_init(struct nabto_coap_client* client, struct nn_allocator* allocator, nabto_coap_notify_event notifyEvent, void* userData)
{
    memset(client, 0, sizeof(struct nabto_coap_client));
    client->allocator = *allocator;
    client->settings.ackTimeoutMilliseconds = NABTO_COAP_ACK_TIMEOUT;
    client->settings.maxRetransmits = NABTO_COAP_MAX_RETRANSMITS;
    client->settings.maxResponsePayload = SIZE_MAX;
    client->messageIdCounter = 0;
    client->tokenCounter = 0;
    client->notifyEvent = notifyEvent;
    client->userData = userData;

    client->requestsSentinel = client->allocator.calloc(1, sizeof(struct nabto_coap_client_request));
    if (client->requestsSentinel == NULL) {
        return NABTO_COAP_ERROR_OUT_OF_MEMORY;
    }
    client->requestsSentinel->next = client->requestsSentinel;
    client->requestsSentinel->prev = client->requestsSentinel;
    return NABTO_COAP_ERROR_OK;
}

void nabto_coap_client_destroy(struct nabto_coap_client* client)
{
    nn_allocator_free(&client->allocator, client->requestsSentinel);
    //client->allocator.free(client->requestsSentinel);
    client->requestsSentinel = NULL;
}

void nabto_coap_client_limit_response_size(struct nabto_coap_client* client, size_t limit)
{
    client->settings.maxResponsePayload = limit;
}

// insert request after e1 such that the chain e1->e2->e3 emerges
void nabto_coap_client_insert_request_into_list(struct nabto_coap_client_request* e1, struct nabto_coap_client_request* request)
{
    struct nabto_coap_client_request* e2 = request;
    struct nabto_coap_client_request* e3 = e1->next;
    e1->next = e2;
    e2->next = e3;
    e3->prev = e2;
    e2->prev = e1;
}

// remove request such that e1->request->e2 becomes e1->e2
void nabto_coap_client_remove_request_from_list(struct nabto_coap_client_request* request)
{
    struct nabto_coap_client_request* e1 = request->prev;
    struct nabto_coap_client_request* e2 = request->next;
    e1->next = e2;
    e2->prev = e1;
}

void nabto_coap_client_handle_callback(struct nabto_coap_client* client)
{
    struct nabto_coap_client_request* iterator = client->requestsSentinel->next;
    while(iterator != client->requestsSentinel) {
        if (iterator->state == NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK) {
            if (nabto_coap_client_request_is_observing(iterator)) {
                // Observe notification: keep request alive for more
                // notifications. Only re-arm when the response actually
                // carries the Observe option — otherwise the server didn't
                // honor the registration (or returned an error) and the
                // request must complete normally so it doesn't get stuck
                // in WAIT_RESPONSE forever.
                // Idle-timeout while observing is suppressed by
                // request_need_wait(); the caller's configured timeout is
                // preserved so a later deregister exchange still times out.
                iterator->state = NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_RESPONSE;
                iterator->status = NABTO_COAP_CLIENT_STATUS_OBSERVE_NOTIFICATION;
                iterator->endHandler(iterator, iterator->endHandlerUserData);
            } else {
                if (iterator->status == NABTO_COAP_CLIENT_STATUS_OBSERVE_NOTIFICATION) {
                    // The observation is over: a response without an
                    // Observe option, such as the error the server ends
                    // it with (RFC 7641 section 3.2) or the answer to a
                    // deregistration. Report a completed request, so the
                    // end handler can tell it from another notification.
                    iterator->status = NABTO_COAP_CLIENT_STATUS_OK;
                }
                iterator->state = NABTO_COAP_CLIENT_REQUEST_STATE_DONE;
                iterator->endHandler(iterator, iterator->endHandlerUserData);
            }
            // This potentially modifies the iterator if the user
            // decides to free the request in the callback.
            return;
        }
        iterator = iterator->next;
    }
}

enum nabto_coap_client_next_event nabto_coap_client_get_next_event(struct nabto_coap_client* client, uint32_t now)
{
    if (client->needSendRst) {
        return NABTO_COAP_CLIENT_NEXT_EVENT_SEND;
    }

    if (client->needSendAck) {
        return NABTO_COAP_CLIENT_NEXT_EVENT_SEND;
    }

    if (client->requestsSentinel->next == client->requestsSentinel) {
        return NABTO_COAP_CLIENT_NEXT_EVENT_NOTHING;
    }

    bool shouldWait = false;
    struct nabto_coap_client_request* iterator = client->requestsSentinel->next;
    while(iterator != client->requestsSentinel) {
        if (iterator->state == NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK) {
            return NABTO_COAP_CLIENT_NEXT_EVENT_CALLBACK;
        }
        if (nabto_coap_client_request_need_send(iterator, now)) {
            return NABTO_COAP_CLIENT_NEXT_EVENT_SEND;
        }
        if (nabto_coap_client_request_need_wait(iterator)) {
            shouldWait = true;
        }
        iterator = iterator->next;
    }

    if (shouldWait) {
        return NABTO_COAP_CLIENT_NEXT_EVENT_WAIT;
    } else {
        return NABTO_COAP_CLIENT_NEXT_EVENT_NOTHING;
    }
}

void nabto_coap_client_send_ack(struct nabto_coap_client* client, struct nabto_coap_incoming_message* message, void* connection)
{
    client->needSendAck = true;
    client->messageIdAck = message->messageId;
    client->connectionAck = connection;
}

enum nabto_coap_client_status nabto_coap_client_parse_and_handle_response(struct nabto_coap_client_request* request, struct nabto_coap_incoming_message* message, void* connection)
{
    struct nabto_coap_client_response* response = request->response;
    struct nabto_coap_client* client = request->client;

    // A message is the start of a fresh response unless it is a Block2
    // continuation (Block2 with non-zero offset). For a fresh response we
    // must clear any stale payload/options carried over from a previous
    // exchange (notably, earlier observe notifications reuse the same
    // response struct).
    bool isFreshResponse =
        !(message->hasBlock2 && NABTO_COAP_BLOCK_OFFSET(message->block2) > 0);

    if (response == NULL) {
        response = client->allocator.calloc(1, sizeof(struct nabto_coap_client_response));
        if (response == NULL) {
            return NABTO_COAP_CLIENT_STATUS_DECODE_ERROR;
        }
        response->request = request;
        request->response = response;
    } else if (isFreshResponse) {
        if (response->payload) {
            client->allocator.free(response->payload);
            response->payload = NULL;
        }
        response->payloadLength = 0;
        response->hasContentFormat = false;
        response->hasObserve = false;
        request->hasBlock2 = false;
        request->block2 = 0;
    }

    response->code = message->code;
    response->messageId = message->messageId;

    if (message->hasContentFormat) {
        response->hasContentFormat = true;
        response->contentFormat = message->contentFormat;
    }

    if (message->hasObserve) {
        response->hasObserve = true;
        response->observe = message->observe;
    }

    if (message->hasBlock2 && NABTO_COAP_BLOCK_OFFSET(message->block2) < response->payloadLength) {
        // A block we already hold. The server retransmits a block whose
        // ack it did not see, so this arrives while our request for the
        // next block is in flight. Acknowledge it again -- otherwise the
        // server keeps retransmitting -- and leave the body alone.
        // Checked before the size limit, because counting a duplicate
        // against the limit would fail a body that fits.
        if (NABTO_COAP_BLOCK_OFFSET(message->block2) + message->payloadLength > response->payloadLength) {
            // Overlaps the end, so it is not a copy of what we have and
            // there is no way to place it.
            nabto_coap_client_request_drop_response(request);
            return NABTO_COAP_CLIENT_STATUS_DECODE_ERROR;
        }
        if (message->type == NABTO_COAP_TYPE_CON) {
            nabto_coap_client_send_ack(client, message, connection);
        }
        return NABTO_COAP_CLIENT_STATUS_OK;
    }

    // Bound the response body, whether it arrives as Block2 blocks or
    // in a single packet.
    if (response->payloadLength + message->payloadLength > client->settings.maxResponsePayload) {
        // End the request now with its own status. Only dropping the body
        // would leave the request waiting until it times out.
        nabto_coap_client_request_drop_response(request);
        if (message->type == NABTO_COAP_TYPE_CON) {
            nabto_coap_client_send_ack(client, message, connection);
        }
        request->status = NABTO_COAP_CLIENT_STATUS_RESPONSE_TOO_LARGE;
        request->state = NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK;
        return NABTO_COAP_CLIENT_STATUS_DECODE_ERROR;
    }

    if (message->hasBlock2) {
        size_t offset = NABTO_COAP_BLOCK_OFFSET(message->block2);
        if (offset != response->payloadLength) {
            // A gap: blocks before this one are missing. Duplicates were
            // dealt with above, so this can only be a hole in the body.
            nabto_coap_client_request_drop_response(request);
            return NABTO_COAP_CLIENT_STATUS_DECODE_ERROR;
        }

        if (NABTO_COAP_BLOCK_MORE(message->block2) && message->payloadLength != NABTO_COAP_BLOCK_SIZE_ABSOLUTE(message->block2)) {
            nabto_coap_client_request_drop_response(request);
            return NABTO_COAP_CLIENT_STATUS_DECODE_ERROR;
        }

        void* payload = client->allocator.calloc(1, (response->payloadLength + message->payloadLength + 1));
        if (!payload) {
            nabto_coap_client_request_drop_response(request);
            return NABTO_COAP_CLIENT_STATUS_DECODE_ERROR;
        }
        if (response->payload) {
            memcpy(payload, response->payload, response->payloadLength);
            client->allocator.free(response->payload);
        }
        memcpy((uint8_t*)payload + response->payloadLength, message->payload, message->payloadLength);
        response->payload = payload;
        response->payloadLength = response->payloadLength + message->payloadLength;

        request->hasBlock2 = true;
        request->block2 = ((NABTO_COAP_BLOCK_NUM(message->block2) + 1) << 4) + (NABTO_COAP_BLOCK_SIZE(message->block2));
    } else {
        if (message->payloadLength > 0) {
            response->payload = (uint8_t*)client->allocator.calloc(1, message->payloadLength + 1);
            if (response->payload == NULL) {
                nabto_coap_client_request_drop_response(request);
                return NABTO_COAP_CLIENT_STATUS_DECODE_ERROR;
            }
            memcpy(response->payload, message->payload, message->payloadLength);
            response->payloadLength = message->payloadLength;
        }
    }

    if (message->hasBlock1) {
        // RFC 7959 section 2.9.3: "a 4.13 response with a smaller SZX in
        // its Block1 Option than requested is a hint to try a smaller
        // SZX". The server keeps nothing of a transfer it refused, so the
        // body has to go again from block zero. Once only, or a server
        // that answers 4.13 to everything would loop us.
        if (message->code == NABTO_COAP_CODE_REQUEST_ENTITY_TOO_LARGE &&
            !request->block1Restarted &&
            nabto_coap_client_block1_adopt_size(request, NABTO_COAP_BLOCK_SIZE(message->block1)))
        {
            request->block1Restarted = true;
            request->block1Offset = 0;
            nabto_coap_client_request_send_again(request);
            return NABTO_COAP_CLIENT_STATUS_OK;
        }

        // Only a success acknowledges a chunk. An error ends the exchange
        // whatever Block1 it echoes.
        if ((message->code >> 5) == 2) {
            switch (nabto_coap_client_block1_advance(request, message->block1)) {
                case NABTO_COAP_CLIENT_BLOCK1_STALE:
                    // The chunk in flight is still in flight; nothing to do.
                    return NABTO_COAP_CLIENT_STATUS_OK;
                case NABTO_COAP_CLIENT_BLOCK1_BAD:
                    nabto_coap_client_request_drop_response(request);
                    return NABTO_COAP_CLIENT_STATUS_DECODE_ERROR;
                case NABTO_COAP_CLIENT_BLOCK1_ADVANCED:
                    break;
            }

            if (request->block1Offset < request->payloadLength) {
                // More of the body to hand over before there is a response.
                nabto_coap_client_request_send_again(request);
                return NABTO_COAP_CLIENT_STATUS_OK;
            }
        }
    }

    if (message->hasBlock2 && NABTO_COAP_BLOCK_MORE(message->block2)) {
        if (message->type == NABTO_COAP_TYPE_CON) {
            nabto_coap_client_send_ack(client, message, connection);
        }
        nabto_coap_client_request_send_again(request);
    } else {
        // The body is sent and the response is whole, so this is the end
        // of the exchange. A 2.31 Continue here is a server that asked for
        // more of a body it already has; it is handed to the caller as it
        // stands rather than turned into an error of our own.
        if (message->type == NABTO_COAP_TYPE_CON) {
            nabto_coap_client_send_ack(client, message, connection);
        }
        request->state = NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK;
    }

    return NABTO_COAP_CLIENT_STATUS_OK;
}

void nabto_coap_client_handle_ack(struct nabto_coap_client* client, struct nabto_coap_incoming_message* message, void* connection, uint32_t now)
{
    // acks is only correlated by message id, not by tokens.
    struct nabto_coap_client_request* iterator = client->requestsSentinel->next;
    while(iterator != client->requestsSentinel) {
        if (iterator->state == NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_ACK) {
            if (iterator->messageId == message->messageId && iterator->connection == connection) {
                iterator->state = NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_RESPONSE;
                iterator->timeoutStamp = now + iterator->configuredTimeoutMilliseconds;
                return;
            }
        }
        iterator = iterator->next;
    }
}

void nabto_coap_client_handle_rst(struct nabto_coap_client* client, struct nabto_coap_incoming_message* message, void* connection)
{
    // reset's is only correlated by message id, not by tokens.
    struct nabto_coap_client_request* iterator = client->requestsSentinel->next;
    while(iterator != client->requestsSentinel) {
        // RFC 7252 section 4.2: a CON is either acknowledged or reset,
        // so once the ack has arrived a RST for it is stale. Section
        // 4.3: a NON can be reset at any time.
        if (iterator->state == NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_ACK ||
            (iterator->state == NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_RESPONSE &&
             iterator->type == NABTO_COAP_TYPE_NON))
        {
            if (iterator->messageId == message->messageId && iterator->connection == connection) {
                iterator->status = NABTO_COAP_CLIENT_STATUS_RESET;
                iterator->state = NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK;
                return;
            }
        }
        iterator = iterator->next;
    }

}

enum nabto_coap_client_status nabto_coap_client_handle_request_response(struct nabto_coap_client* client, struct nabto_coap_client_request* request, struct nabto_coap_incoming_message* message, void* connection)
{
    enum nabto_coap_client_status status;

    if (request->state == NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_ACK ||
        request->state == NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_RESPONSE)
    {
        // we are waiting for the response, handle it
        status = nabto_coap_client_parse_and_handle_response(request, message, connection);
        return status;
    } else if (request->state == NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK &&
               nabto_coap_client_request_is_observing(request))
    {
        // A notification whose callback has not run yet. The previous
        // one was ACKed when it arrived, which lets the server send the
        // next one at once, so this one can arrive first; it can also be
        // a retransmission of the pending one. A RST would cancel the
        // observation (RFC 7641 section 3.6) while the request goes back
        // to waiting for notifications that never come. RFC 7641 section
        // 1.3 only promises the client the most recent state, so the
        // newer notification replaces the pending one and the callback
        // delivers it.
        status = nabto_coap_client_parse_and_handle_response(request, message, connection);
        return status;
    } else {
        // we did not expext the packet
        if (message->type == NABTO_COAP_TYPE_NON || message->type == NABTO_COAP_TYPE_CON) {
            client->needSendRst = true;
            client->messageIdRst = message->messageId;
            client->connectionRst = request->connection;
            return NABTO_COAP_CLIENT_STATUS_OK;
        }
    }

    return NABTO_COAP_CLIENT_STATUS_OK;
}

enum nabto_coap_client_status nabto_coap_client_handle_packet(struct nabto_coap_client* client, uint32_t now, const uint8_t* packet, size_t packetSize, void* connection)
{
    struct nabto_coap_incoming_message message;
    if (!nabto_coap_parse_message(packet, packetSize, &message)) {
        return NABTO_COAP_CLIENT_STATUS_DECODE_ERROR;
    }

    // RFC 7959 section 2.1: "Either Block option MUST NOT occur more than
    // once in a single message." Section 2.2: the block size 7 "is
    // reserved, i.e., MUST NOT be sent". Neither response can be acted
    // on, so reject it and, when it is a message that can be reset, say
    // so. The server rejects both on the way in as well.
    if (message.hasRepeatedBlockOption ||
        (message.hasBlock1 && NABTO_COAP_BLOCK_SIZE(message.block1) == 7) ||
        (message.hasBlock2 && NABTO_COAP_BLOCK_SIZE(message.block2) == 7)) {
        if (message.type == NABTO_COAP_TYPE_CON || message.type == NABTO_COAP_TYPE_NON) {
            client->needSendRst = true;
            client->messageIdRst = message.messageId;
            client->connectionRst = connection;
        }
        return NABTO_COAP_CLIENT_STATUS_DECODE_ERROR;
    }

    // ack with empty is just acking a message but does not contain a response payload.
    if (message.type == NABTO_COAP_TYPE_ACK && message.code == NABTO_COAP_CODE_EMPTY) {
        nabto_coap_client_handle_ack(client, &message, connection, now);
        return NABTO_COAP_CLIENT_STATUS_OK;
    }

    if (message.type == NABTO_COAP_TYPE_RST) {
        nabto_coap_client_handle_rst(client, &message, connection);
        return NABTO_COAP_CLIENT_STATUS_OK;
    }

    // find request based on token.
    struct nabto_coap_client_request* request = nabto_coap_client_find_request(client, &message, connection);

    if (request) {
        return nabto_coap_client_handle_request_response(client, request, &message, connection);
    } else {
        if (message.type == NABTO_COAP_TYPE_NON || message.type == NABTO_COAP_TYPE_CON) {
            client->needSendRst = true;
            client->messageIdRst = message.messageId;
            client->connectionRst = connection;
            return NABTO_COAP_CLIENT_STATUS_OK;
        }
    }
    return NABTO_COAP_CLIENT_STATUS_OK;
}


struct nabto_coap_client_request* nabto_coap_client_find_request(struct nabto_coap_client* client, struct nabto_coap_incoming_message* message, void* connection)
{
    struct nabto_coap_client_request* request = client->requestsSentinel->next;
    while(request != client->requestsSentinel) {
        if (request->connection == connection &&
            nabto_coap_token_equal(&request->token, &message->token))
        {
            return request;
        }
        request = request->next;
    }
    return NULL;
}


void nabto_coap_client_next_token(struct nabto_coap_client* client, nabto_coap_token* tokenOut)
{
    client->tokenCounter++;
    uint64_t token = client->tokenCounter;
    tokenOut->tokenLength = 8;
    memcpy(tokenOut->token, &token, 8);
}

bool nabto_coap_client_request_need_send(struct nabto_coap_client_request* request, uint32_t now)
{
    (void)now;
    if (request->state == NABTO_COAP_CLIENT_REQUEST_STATE_SEND_REQUEST) {
        return true;
    }

    return false;
}

/**
 * The request create_next_packet picks after an RST and an ACK, or NULL.
 */
static struct nabto_coap_client_request* nabto_coap_client_request_to_send(struct nabto_coap_client* client, uint32_t stamp)
{
    struct nabto_coap_client_request* iterator = client->requestsSentinel->next;
    while(iterator != client->requestsSentinel) {
        if (nabto_coap_client_request_need_send(iterator, stamp)) {
            return iterator;
        }
        iterator = iterator->next;
    }
    return NULL;
}

/**
 * Write the next packet to the buffer. A packet which does not fit is
 * kept with keepIfTooSmall. Without, an RST or ACK is lost and a request
 * fails, which is what nabto_coap_client_create_packet has always done.
 */
static uint8_t* nabto_coap_client_create_next_packet(struct nabto_coap_client* client, uint32_t stamp, uint8_t* buffer, uint8_t* end, void** connection, bool keepIfTooSmall)
{
    uint8_t* ptr = (uint8_t*)buffer;

    if (client->needSendRst) {
        struct nabto_coap_message_header header;
        memset(&header, 0, sizeof(struct nabto_coap_message_header));
        header.type = NABTO_COAP_TYPE_RST;
        header.code = NABTO_COAP_CODE_EMPTY;
        header.messageId = client->messageIdRst;
        ptr = nabto_coap_encode_header(&header, ptr, end);
        if (ptr == NULL && keepIfTooSmall) {
            return NULL;
        }

        client->needSendRst = false;
        *connection = client->connectionRst;
        return ptr;
    } else if (client->needSendAck) {
        struct nabto_coap_message_header header;
        memset(&header, 0, sizeof(struct nabto_coap_message_header));
        header.type = NABTO_COAP_TYPE_ACK;
        header.code = NABTO_COAP_CODE_EMPTY;
        header.messageId = client->messageIdAck;
        ptr = nabto_coap_encode_header(&header, ptr, end);
        if (ptr == NULL && keepIfTooSmall) {
            return NULL;
        }

        client->needSendAck = false;
        *connection = client->connectionAck;
        return ptr;
    }

    struct nabto_coap_client_request* request = nabto_coap_client_request_to_send(client, stamp);
    if (request != NULL) {
        return nabto_coap_client_request_create_packet(request, stamp, buffer, end, connection, keepIfTooSmall);
    }
    return NULL;
}

uint8_t* nabto_coap_client_create_packet(struct nabto_coap_client* client, uint32_t stamp, uint8_t* buffer, uint8_t* end, void** connection)
{
    return nabto_coap_client_create_next_packet(client, stamp, buffer, end, connection, false);
}

nabto_coap_error nabto_coap_client_create_packet2(struct nabto_coap_client* client, uint32_t stamp, uint8_t* buffer, uint8_t* end, void** connection, uint8_t** packetEnd)
{
    *packetEnd = NULL;
    if (!client->needSendRst && !client->needSendAck &&
        nabto_coap_client_request_to_send(client, stamp) == NULL)
    {
        return NABTO_COAP_ERROR_NO_PACKET;
    }
    void* conn = NULL;
    uint8_t* ptr = nabto_coap_client_create_next_packet(client, stamp, buffer, end, &conn, true);
    if (ptr == NULL) {
        return NABTO_COAP_ERROR_BUFFER_TOO_SMALL;
    }
    *connection = conn;
    *packetEnd = ptr;
    return NABTO_COAP_ERROR_OK;
}

void nabto_coap_client_discard_packet(struct nabto_coap_client* client, uint32_t stamp)
{
    // The same packet as nabto_coap_client_create_packet2 picks.
    if (client->needSendRst) {
        client->needSendRst = false;
        return;
    }
    if (client->needSendAck) {
        client->needSendAck = false;
        return;
    }
    struct nabto_coap_client_request* request = nabto_coap_client_request_to_send(client, stamp);
    if (request != NULL) {
        nabto_coap_client_request_sent(request, stamp);
    }
}

uint8_t* nabto_coap_client_request_create_packet(struct nabto_coap_client_request* request, uint32_t now, uint8_t* buffer, uint8_t* end, void** connection, bool keepIfTooSmall)
{
    struct nabto_coap_message_header header;
    memset(&header, 0, sizeof(struct nabto_coap_message_header));
    header.type = request->type;
    header.code = request->method;
    header.messageId = request->messageId;
    header.token = request->token;
    *connection = request->connection;

    uint8_t* ptr = buffer;

    ptr = nabto_coap_encode_header(&header, ptr, end);

    uint16_t currentOption = 0;

    if (request->isObserve) {
        uint32_t observeValue = request->observeDeregister ? 1 : 0;
        ptr = nabto_coap_encode_varint_option(NABTO_COAP_OPTION_OBSERVE - currentOption, observeValue, ptr, end);
        currentOption = NABTO_COAP_OPTION_OBSERVE;
    }

    for (size_t i = 0; i < request->pathSegmentsLength; i++) {
        uint16_t optionDelta = NABTO_COAP_OPTION_URI_PATH - currentOption;
        const char* pathSegmentBegin = request->pathSegments[i];
        size_t pathSegmentLength = strlen(pathSegmentBegin);
        ptr = nabto_coap_encode_option(optionDelta, (const uint8_t*)pathSegmentBegin, pathSegmentLength, ptr, end);

        currentOption = NABTO_COAP_OPTION_URI_PATH;
    }

    if (request->hasContentFormat) {
        uint16_t optionDelta = NABTO_COAP_OPTION_CONTENT_FORMAT - currentOption;
        ptr = nabto_coap_encode_varint_option(optionDelta, request->contentFormat, ptr, end);
        currentOption = NABTO_COAP_OPTION_CONTENT_FORMAT;
    }

    if (request->hasBlock2) {
        uint16_t optionDelta = NABTO_COAP_OPTION_BLOCK2 - currentOption;
        ptr = nabto_coap_encode_varint_option(optionDelta, request->block2, ptr, end);
        currentOption = NABTO_COAP_OPTION_BLOCK2;
    }

    // RFC 7959 section 3.3, the combined Block1/Block2 example: "(no
    // payload for requests with Block2 with NUM != 0)". Once we are
    // fetching further blocks of the response, the body has been handed
    // over and repeating it would deliver it more than once to a server
    // that reads it.
    bool fetchingFurtherBlock2 = request->hasBlock2 && NABTO_COAP_BLOCK_NUM(request->block2) > 0;

    size_t blockSize = nabto_coap_block_size_from_szx(request->block1Size);
    size_t payloadOffset = request->block1Offset;
    if (!fetchingFurtherBlock2 && payloadOffset < request->payloadLength) {
        size_t payloadRestLength = request->payloadLength - payloadOffset;

        if (request->payloadLength > blockSize) {
            // add block1 option
            uint32_t blockMore = 1;
            if (payloadRestLength <= blockSize) {
                blockMore = 0;
            }

            uint32_t blockNum = (uint32_t)(payloadOffset / blockSize);
            uint32_t blockOption = (blockNum << 4) + (blockMore << 3) + request->block1Size;

            uint16_t optionDelta = NABTO_COAP_OPTION_BLOCK1 - currentOption;
            ptr = nabto_coap_encode_varint_option(optionDelta, blockOption, ptr, end);
            currentOption = NABTO_COAP_OPTION_BLOCK1;
        }

        uint8_t* payloadRestStart = request->payload + payloadOffset;
        if (payloadRestLength > blockSize) {
            payloadRestLength = blockSize;
        }
        ptr = nabto_coap_encode_payload(payloadRestStart, payloadRestLength, ptr, end);
    }

    if (ptr == NULL) {
        // The integrator's buffer could not hold the packet, so nothing
        // went out. Advancing the state here would lose the block
        // silently and, for a NON, the whole request: there is no
        // retransmission to recover it. Keep it for create_packet2,
        // whose caller is told the buffer is too small. Fail it for
        // create_packet, so the caller hears about a buffer too small
        // for its own requests.
        if (!keepIfTooSmall) {
            request->status = NABTO_COAP_CLIENT_STATUS_DECODE_ERROR;
            request->state = NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK;
        }
        return NULL;
    }

    nabto_coap_client_request_sent(request, now);

    return ptr;
}

/**
 * The current packet of the request has been sent, or dropped as if it
 * was lost on the way.
 */
void nabto_coap_client_request_sent(struct nabto_coap_client_request* request, uint32_t now)
{
    struct nabto_coap_client* client = request->client;

    if (request->type == NABTO_COAP_TYPE_NON) {
        // RFC 7252 section 4.3: a NON message is not acknowledged, so
        // there is nothing to retransmit on; wait for the response
        // like an acked CON does.
        request->state = NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_RESPONSE;
        request->timeoutStamp = now + request->configuredTimeoutMilliseconds;
    } else {
        request->state = NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_ACK;
        request->timeoutStamp = now + nabto_coap_client_ack_timeout(client, request->retransmissions);
    }
}

// RFC 7252 section 4.2: the ack timeout doubles for each
// retransmission, within NABTO_COAP_CLIENT_MAX_TIMEOUT whatever
// ackTimeoutMilliseconds and maxRetransmits the integrator picked.
static uint32_t nabto_coap_client_ack_timeout(struct nabto_coap_client* client, uint8_t retransmissions)
{
    uint32_t timeout = client->settings.ackTimeoutMilliseconds;
    if (timeout > NABTO_COAP_CLIENT_MAX_TIMEOUT) {
        timeout = NABTO_COAP_CLIENT_MAX_TIMEOUT;
    }
    for (uint8_t i = 0; i < retransmissions && timeout < NABTO_COAP_CLIENT_MAX_TIMEOUT; i++) {
        timeout *= 2;
    }
    return timeout;
}

uint8_t* nabto_coap_client_create_ack_packet(struct nabto_coap_client_request* request, uint8_t* buffer, uint8_t* end)
{
    struct nabto_coap_message_header header;
    memset(&header, 0, sizeof(struct nabto_coap_message_header));
    uint8_t* ptr = buffer;

    header.type = NABTO_COAP_TYPE_ACK;
    header.code = NABTO_COAP_CODE_EMPTY;
    header.messageId = request->messageId;

    ptr = nabto_coap_encode_header(&header, ptr, end);

    return ptr;
}

bool nabto_coap_client_request_need_wait(struct nabto_coap_client_request* request)
{
    if (request->state == NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_ACK) {
        return true;
    }
    if (request->state == NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_RESPONSE) {
        // While observing (waiting for the next notification), there is no
        // idle timeout. Once a deregister has been initiated we revert to
        // the configured timeout for the deregister exchange.
        if (request->isObserve && !request->observeDeregister) {
            return false;
        }
        if (request->configuredTimeoutMilliseconds != 0) {
            return true;
        }
    }
    return false;
}

uint32_t nabto_coap_client_get_next_timeout(struct nabto_coap_client* client, uint32_t now)
{
    struct nabto_coap_client_request* request = client->requestsSentinel->next;
    uint32_t timeout = now + 42424242; // 42 million milliseconds is longer than any real timeout
    while(request != client->requestsSentinel)  {
        if (nabto_coap_client_request_need_wait(request)) {
            if (nabto_coap_is_stamp_less(request->timeoutStamp, timeout)) {
                timeout = request->timeoutStamp;
            }
        }
        request = request->next;
    }
    return timeout;
}

void nabto_coap_client_handle_timeout(struct nabto_coap_client* client, uint32_t now)
{
    struct nabto_coap_client_request* request = client->requestsSentinel->next;
    while(request != client->requestsSentinel)  {
        if (nabto_coap_client_request_need_wait(request)) {
            if (request->state == NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_ACK) {
                if (nabto_coap_is_stamp_less_equal(request->timeoutStamp, now)) {
                    // RFC 7252 section 4.2: retransmit up to
                    // MAX_RETRANSMIT times, then give up.
                    if (request->retransmissions >= client->settings.maxRetransmits) {
                        request->status = NABTO_COAP_CLIENT_STATUS_TIMEOUT;
                        request->state = NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK;
                    } else {
                        request->retransmissions += 1;
                        request->state = NABTO_COAP_CLIENT_REQUEST_STATE_SEND_REQUEST;
                    }
                }
            } else if (request->state == NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_RESPONSE) {
                if (nabto_coap_is_stamp_less_equal(request->timeoutStamp, now)) {
                    // Nothing is sent: a RST can only answer a
                    // received message (RFC 7252 section 4.2), and a
                    // late response is reset when it arrives with no
                    // request to match it.
                    request->status = NABTO_COAP_CLIENT_STATUS_TIMEOUT;
                    request->state = NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK;
                }
                /**
                 * we have received an ack on our con request, we are
                 * waiting for the server to create a response. There
                 * is no defined limit of how much time this exchange
                 * can take at most.
                 *
                 * The timeout should be set by the client which
                 * invoked the request.
                 */

            }
        }
        request = request->next;
    }
}

void nabto_coap_client_stop(struct nabto_coap_client* client)
{
    struct nabto_coap_client_request* request = client->requestsSentinel->next;
    while(request != client->requestsSentinel)  {
        if (request->state < NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK) {
            request->status = NABTO_COAP_CLIENT_STATUS_STOPPED;
            request->state = NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK;
        }
        request = request->next;
    }
}

/***********************************
 * Implementation of coap requests *
 ***********************************/

struct nabto_coap_client_request* nabto_coap_client_request_new(struct nabto_coap_client* client, nabto_coap_method method, size_t pathSegmentsLength, const char** pathSegments, nabto_coap_client_request_end_handler endHandler, void* endHandlerUserData, void* connection)
{
    struct nabto_coap_client_request* request = client->allocator.calloc(1, sizeof(struct nabto_coap_client_request));
    if (request == NULL) {
        return NULL;
    }
    request->state = NABTO_COAP_CLIENT_REQUEST_STATE_IDLE;
    request->type = NABTO_COAP_TYPE_CON;
    request->method = (nabto_coap_code)method;
    request->pathSegmentsLength = pathSegmentsLength;
    request->pathSegments = pathSegments;

    request->configuredTimeoutMilliseconds = 2*60*1000; // 2 min

    nabto_coap_client_next_token(client, &request->token);
    request->client = client;
    request->messageId = nabto_coap_client_next_message_id(client);

    nabto_coap_client_insert_request_into_list(client->requestsSentinel, request);

    request->endHandler = endHandler;
    request->endHandlerUserData = endHandlerUserData;

    request->block1Size = 5; // 512 byte blocks as default. 16 * 2^5.
    request->block1Offset = 0;
    request->block1Restarted = false;
    request->connection = connection;

    return request;
}

void nabto_coap_client_request_send(struct nabto_coap_client_request* request)
{
    struct nabto_coap_client* client = request->client;
    request->state = NABTO_COAP_CLIENT_REQUEST_STATE_SEND_REQUEST;
    client->notifyEvent(client->userData);
}

/**
 * Cancel a sent request.
 */
void nabto_coap_client_request_cancel(struct nabto_coap_client_request* request)
{
    struct nabto_coap_client* client = request->client;
    if (request->state == NABTO_COAP_CLIENT_REQUEST_STATE_SEND_REQUEST)
    {
        request->state = NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK;
        request->status = NABTO_COAP_CLIENT_STATUS_STOPPED;
        client->notifyEvent(client->userData);
    } else if (request->state == NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_ACK ||
               request->state == NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_RESPONSE)
    {
        // Nothing is sent: a RST can only answer a received message
        // (RFC 7252 section 4.2), and a late response is reset when it
        // arrives with no request to match it.
        request->state = NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK;
        request->status = NABTO_COAP_CLIENT_STATUS_STOPPED;
        client->notifyEvent(client->userData);
    }
}


static void nabto_coap_client_response_free(struct nabto_coap_client_response* response) {
    struct nabto_coap_client* client = response->request->client;
    if (response->payload != NULL) {
        client->allocator.free(response->payload);
    }
    client->allocator.free(response);
}

// Release the response of a request, including the payload
// reassembled so far.
static void nabto_coap_client_request_drop_response(struct nabto_coap_client_request* request)
{
    if (request->response != NULL) {
        nabto_coap_client_response_free(request->response);
        request->response = NULL;
    }
}

/**
 * free a request
 */
void nabto_coap_client_request_free(struct nabto_coap_client_request* request)
{
    struct nabto_coap_client* client = request->client;
    if (request->response != NULL) {
        nabto_coap_client_response_free(request->response);
    }

    nabto_coap_client_remove_request_from_list(request);

    if (request->payloadLength) {
        client->allocator.free(request->payload);
    }

    client->allocator.free(request);
}

/**
 * set the content format of the request body
 */
void nabto_coap_client_request_set_content_format(struct nabto_coap_client_request* request, uint16_t format)
{
    request->hasContentFormat = true;
    request->contentFormat = format;
}

nabto_coap_error nabto_coap_client_request_set_payload(struct nabto_coap_client_request* request, void* payload, size_t payloadLength)
{
    struct nabto_coap_client* client = request->client;
    if (request->payloadLength > 0) {
        return NABTO_COAP_ERROR_INVALID_PARAMETER;
    }
    if (payloadLength == 0) {
        return NABTO_COAP_ERROR_OK;
    }
    request->payload = client->allocator.calloc(1, payloadLength);
    if (request->payload == NULL) {
        return NABTO_COAP_ERROR_OUT_OF_MEMORY;
    }
    memcpy(request->payload, payload, payloadLength);
    request->payloadLength = payloadLength;
    return NABTO_COAP_ERROR_OK;
}

void nabto_coap_client_request_set_timeout(struct nabto_coap_client_request* request, uint32_t timeout)
{
    if (timeout > NABTO_COAP_CLIENT_MAX_TIMEOUT) {
        timeout = NABTO_COAP_CLIENT_MAX_TIMEOUT;
    }
    request->configuredTimeoutMilliseconds = timeout;
}

void nabto_coap_client_remove_connection(struct nabto_coap_client* client, void *connection)
{
    // Stop all outstanding requests for that connection. We assume
    // there is no time for the module to send RST's

    struct nabto_coap_client_request* request = client->requestsSentinel->next;
    while(request != client->requestsSentinel) {
        if (request->connection == connection) {
            if (request->state < NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK) {
                request->status = NABTO_COAP_CLIENT_STATUS_STOPPED;
                request->state = NABTO_COAP_CLIENT_REQUEST_STATE_DONE_CALLBACK;
            }
        }
        request = request->next;
    }

    // A queued ACK or RST for the connection would otherwise be handed to
    // the integrator by nabto_coap_client_create_packet, along with the
    // connection it has just removed.
    if (client->needSendRst && client->connectionRst == connection) {
        client->needSendRst = false;
        client->connectionRst = NULL;
    }
    if (client->needSendAck && client->connectionAck == connection) {
        client->needSendAck = false;
        client->connectionAck = NULL;
    }
    client->notifyEvent(client->userData);
}


/**
 * set the expeched content format of the response body.
 * this can be called several times.
 */
//void nabto_coap_client_request_accept(struct nabto_coap_client_request* request, uint16_t format);


void nabto_coap_client_request_observe(struct nabto_coap_client_request* request)
{
    request->isObserve = true;
}

void nabto_coap_client_request_observe_deregister(struct nabto_coap_client_request* request)
{
    struct nabto_coap_client* client = request->client;
    request->observeDeregister = true;
    if (request->state == NABTO_COAP_CLIENT_REQUEST_STATE_WAIT_RESPONSE) {
        request->messageId = nabto_coap_client_next_message_id(client);
        request->retransmissions = 0;
        request->state = NABTO_COAP_CLIENT_REQUEST_STATE_SEND_REQUEST;
        client->notifyEvent(client->userData);
    }
}

bool nabto_coap_client_response_get_observe(struct nabto_coap_client_response* response, uint32_t* observe)
{
    if (response && response->hasObserve) {
        *observe = response->observe;
        return true;
    }
    return false;
}

enum nabto_coap_client_status nabto_coap_client_request_get_status(struct nabto_coap_client_request* request)
{
    if (request->state == NABTO_COAP_CLIENT_REQUEST_STATE_DONE) {
        return request->status;
    } else if (request->status == NABTO_COAP_CLIENT_STATUS_OBSERVE_NOTIFICATION) {
        return request->status;
    } else {
        return NABTO_COAP_CLIENT_STATUS_IN_PROGRESS;
    }
}

struct nabto_coap_client_response* nabto_coap_client_request_get_response(struct nabto_coap_client_request* request)
{
    return request->response;
}

void nabto_coap_client_request_set_nonconfirmable(struct nabto_coap_client_request* request)
{
    request->type = NABTO_COAP_TYPE_NON;
}

uint16_t nabto_coap_client_response_get_code(struct nabto_coap_client_response* response)
{
    if (!response) {
        return 0;
    }
    uint8_t compactCode = response->code;
    return ((compactCode >> 5)) * 100 + (compactCode & 0x1f);
}

bool nabto_coap_client_response_get_content_format(struct nabto_coap_client_response* response, uint16_t* contentFormat)
{
    if (!response) {
        return false;
    }
    if (response->hasContentFormat) {
        *contentFormat = response->contentFormat;
        return true;
    }
    return false;
}

bool nabto_coap_client_response_get_payload(struct nabto_coap_client_response* response, const uint8_t** payload, size_t* payloadLength)
{
    if (!response) {
        return false;
    }

    if (response->payloadLength > 0) {
        *payload = response->payload;
        *payloadLength = response->payloadLength;
        return true;
    }
    return false;
}

static uint16_t nabto_coap_client_next_message_id(struct nabto_coap_client* client)
{
    client->messageIdCounter++;
    return client->messageIdCounter;
}
