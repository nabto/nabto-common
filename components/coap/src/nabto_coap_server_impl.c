#include <nabto_coap/nabto_coap_server.h>
#include "nabto_coap_server_impl.h"

#include <stdlib.h>
#include <nn/string.h>
#include <nn/string_map.h>

const char* unhandledRequest = "Request unhandled";
static const char* badBlockOption = "Bad block option";

// Drop the current response payload, freeing it unless it is static.
static void nabto_coap_server_response_release_payload(struct nabto_coap_server_request* request)
{
    struct nabto_coap_server_response* response = &request->response;
    if (!response->staticPayload && response->payload) {
        request->requests->server->allocator.free(response->payload);
    }
    response->payload = NULL;
    response->payloadLength = 0;
    response->staticPayload = false;
}

nabto_coap_error nabto_coap_server_init(struct nabto_coap_server* server, struct nn_log* logger, struct nn_allocator* allocator)
{
    memset(server, 0, sizeof(struct nabto_coap_server));
    server->logger = logger;
    server->allocator = *allocator;
    server->ackTimeout = NABTO_COAP_ACK_TIMEOUT;

    server->root = nabto_coap_router_node_new(server);
    if (server->root == NULL) {
        return NABTO_COAP_ERROR_OUT_OF_MEMORY;
    }
    return NABTO_COAP_ERROR_OK;
}

void nabto_coap_server_destroy(struct nabto_coap_server* server)
{
    nabto_coap_router_node_free(server, server->root);
}

nabto_coap_error nabto_coap_server_requests_init(struct nabto_coap_server_requests* requests, struct nabto_coap_server* server, nabto_coap_get_stamp getStamp, nabto_coap_notify_event notifyEvent, void* userData)
{
    memset(requests, 0, sizeof(struct nabto_coap_server_requests));
    requests->server = server;
    requests->getStamp = getStamp;
    requests->notifyEvent = notifyEvent;
    requests->userData = userData;
    requests->maxRequests = SIZE_MAX;
    requests->maxRequestPayload = SIZE_MAX;
    requests->maxObservers = SIZE_MAX;

    // init requests list
    requests->requestsSentinel = server->allocator.calloc(1, sizeof(struct nabto_coap_server_request));
    if (requests->requestsSentinel == NULL) {
        return NABTO_COAP_ERROR_OUT_OF_MEMORY;
    }
    requests->requestsSentinel->next = requests->requestsSentinel;
    requests->requestsSentinel->prev = requests->requestsSentinel;

    // init observers list
    requests->observersSentinel = server->allocator.calloc(1, sizeof(struct nabto_coap_server_observer));
    if (requests->observersSentinel == NULL) {
        server->allocator.free(requests->requestsSentinel);
        requests->requestsSentinel = NULL;
        return NABTO_COAP_ERROR_OUT_OF_MEMORY;
    }
    requests->observersSentinel->next = requests->observersSentinel;
    requests->observersSentinel->prev = requests->observersSentinel;

    return NABTO_COAP_ERROR_OK;
}

/**
 * This function should be called after the user of the library has freed all
 * their coap server requests which they have references to.
 */
void nabto_coap_server_requests_destroy(struct nabto_coap_server_requests* requests)
{
    struct nabto_coap_server* server = requests->server;

    // Free all observers
    if (requests->observersSentinel) {
        struct nabto_coap_server_observer* obsIt = requests->observersSentinel->next;
        while (obsIt != requests->observersSentinel) {
            struct nabto_coap_server_observer* current = obsIt;
            obsIt = obsIt->next;
            nabto_coap_server_observer_free(current);
        }
        server->allocator.free(requests->observersSentinel);
        requests->observersSentinel = NULL;
    }

    struct nabto_coap_server_request* iterator = requests->requestsSentinel->next;
    while(iterator != requests->requestsSentinel) {
        struct nabto_coap_server_request* current = iterator;
        iterator = iterator->next;
        if (current->state == NABTO_COAP_SERVER_REQUEST_STATE_REQUEST) {
            current->isFreed = true;
        } else if (current->isFreed == false) {
            // A request is still owned by the user application. When the
            // application calls free on the request, bad things happens.
        }
        current->state = NABTO_COAP_SERVER_REQUEST_STATE_DONE;
        nabto_coap_server_free_request(current);
    }
    server->allocator.free(requests->requestsSentinel);

    requests->requestsSentinel = NULL;
}

void nabto_coap_server_limit_requests(struct nabto_coap_server_requests* requests, size_t limit)
{
    requests->maxRequests = limit;
}

void nabto_coap_server_limit_request_size(struct nabto_coap_server_requests* requests, size_t limit)
{
    requests->maxRequestPayload = limit;
}

void nabto_coap_server_limit_observers(struct nabto_coap_server_requests* requests, size_t limit)
{
    requests->maxObservers = limit;
}


void nabto_coap_server_request_free(struct nabto_coap_server_request* request)
{
    if (request->state == NABTO_COAP_SERVER_REQUEST_STATE_REQUEST ||
        request->state == NABTO_COAP_SERVER_REQUEST_STATE_USER)
    {
        // The user may have set a payload without ever calling response_ready.
        nabto_coap_server_response_release_payload(request);
        request->response.staticPayload = true;
        // The synthetic error is not an answer to whatever block the
        // client asked for, so the request's Block2 does not apply to it.
        request->hasBlock2Request = false;
        nabto_coap_server_response_set_code(request, NABTO_COAP_CODE_INTERNAL_SERVER_ERROR);
        request->response.payload = (void*)unhandledRequest;
        request->response.payloadLength = strlen(unhandledRequest);
        nabto_coap_server_response_ready(request);
    }
    request->isFreed = true;
    nabto_coap_server_free_request(request);
}

// insert request after e1 such that the chain e1->e2->e3 emerge
void nabto_coap_server_insert_request_into_list(struct nabto_coap_server_request* e1, struct nabto_coap_server_request* request)
{
    struct nabto_coap_server_request* e2 = request;
    struct nabto_coap_server_request* e3 = e1->next;
    e1->next = e2;
    e2->next = e3;
    e3->prev = e2;
    e2->prev = e1;
}

// remove request such that e1->request->e2 becomes e1->e2
void nabto_coap_server_remove_request_from_list(struct nabto_coap_server_request* request)
{
    struct nabto_coap_server_request* e1 = request->prev;
    struct nabto_coap_server_request* e2 = request->next;
    e1->next = e2;
    e2->prev = e1;
    request->prev = request;
    request->next = request;
}

void nabto_coap_server_handle_timeout(struct nabto_coap_server_requests* requests)
{
    uint32_t now = requests->getStamp(requests->userData);
    struct nabto_coap_server_request* request = requests->requestsSentinel->next;
    while(request != requests->requestsSentinel) {
        struct nabto_coap_server_request* current = request;
        request = request->next;
        // A request still with the user has no deadline; its timeouts
        // are 0 and would otherwise always look expired.
        if (current->state == NABTO_COAP_SERVER_REQUEST_STATE_REQUEST &&
            nabto_coap_is_stamp_less_equal(current->timeout, now))
        {
            // A Block1 transfer the client stopped feeding. RFC 7959
            // section 2.5 lets the server discard the partial state; a
            // late chunk gets 4.08 Request Entity Incomplete from the
            // offset check. The user never saw the request, so we free
            // it for them.
            current->isFreed = true;
            current->state = NABTO_COAP_SERVER_REQUEST_STATE_DONE;
            nabto_coap_server_free_request(current);
            continue;
        }
        if (current->state == NABTO_COAP_SERVER_REQUEST_STATE_RESPONSE &&
            nabto_coap_is_stamp_less_equal(current->response.timeout, now))
        {
            // Two deadlines share response.timeout and waitingForAck tells
            // them apart, the same way the observer loop below does it.
            if (current->response.waitingForAck) {
                // A block is in flight and its ack has not arrived.
                if (current->response.retransmissions > NABTO_COAP_MAX_RETRANSMITS) {
                    current->state = NABTO_COAP_SERVER_REQUEST_STATE_DONE;
                    nabto_coap_server_free_request(current);
                    continue;
                }
                // Stays in flight while it is queued again: the copy
                // already sent can still be acknowledged.
                current->response.sendNow = true;
            } else if (!current->response.sendNow) {
                // The block was acknowledged and the client never asked
                // for the next one. Nothing to retransmit, so the
                // transfer deadline armed in handle_ack has run out.
                current->state = NABTO_COAP_SERVER_REQUEST_STATE_DONE;
                nabto_coap_server_free_request(current);
                continue;
            }
        }
    }

    // Handle observer notification timeouts
    struct nabto_coap_server_observer* obs = requests->observersSentinel->next;
    while (obs != requests->observersSentinel) {
        struct nabto_coap_server_observer* current = obs;
        obs = obs->next;
        if (current->waitingForAck) {
            if (nabto_coap_is_stamp_less_equal(current->timeout, now)) {
                if (current->retransmissions > NABTO_COAP_MAX_RETRANSMITS) {
                    // Client is unreachable, remove observer
                    nabto_coap_server_observer_free(current);
                    continue;
                }
                current->waitingForAck = false;
                current->sendNow = true;
            }
        }
    }
}

enum nabto_coap_server_next_event nabto_coap_server_next_event(struct nabto_coap_server_requests* requests)
{
    if (requests->errorConnection != NULL ||
        requests->ackConnection != NULL ||
        requests->rstConnection != NULL) {
        return NABTO_COAP_SERVER_NEXT_EVENT_SEND;
    }

    struct nabto_coap_server_request* request = requests->requestsSentinel->next;
    while(request != requests->requestsSentinel) {
        if ((request->state == NABTO_COAP_SERVER_REQUEST_STATE_REQUEST ||
             request->state == NABTO_COAP_SERVER_REQUEST_STATE_USER) &&
            request->hasBlock1Ack)
        {
            return NABTO_COAP_SERVER_NEXT_EVENT_SEND;
        } else if (request->state == NABTO_COAP_SERVER_REQUEST_STATE_RESPONSE &&
                   request->response.sendNow)
        {
            return NABTO_COAP_SERVER_NEXT_EVENT_SEND;
        }
        request = request->next;
    }

    // Check observers for sendNow
    struct nabto_coap_server_observer* obs = requests->observersSentinel->next;
    while (obs != requests->observersSentinel) {
        if (obs->sendNow) {
            return NABTO_COAP_SERVER_NEXT_EVENT_SEND;
        }
        obs = obs->next;
    }

    request = requests->requestsSentinel->next;
    while(request != requests->requestsSentinel) {
        if (request->state == NABTO_COAP_SERVER_REQUEST_STATE_REQUEST ||
            request->state == NABTO_COAP_SERVER_REQUEST_STATE_RESPONSE)
        {
            // a request being received and a response both have a timeout.
            return NABTO_COAP_SERVER_NEXT_EVENT_WAIT;
        }
        request = request->next;
    }

    // Check observers for pending timeouts
    obs = requests->observersSentinel->next;
    while (obs != requests->observersSentinel) {
        if (obs->waitingForAck) {
            return NABTO_COAP_SERVER_NEXT_EVENT_WAIT;
        }
        obs = obs->next;
    }

    return NABTO_COAP_SERVER_NEXT_EVENT_NOTHING;
}

bool nabto_coap_server_get_next_timeout(struct nabto_coap_server_requests* requests, uint32_t* nextTimeout)
{
    bool first = true;
    struct nabto_coap_server_request* request = requests->requestsSentinel->next;
    while(request != requests->requestsSentinel) {
        if (request->state == NABTO_COAP_SERVER_REQUEST_STATE_REQUEST ||
            request->state == NABTO_COAP_SERVER_REQUEST_STATE_RESPONSE)
        {
            uint32_t timeout = (request->state == NABTO_COAP_SERVER_REQUEST_STATE_REQUEST) ? request->timeout : request->response.timeout;
            if (first) {
                first = false;
                *nextTimeout = timeout;
            } else {
                *nextTimeout = nabto_coap_stamp_min(*nextTimeout, timeout);
            }
        }
        request = request->next;
    }

    // Also check observer timeouts
    struct nabto_coap_server_observer* obs = requests->observersSentinel->next;
    while (obs != requests->observersSentinel) {
        if (obs->waitingForAck) {
            if (first) {
                first = false;
                *nextTimeout = obs->timeout;
            } else {
                *nextTimeout = nabto_coap_stamp_min(*nextTimeout, obs->timeout);
            }
        }
        obs = obs->next;
    }

    return !first;
}


void* nabto_coap_server_get_connection_send(struct nabto_coap_server_requests* requests)
{
    if (requests->errorConnection) {
        return requests->errorConnection;
    }

    if (requests->ackConnection) {
        return requests->ackConnection;
    }

    if (requests->rstConnection) {
        return requests->rstConnection;
    }

    struct nabto_coap_server_request* request = requests->requestsSentinel->next;
    while(request != requests->requestsSentinel) {
        if ((request->state == NABTO_COAP_SERVER_REQUEST_STATE_REQUEST ||
             request->state == NABTO_COAP_SERVER_REQUEST_STATE_USER) &&
            request->hasBlock1Ack)
        {
            return request->connection;
        } else if (request->state == NABTO_COAP_SERVER_REQUEST_STATE_RESPONSE &&
                   request->response.sendNow)
        {
            return request->connection;
        }
        request = request->next;
    }

    // Check observers
    struct nabto_coap_server_observer* obs = requests->observersSentinel->next;
    while (obs != requests->observersSentinel) {
        if (obs->sendNow) {
            return obs->connection;
        }
        obs = obs->next;
    }

    return NULL;
}

uint8_t* nabto_coap_server_send_ack(struct nabto_coap_server_requests* requests, uint8_t* buffer, uint8_t* end)
{
    uint8_t* ptr = buffer;

    struct nabto_coap_message_header header;
    memset(&header, 0, sizeof(struct nabto_coap_message_header));
    header.type = NABTO_COAP_TYPE_ACK;
    header.code = NABTO_COAP_CODE_EMPTY;
    header.messageId = requests->ackMessageId;

    ptr = nabto_coap_encode_header(&header, ptr, end);
    if (ptr == NULL) {
        // Buffer too small. Keep the slot, the caller can retry on a
        // larger buffer or drop it with nabto_coap_server_discard_send.
        return NULL;
    }

    requests->ackConnection = NULL;

    return ptr;
}

uint8_t* nabto_coap_server_send_rst(struct nabto_coap_server_requests* requests, uint8_t* buffer, uint8_t* end)
{
    uint8_t* ptr = buffer;

    struct nabto_coap_message_header header;
    memset(&header, 0, sizeof(struct nabto_coap_message_header));
    header.type = NABTO_COAP_TYPE_RST;
    header.code = NABTO_COAP_CODE_EMPTY;
    header.messageId = requests->rstMessageId;

    ptr = nabto_coap_encode_header(&header, ptr, end);
    if (ptr == NULL) {
        // Buffer too small. Keep the slot, the caller can retry on a
        // larger buffer or drop it with nabto_coap_server_discard_send.
        return NULL;
    }

    requests->rstConnection = NULL;

    return ptr;
}

uint8_t* nabto_coap_server_send_error(struct nabto_coap_server_requests* requests, uint8_t* buffer, uint8_t* end)
{
    uint8_t* ptr = buffer;

    struct nabto_coap_message_header header;
    memset(&header, 0, sizeof(struct nabto_coap_message_header));
    header.type = requests->errorType;
    header.code = (nabto_coap_code)requests->errorCode;
    header.messageId = requests->errorMessageId;
    header.token = requests->errorToken;

    ptr = nabto_coap_encode_header(&header, ptr, end);

    ptr = nabto_coap_encode_payload(requests->errorPayload, requests->errorPayloadLength, ptr, end);
    if (ptr == NULL) {
        // Buffer too small. Keep the slot, the caller can retry on a
        // larger buffer or drop it with nabto_coap_server_discard_send.
        return NULL;
    }

    requests->errorConnection = NULL;
    requests->errorCode = 0;
    requests->errorMessageId = 0;
    requests->errorPayload = NULL;
    requests->errorPayloadLength = 0;
    return ptr;
}


static uint8_t* nabto_coap_server_send_in_request_state(struct nabto_coap_server_requests* requests, struct nabto_coap_server_request* request, uint8_t* buffer, uint8_t* end, bool keepIfTooSmall)
{
    (void)requests;
    uint8_t* ptr = buffer;
    struct nabto_coap_message_header header;
    memset(&header, 0, sizeof(struct nabto_coap_message_header));
    header.type = request->type;
    header.token = request->token;

    if (request->hasBlock1Ack) {
        header.type = NABTO_COAP_TYPE_ACK;
        header.code = NABTO_COAP_CODE_CONTINUE;
        header.messageId = request->messageId;

        ptr = nabto_coap_encode_header(&header, ptr, end);
        ptr = nabto_coap_encode_varint_option(NABTO_COAP_OPTION_BLOCK1, request->block1Ack, ptr, end);
        if (ptr == NULL && keepIfTooSmall) {
            return NULL;
        }

        request->hasBlock1Ack = false;

        return ptr;
    }
    return NULL;
}

static uint8_t* nabto_coap_server_send_in_response_state(struct nabto_coap_server_requests* requests, struct nabto_coap_server_request* request, uint8_t* buffer, uint8_t* end, bool keepIfTooSmall)
{
    uint8_t* ptr = buffer;
    struct nabto_coap_server_response* response = &request->response;
    struct nabto_coap_message_header header;
    memset(&header, 0, sizeof(struct nabto_coap_message_header));
    header.type = request->type;
    header.token = request->token;
    header.code = response->code;
    header.messageId = response->messageId;

    ptr = nabto_coap_encode_header(&header, ptr, end);

    uint16_t currentOption = 0;

    // Include Observe option in initial response if observe was accepted
    if (request->observer != NULL) {
        ptr = nabto_coap_encode_varint_option(NABTO_COAP_OPTION_OBSERVE - currentOption, request->observer->sequenceNumber, ptr, end);
        currentOption = NABTO_COAP_OPTION_OBSERVE;
    }

    if (response->hasContentFormat) {
        uint16_t optionDelta = NABTO_COAP_OPTION_CONTENT_FORMAT - currentOption;
        ptr = nabto_coap_encode_varint_option(optionDelta, response->contentFormat, ptr, end);
        currentOption = NABTO_COAP_OPTION_CONTENT_FORMAT;
    }

    size_t blockSize = nabto_coap_block_size_from_szx(response->block2Size);
    size_t payloadOffset = (response->block2Current * blockSize);
    // The incoming path rejects blocks past the payload; never read
    // past it here either.
    size_t payloadRestLength = 0;
    const uint8_t* payloadRestStart = NULL;
    if (payloadOffset < response->payloadLength) {
        payloadRestLength = response->payloadLength - payloadOffset;
        payloadRestStart = response->payload + payloadOffset;
    }

    if (response->payloadLength > blockSize) {
        uint32_t blockMore = 1;
        if (payloadRestLength <= blockSize) {
            blockMore = 0;
        }

        uint32_t blockOption = (response->block2Current << 4) + (blockMore << 3) + response->block2Size;
        uint16_t optionDelta = NABTO_COAP_OPTION_BLOCK2 - currentOption;
        ptr = nabto_coap_encode_varint_option(optionDelta, blockOption, ptr, end);
        currentOption = NABTO_COAP_OPTION_BLOCK2;
    }

    // Echo the Block1 option on the first packet of the response if the
    // request used Block1. Gated on hasBlock1 rather than on block1Ack
    // being non zero: the perfectly legal NUM=0/M=0/SZX=0 a client sends
    // with a 16 byte body encodes as the value 0.
    if (request->hasBlock1 && payloadOffset == 0) {
        uint16_t optionDelta = NABTO_COAP_OPTION_BLOCK1 - currentOption;
        ptr = nabto_coap_encode_varint_option(optionDelta, request->block1Ack, ptr, end);
        currentOption = NABTO_COAP_OPTION_BLOCK1;
    }

    if (payloadRestLength > blockSize) {
        payloadRestLength = blockSize;
    }
    ptr = nabto_coap_encode_payload(payloadRestStart, payloadRestLength, ptr, end);
    if (ptr == NULL && keepIfTooSmall) {
        return NULL;
    }

    // The block is on the wire. A NON is never retransmitted, but it has
    // been sent, so RFC 7252 section 4.3 still lets the peer reject it
    // with a RST and that has to match.
    response->waitingForAck = true;

    if (request->type == NABTO_COAP_TYPE_NON) {
        // NONs should not be retransmitted let it expire asap
        response->retransmissions += NABTO_COAP_MAX_RETRANSMITS + 2; // large enough to expire
        response->timeout = nabto_coap_server_stamp_now(requests);
        response->sendNow = false;
    } else {
        response->sendNow = false;
        response->timeout = nabto_coap_server_stamp_now(requests);
        response->timeout += (requests->server->ackTimeout) << response->retransmissions;
        response->retransmissions += 1;
    }

    return ptr;
}


/**
 * The notification of the observer has been sent, or dropped as if it
 * was lost on the way. A CON is retransmitted when its timeout expires.
 */
static void nabto_coap_server_observer_sent(struct nabto_coap_server_requests* requests, struct nabto_coap_server_observer* observer)
{
    if (observer->notificationType == NABTO_COAP_TYPE_CON) {
        observer->sendNow = false;
        observer->waitingForAck = true;
        observer->timeout = nabto_coap_server_stamp_now(requests);
        observer->timeout += (requests->server->ackTimeout) << observer->retransmissions;
        observer->retransmissions += 1;
    } else {
        // NON: no retransmission needed, clear notification state
        observer->sendNow = false;
        struct nabto_coap_server* server = requests->server;
        server->allocator.free(observer->payload);
        observer->payload = NULL;
        observer->payloadLength = 0;
    }
}

static uint8_t* nabto_coap_server_send_observer_notification(struct nabto_coap_server_requests* requests, struct nabto_coap_server_observer* observer, uint8_t* buffer, uint8_t* end)
{
    uint8_t* ptr = buffer;
    struct nabto_coap_message_header header;
    memset(&header, 0, sizeof(struct nabto_coap_message_header));
    header.type = observer->notificationType;
    header.token = observer->token;
    header.code = observer->code;
    header.messageId = observer->messageId;

    ptr = nabto_coap_encode_header(&header, ptr, end);

    if (ptr == NULL) {
        // Not even the header fits. Leave observer state unchanged so
        // the caller can retry on a larger buffer or drop it with
        // nabto_coap_server_discard_send.
        return NULL;
    }

    uint16_t currentOption = 0;

    // Observe option (6). The final notification of an observation the
    // server ends carries none (RFC 7641 section 3.2).
    if (!observer->ending) {
        ptr = nabto_coap_encode_varint_option(NABTO_COAP_OPTION_OBSERVE - currentOption, observer->sequenceNumber, ptr, end);
        currentOption = NABTO_COAP_OPTION_OBSERVE;
    }

    // Content-Format option (12)
    if (observer->hasContentFormat) {
        uint16_t optionDelta = NABTO_COAP_OPTION_CONTENT_FORMAT - currentOption;
        ptr = nabto_coap_encode_varint_option(optionDelta, observer->contentFormat, ptr, end);
        currentOption = NABTO_COAP_OPTION_CONTENT_FORMAT;
    }

    // Payload
    ptr = nabto_coap_encode_payload(observer->payload, observer->payloadLength, ptr, end);

    if (ptr == NULL) {
        // The options or the payload do not fit. Notifications are not
        // sent block-wise, so they never will, and keeping the
        // notification queued blocked every later send on this requests
        // context. End the observation instead; the client can register
        // again and get the representation block-wise in the response.
        // The final notification has no options and no payload, only
        // the header that just fitted.
        nabto_coap_server_remove_observer(observer);
        return nabto_coap_server_send_observer_notification(requests, observer, buffer, end);
    }

    nabto_coap_server_observer_sent(requests, observer);

    return ptr;
}

/**
 * Write the next packet to the buffer. If it does not fit, an ACK, RST,
 * error response or notification header is kept. A Block1 Continue or a
 * response is kept with keepIfTooSmall, else it is taken as sent, which
 * is what nabto_coap_server_handle_send has always done. A notification
 * whose header fits but whose options or payload do not ends the
 * observation either way, see nabto_coap_server_handle_send2.
 */
static uint8_t* nabto_coap_server_send_next(struct nabto_coap_server_requests* requests, uint8_t* buffer, uint8_t* end, bool keepIfTooSmall)
{
    if (requests->errorConnection) {
        return nabto_coap_server_send_error(requests, buffer, end);
    }

    if (requests->ackConnection) {
        return nabto_coap_server_send_ack(requests, buffer, end);
    }

    if (requests->rstConnection) {
        return nabto_coap_server_send_rst(requests, buffer, end);
    }

    struct nabto_coap_server_request* request = requests->requestsSentinel->next;
    while(request != requests->requestsSentinel) {
        if ((request->state == NABTO_COAP_SERVER_REQUEST_STATE_REQUEST ||
             request->state == NABTO_COAP_SERVER_REQUEST_STATE_USER) &&
            request->hasBlock1Ack)
        {
            return nabto_coap_server_send_in_request_state(requests, request, buffer, end, keepIfTooSmall);
        } else if (request->state == NABTO_COAP_SERVER_REQUEST_STATE_RESPONSE &&
                   request->response.sendNow)
        {
            return nabto_coap_server_send_in_response_state(requests, request, buffer, end, keepIfTooSmall);
        }
        request = request->next;
    }

    // Check observers
    struct nabto_coap_server_observer* obs = requests->observersSentinel->next;
    while (obs != requests->observersSentinel) {
        if (obs->sendNow) {
            return nabto_coap_server_send_observer_notification(requests, obs, buffer, end);
        }
        obs = obs->next;
    }

    return NULL;
}

uint8_t* nabto_coap_server_handle_send(struct nabto_coap_server_requests* requests, uint8_t* buffer, uint8_t* end)
{
    return nabto_coap_server_send_next(requests, buffer, end, false);
}

nabto_coap_error nabto_coap_server_handle_send2(struct nabto_coap_server_requests* requests, uint8_t* buffer, uint8_t* end, uint8_t** packetEnd)
{
    *packetEnd = NULL;
    if (nabto_coap_server_next_event(requests) != NABTO_COAP_SERVER_NEXT_EVENT_SEND) {
        return NABTO_COAP_ERROR_NO_PACKET;
    }
    uint8_t* ptr = nabto_coap_server_send_next(requests, buffer, end, true);
    if (ptr == NULL) {
        return NABTO_COAP_ERROR_BUFFER_TOO_SMALL;
    }
    *packetEnd = ptr;
    return NABTO_COAP_ERROR_OK;
}

void nabto_coap_server_discard_send(struct nabto_coap_server_requests* requests)
{
    // The same packet as nabto_coap_server_handle_send picks.
    if (requests->errorConnection) {
        requests->errorConnection = NULL;
        requests->errorCode = 0;
        requests->errorMessageId = 0;
        requests->errorPayload = NULL;
        requests->errorPayloadLength = 0;
        return;
    }

    if (requests->ackConnection) {
        requests->ackConnection = NULL;
        return;
    }

    if (requests->rstConnection) {
        requests->rstConnection = NULL;
        return;
    }

    struct nabto_coap_server_request* request = requests->requestsSentinel->next;
    while(request != requests->requestsSentinel) {
        if ((request->state == NABTO_COAP_SERVER_REQUEST_STATE_REQUEST ||
             request->state == NABTO_COAP_SERVER_REQUEST_STATE_USER) &&
            request->hasBlock1Ack)
        {
            request->hasBlock1Ack = false;
            return;
        } else if (request->state == NABTO_COAP_SERVER_REQUEST_STATE_RESPONSE &&
                   request->response.sendNow)
        {
            // Without a buffer the response is marked as sent, so it is
            // retransmitted, or expires if it is a NON, as if lost.
            nabto_coap_server_send_in_response_state(requests, request, NULL, NULL, false);
            return;
        }
        request = request->next;
    }

    struct nabto_coap_server_observer* obs = requests->observersSentinel->next;
    while (obs != requests->observersSentinel) {
        if (obs->sendNow) {
            nabto_coap_server_observer_sent(requests, obs);
            return;
        }
        obs = obs->next;
    }
}

void nabto_coap_server_free_request(struct nabto_coap_server_request* request)
{
    struct nabto_coap_server* server = request->requests->server;
    struct nabto_coap_server_requests* requests = request->requests;
    if (!request->isFreed || request->state != NABTO_COAP_SERVER_REQUEST_STATE_DONE) {
        // dont free before user frees and server is done
        return;
    }
    nabto_coap_server_remove_request_from_list(request);

    if (request->payload) {
        server->allocator.free(request->payload);
    }

    nabto_coap_server_response_release_payload(request);

    struct nabto_coap_server_request_parameter* iterator = request->parameterSentinel.next;
    while(iterator != &request->parameterSentinel) {
        struct nabto_coap_server_request_parameter* current = iterator;
        iterator = iterator->next;
        server->allocator.free(current->value);
        server->allocator.free(current);
    }


    server->allocator.free(request);

    requests->activeRequests--;
}

uint32_t nabto_coap_server_stamp_now(struct nabto_coap_server_requests* requests)
{
    return requests->getStamp(requests->userData);
}

void nabto_coap_server_remove_resource(struct nabto_coap_server_resource* resource)
{
    resource->handler = NULL;
    resource->handlerUserData = NULL;
}

nabto_coap_error nabto_coap_server_add_resource(struct nabto_coap_server* server, nabto_coap_code method, const char** segments, nabto_coap_server_resource_handler handler, void* userData, struct nabto_coap_server_resource** resource)
{
    return nabto_coap_server_add_resource_into_tree(server, server->root, method, segments, handler, userData, resource);
}

void* nabto_coap_server_find_resource_data(struct nabto_coap_server* server, nabto_coap_code method, const char** segments, struct nn_string_map* parameters)
{
    struct nabto_coap_router_node* currentNode = server->root;
    size_t i = 0;
    const char* currentSegment = segments[i];

    while (currentSegment != NULL) {
        struct nabto_coap_router_path_segment* segment = nabto_coap_server_find_path_segment(currentNode, (const char*)currentSegment, strlen(currentSegment));
        if (segment) {
            // We found the current segment, moving on to the next or breaks if we reached the end.
            currentNode = segment->node;
            i++;
            currentSegment = segments[i];
        } else {
            // test if currentNode has a parameter
            if (currentNode->parameter.name != NULL) {
                if (parameters != NULL) {
                    struct nn_string_map_iterator it = nn_string_map_insert(parameters, currentNode->parameter.name, currentSegment);
                    if (nn_string_map_is_end(&it)) {
                        return NULL;
                    }
                }
                currentNode = currentNode->parameter.node;
            } else {
                // We did not find a matching segment nor a parameter. Resource does not exist
                return NULL;
            }
            i++;
            currentSegment = segments[i];
        }
    }

    if (method == NABTO_COAP_CODE_GET && currentNode->getHandler.handler) {
        return currentNode->getHandler.handlerUserData;
    } else if (method == NABTO_COAP_CODE_POST && currentNode->postHandler.handler) {
        return currentNode->postHandler.handlerUserData;
    } else if (method == NABTO_COAP_CODE_PUT && currentNode->putHandler.handler) {
        return currentNode->putHandler.handlerUserData;
    } else if (method == NABTO_COAP_CODE_DELETE && currentNode->deleteHandler.handler) {
        return currentNode->deleteHandler.handlerUserData;
    } else {
        return NULL;
    }
}


struct nabto_coap_router_path_segment* nabto_coap_server_find_path_segment(struct nabto_coap_router_node* node, const char* segment, size_t segmentLength)
{
    struct nabto_coap_router_path_segment* iterator = node->pathSegmentsSentinel.next;
    while(iterator != &node->pathSegmentsSentinel) {
        size_t currentLength = strlen(iterator->segment);
        if (currentLength == segmentLength && memcmp(iterator->segment, segment, segmentLength) == 0) {
            return iterator;
        }
        iterator = iterator->next;
    }
    return NULL;
}

void nabto_coap_router_insert_path_segment(struct nabto_coap_router_path_segment* afterThis, struct nabto_coap_router_path_segment* segment)
{
    struct nabto_coap_router_path_segment* before = afterThis;
    struct nabto_coap_router_path_segment* after = afterThis->next;

    before->next = segment;
    segment->next = after;
    after->prev = segment;
    segment->prev = before;
}

/**
 * A parameter segment is written {name} and name is at least one
 * character. Get the length of name, or false if the segment is not a
 * well formed parameter.
 */
static bool nabto_coap_server_parameter_name_length(const char* segment, size_t* nameLength)
{
    size_t length = strlen(segment);
    if (length < 3 || segment[0] != '{' || segment[length-1] != '}') {
        return false;
    }
    *nameLength = length - 2;
    return true;
}

nabto_coap_error nabto_coap_server_add_resource_into_tree(struct nabto_coap_server* server, struct nabto_coap_router_node* parent, nabto_coap_code method, const char** path, nabto_coap_server_resource_handler handler, void* userData, struct nabto_coap_server_resource** userRes)
{
    // build the tree one path segment at a time
    while (*path != NULL) {
        const char* segment = *path;
        struct nabto_coap_router_node* child;
        if (*segment == '{') {
            // this is a parameter
            size_t nameLength;
            if (!nabto_coap_server_parameter_name_length(segment, &nameLength)) {
                return NABTO_COAP_ERROR_INVALID_PARAMETER;
            }
            if (parent->parameter.name == NULL) {
                char* parameterName = server->allocator.calloc(nameLength + 1, 1); // room for the terminating zero
                if (parameterName == NULL) {
                    return NABTO_COAP_ERROR_OUT_OF_MEMORY;
                }
                memcpy(parameterName, segment+1, nameLength);
                parent->parameter.name = parameterName;
                parent->parameter.node = nabto_coap_router_node_new(server);
                if (parent->parameter.node == NULL) {
                    server->allocator.free(parameterName);
                    parent->parameter.name = NULL;
                    return NABTO_COAP_ERROR_OUT_OF_MEMORY;
                }
            } else if (strlen(parent->parameter.name) != nameLength ||
                       memcmp(parent->parameter.name, segment+1, nameLength) != 0) {
                // This is an unknown parameter on a parent where a parameter already exists
                return NABTO_COAP_ERROR_INVALID_PARAMETER;
            }
            child = parent->parameter.node;

        } else {
            struct nabto_coap_router_path_segment* pathSegment = nabto_coap_server_find_path_segment(parent, segment, strlen(segment));
            if (pathSegment == NULL) {
                pathSegment = nabto_coap_router_path_segment_new(server);
                if (pathSegment == NULL) {
                    return NABTO_COAP_ERROR_OUT_OF_MEMORY;
                }
                pathSegment->segment = nn_strdup(segment, &server->allocator);
                if (pathSegment->segment == NULL) {
                    server->allocator.free(pathSegment);
                    return NABTO_COAP_ERROR_OUT_OF_MEMORY;
                }
                pathSegment->node = nabto_coap_router_node_new(server);
                if (pathSegment->node == NULL) {
                    server->allocator.free(pathSegment->segment);
                    server->allocator.free(pathSegment);
                    return NABTO_COAP_ERROR_OUT_OF_MEMORY;
                }
                nabto_coap_router_insert_path_segment(parent->pathSegmentsSentinel.prev, pathSegment);
            }
            child = pathSegment->node;
        }
        parent = child;
        path++;
    }

    struct nabto_coap_server_resource* resource = NULL;
    if (method == NABTO_COAP_CODE_GET) {
        resource = &parent->getHandler;
    } else if (method == NABTO_COAP_CODE_POST) {
        resource = &parent->postHandler;
    } else if (method == NABTO_COAP_CODE_PUT) {
        resource = &parent->putHandler;
    } else if (method == NABTO_COAP_CODE_DELETE) {
        resource = &parent->deleteHandler;
    } else {
    }
    if (resource) {
        resource->handler = handler;
        resource->handlerUserData = userData;
        *userRes = resource;
    }
    return NABTO_COAP_ERROR_OK;
}

nabto_coap_error nabto_coap_server_send_error_response(struct nabto_coap_server_request* request, nabto_coap_code status, const char* description)
{
    nabto_coap_server_response_set_code(request, status);
    if (description != NULL) {
        // rfc 7252 section 5.5.2 says a diagnostic message is utf8 but no content format should be given
        nabto_coap_error err = nabto_coap_server_response_set_payload(request, description, strlen(description));
        if (err != NABTO_COAP_ERROR_OK) {
            return err;
        }
    }
    return nabto_coap_server_response_ready(request);
}


void nabto_coap_server_response_set_code(struct nabto_coap_server_request* request, nabto_coap_code code)
{
    request->response.code = code;
}

void nabto_coap_server_response_set_code_human(struct nabto_coap_server_request* request, uint16_t humanCode)
{
    int code = humanCode % 100;
    int klass = humanCode / 100;
    nabto_coap_server_response_set_code(request, (nabto_coap_code)(NABTO_COAP_CODE(klass, code)));
}

nabto_coap_error nabto_coap_server_response_set_payload(struct nabto_coap_server_request* request, const void* data, size_t dataSize)
{
    struct nabto_coap_server* server = request->requests->server;
    // Replace any payload set earlier instead of leaking it.
    nabto_coap_server_response_release_payload(request);
    request->response.payload = server->allocator.calloc(1, dataSize + 1);
    if (request->response.payload == NULL) {
        return NABTO_COAP_ERROR_OUT_OF_MEMORY;
    }
    memcpy(request->response.payload, data, dataSize);
    request->response.payloadLength = dataSize;
    return NABTO_COAP_ERROR_OK;
}

void nabto_coap_server_response_set_content_format(struct nabto_coap_server_request* request, uint16_t contentFormat)
{
    request->response.hasContentFormat = true;
    request->response.contentFormat = contentFormat;

}

/**
 * Apply the Block2 option the request carried (RFC 7959 section 2.4,
 * early negotiation), now that the application has set the payload.
 *
 * Section 2.4: "A server MUST use the block size indicated or a smaller
 * size", so a requested SZX below our own preference is adopted and one
 * above it is ignored. The requested block number counts in the client's
 * block size, which is then not necessarily the size we serve with, so
 * the block to start at is derived from the byte offset rather than
 * copied. Both sizes are powers of two and ours is never the larger, so
 * that division is exact.
 *
 * A block at or past the end of the body gets the same 4.00 the
 * later-block path gives (audit H1, sc-4811); RFC 7959 has no code of its
 * own for it.
 */
static void nabto_coap_server_apply_block2_request(struct nabto_coap_server_request* request)
{
    struct nabto_coap_server_response* response = &request->response;
    if (!request->hasBlock2Request) {
        return;
    }
    request->hasBlock2Request = false;

    uint32_t szx = NABTO_COAP_BLOCK_SIZE(request->block2Request);
    if (szx < response->block2Size) {
        response->block2Size = szx;
    }

    uint32_t offset = NABTO_COAP_BLOCK_OFFSET(request->block2Request);
    if (offset != 0 && offset >= response->payloadLength) {
        nabto_coap_server_response_release_payload(request);
        response->staticPayload = true;
        response->payload = (void*)badBlockOption;
        response->payloadLength = strlen(badBlockOption);
        response->hasContentFormat = false;
        response->block2Current = 0;
        nabto_coap_server_response_set_code(request, NABTO_COAP_CODE_BAD_REQUEST);
        return;
    }

    response->block2Current = (uint32_t)(offset / nabto_coap_block_size_from_szx(response->block2Size));
}

nabto_coap_error nabto_coap_server_response_ready(struct nabto_coap_server_request* request)
{
    if (request->connection == NULL) {
        // the connection is removed.
        request->state = NABTO_COAP_SERVER_REQUEST_STATE_DONE;
        //nabto_coap_server_free_request(request);
        return NABTO_COAP_ERROR_NO_CONNECTION;
    } else {
        nabto_coap_server_apply_block2_request(request);
        request->state = NABTO_COAP_SERVER_REQUEST_STATE_RESPONSE;
        request->response.sendNow = true;
        request->requests->notifyEvent(request->requests->userData);
        return NABTO_COAP_ERROR_OK;
    }
}

int32_t nabto_coap_server_request_get_content_format(struct nabto_coap_server_request* request)
{
    if (request->hasContentFormat) {
        return request->contentFormat;
    }
    return -1;
}

bool nabto_coap_server_request_get_payload(struct nabto_coap_server_request* request, void** payload, size_t* payloadLength)
{
    *payload = request->payload;
    *payloadLength = request->payloadLength;
    return (request->payloadLength > 0);
}

void* nabto_coap_server_request_get_connection(struct nabto_coap_server_request* request)
{
    return request->connection;
}

const char* nabto_coap_server_request_get_parameter(struct nabto_coap_server_request* request, const char* parameter)
{
    struct nabto_coap_server_request_parameter* iterator = request->parameterSentinel.next;
    while(iterator != &request->parameterSentinel) {
        if (strcmp(iterator->parameter->name, parameter) == 0) {
            return iterator->value;
        }
        iterator = iterator->next;
    }
    return NULL;
}

void nabto_coap_server_observer_remove_from_list(struct nabto_coap_server_observer* observer)
{
    struct nabto_coap_server_observer* prev = observer->prev;
    struct nabto_coap_server_observer* next = observer->next;
    prev->next = next;
    next->prev = prev;
    observer->next = observer;
    observer->prev = observer;
}

// The request which registered the observer may still be alive,
// retransmitting its initial response or held by the application. It
// must not hand out an observer which is freed or being ended.
static void nabto_coap_server_observer_detach_requests(struct nabto_coap_server_observer* observer)
{
    struct nabto_coap_server_requests* requests = observer->requests;
    struct nabto_coap_server_request* request = requests->requestsSentinel->next;
    while (request != requests->requestsSentinel) {
        if (request->observer == observer) {
            request->observer = NULL;
        }
        request = request->next;
    }
}

void nabto_coap_server_observer_free(struct nabto_coap_server_observer* observer)
{
    struct nabto_coap_server_requests* requests = observer->requests;
    struct nabto_coap_server* server = requests->server;
    nabto_coap_server_observer_remove_from_list(observer);
    requests->activeObservers--;

    nabto_coap_server_observer_detach_requests(observer);

    if (observer->payload) {
        server->allocator.free(observer->payload);
    }
    if (observer->pendingPayload) {
        server->allocator.free(observer->pendingPayload);
    }
    server->allocator.free(observer);
}

/**
 * RFC 7641 section 4.4: the Observe value of a notification is a 24 bit
 * sequence number, which wraps. Above 2^24 - 1 it would need a fourth
 * byte, and section 2 limits the option to three, so a receiver rejects
 * the whole notification.
 */
static uint32_t nabto_coap_server_observe_next_sequence(uint32_t sequenceNumber)
{
    return (sequenceNumber + 1) & 0xFFFFFFu;
}

void nabto_coap_server_observer_promote_pending(struct nabto_coap_server_requests* requests, struct nabto_coap_server_observer* observer)
{
    if (!observer->pendingValid) {
        return;
    }
    struct nabto_coap_server* server = requests->server;

    if (observer->payload) {
        server->allocator.free(observer->payload);
    }
    observer->code = observer->pendingCode;
    observer->hasContentFormat = observer->pendingHasContentFormat;
    observer->contentFormat = observer->pendingContentFormat;
    observer->payload = observer->pendingPayload;
    observer->payloadLength = observer->pendingPayloadLength;

    observer->sequenceNumber = nabto_coap_server_observe_next_sequence(observer->sequenceNumber);
    observer->messageId = nabto_coap_server_next_message_id(requests);
    observer->retransmissions = 0;
    observer->sendNow = true;
    observer->waitingForAck = false;

    observer->pendingValid = false;
    observer->pendingPayload = NULL;
    observer->pendingPayloadLength = 0;
    observer->pendingHasContentFormat = false;
}

bool nabto_coap_server_request_is_observe(struct nabto_coap_server_request* request)
{
    return request->isObserveRegister;
}

nabto_coap_error nabto_coap_server_request_accept_observe(struct nabto_coap_server_request* request)
{
    if (!request->isObserveRegister) {
        return NABTO_COAP_ERROR_INVALID_PARAMETER;
    }
    if (request->connection == NULL) {
        // The connection was removed while the application had the
        // request. An observer for it could never be sent to, and would
        // have the send path report a packet for a NULL connection.
        return NABTO_COAP_ERROR_NO_CONNECTION;
    }
    struct nabto_coap_server_requests* requests = request->requests;
    struct nabto_coap_server* server = requests->server;

    // An observer for this token+connection is replaced. That never
    // grows the count, so only a fresh registration is held to the
    // limit, and the old observer is only freed once the new one is
    // sure to take its place.
    struct nabto_coap_server_observer* existing = NULL;
    struct nabto_coap_server_observer* it = requests->observersSentinel->next;
    while (it != requests->observersSentinel) {
        if (it->connection == request->connection &&
            nabto_coap_token_equal(&it->token, &request->token))
        {
            existing = it;
            break;
        }
        it = it->next;
    }

    if (existing == NULL && requests->activeObservers >= requests->maxObservers) {
        return NABTO_COAP_ERROR_OUT_OF_MEMORY;
    }

    struct nabto_coap_server_observer* observer = server->allocator.calloc(1, sizeof(struct nabto_coap_server_observer));
    if (observer == NULL) {
        return NABTO_COAP_ERROR_OUT_OF_MEMORY;
    }
    if (existing) {
        nabto_coap_server_observer_free(existing);
    }
    observer->requests = requests;
    observer->resource = request->resource;
    observer->connection = request->connection;
    observer->token = request->token;
    observer->sequenceNumber = 0;
    observer->notificationType = NABTO_COAP_TYPE_CON;

    // Insert into list
    struct nabto_coap_server_observer* sentinel = requests->observersSentinel;
    struct nabto_coap_server_observer* after = sentinel->next;
    sentinel->next = observer;
    observer->next = after;
    after->prev = observer;
    observer->prev = sentinel;
    requests->activeObservers++;

    request->observer = observer;
    return NABTO_COAP_ERROR_OK;
}

nabto_coap_error nabto_coap_server_resource_notify(
    struct nabto_coap_server_requests* requests,
    struct nabto_coap_server_resource* resource,
    nabto_coap_code code,
    uint16_t contentFormat,
    const void* payload,
    size_t payloadLength)
{
    struct nabto_coap_server* server = requests->server;
    nabto_coap_error result = NABTO_COAP_ERROR_OK;
    bool anyMarkedSendNow = false;
    struct nabto_coap_server_observer* obs = requests->observersSentinel->next;
    while (obs != requests->observersSentinel) {
        if (obs->resource == resource) {
            uint8_t* newPayload = NULL;
            if (payloadLength > 0 && payload != NULL) {
                newPayload = server->allocator.calloc(1, payloadLength + 1);
                if (newPayload == NULL) {
                    // Skip this observer; keep going so other observers
                    // are still notified.
                    result = NABTO_COAP_ERROR_OUT_OF_MEMORY;
                    obs = obs->next;
                    continue;
                }
                memcpy(newPayload, payload, payloadLength);
            }

            if (obs->waitingForAck) {
                // A CON is currently in flight. Don't clobber its
                // messageId/retransmission state — coalesce the new state
                // into the pending slot. It will be promoted to the
                // current notification once the in-flight CON is ACKed.
                if (obs->pendingPayload) {
                    server->allocator.free(obs->pendingPayload);
                }
                obs->pendingValid = true;
                obs->pendingCode = code;
                obs->pendingHasContentFormat = true;
                obs->pendingContentFormat = contentFormat;
                obs->pendingPayload = newPayload;
                obs->pendingPayloadLength = newPayload ? payloadLength : 0;
            } else {
                if (obs->payload) {
                    server->allocator.free(obs->payload);
                    obs->payload = NULL;
                    obs->payloadLength = 0;
                }
                obs->sequenceNumber = nabto_coap_server_observe_next_sequence(obs->sequenceNumber);
                obs->code = code;
                obs->hasContentFormat = true;
                obs->contentFormat = contentFormat;
                obs->payload = newPayload;
                obs->payloadLength = newPayload ? payloadLength : 0;
                obs->messageId = nabto_coap_server_next_message_id(requests);
                obs->retransmissions = 0;
                obs->sendNow = true;
                anyMarkedSendNow = true;
            }
        }
        obs = obs->next;
    }
    if (anyMarkedSendNow) {
        requests->notifyEvent(requests->userData);
    }
    return result;
}

struct nabto_coap_server_observer* nabto_coap_server_request_get_observer(struct nabto_coap_server_request* request)
{
    return request->observer;
}

void nabto_coap_server_remove_observer(struct nabto_coap_server_observer* observer)
{
    nabto_coap_server_remove_observer_with_code(observer, NABTO_COAP_CODE_SERVICE_UNAVAILABLE);
}

void nabto_coap_server_remove_observer_with_code(struct nabto_coap_server_observer* observer, nabto_coap_code code)
{
    if (observer->ending) {
        // The final notification is already on its way.
        return;
    }
    struct nabto_coap_server_requests* requests = observer->requests;
    struct nabto_coap_server* server = requests->server;

    nabto_coap_server_observer_detach_requests(observer);

    // RFC 7641 section 3.2: a notification with a response code other
    // than 2.xx and no Observe option ends the observation at the
    // client. Freeing the observer silently left the client waiting,
    // without a timeout, for notifications that never came. The final
    // notification supersedes one still in flight, whose retransmission
    // stops, and any pending update is dropped.
    if (observer->payload) {
        server->allocator.free(observer->payload);
        observer->payload = NULL;
    }
    observer->payloadLength = 0;
    if (observer->pendingPayload) {
        server->allocator.free(observer->pendingPayload);
        observer->pendingPayload = NULL;
    }
    observer->pendingPayloadLength = 0;
    observer->pendingValid = false;

    observer->ending = true;
    observer->resource = NULL;
    observer->code = code;
    observer->hasContentFormat = false;
    observer->notificationType = NABTO_COAP_TYPE_CON;
    observer->messageId = nabto_coap_server_next_message_id(requests);
    observer->retransmissions = 0;
    observer->waitingForAck = false;
    observer->sendNow = true;
    requests->notifyEvent(requests->userData);
}

void nabto_coap_server_remove_connection(struct nabto_coap_server_requests* requests, void* connection)
{
    // Remove observers for this connection
    struct nabto_coap_server_observer* obsIt = requests->observersSentinel->next;
    while (obsIt != requests->observersSentinel) {
        struct nabto_coap_server_observer* currentObs = obsIt;
        obsIt = obsIt->next;
        if (currentObs->connection == connection) {
            nabto_coap_server_observer_free(currentObs);
        }
    }

    // Loop over all requests terminate all request where the
    // connection is dead. Or mark them as connection dead so they
    // will die when the user code resolves the request.

    struct nabto_coap_server_request* it = requests->requestsSentinel->next;
    while(it != requests->requestsSentinel) {
        struct nabto_coap_server_request* current = it;
        it = it->next;

        if (current->connection == connection) {
            if (current->state == NABTO_COAP_SERVER_REQUEST_STATE_REQUEST) {
                current->isFreed = true;
                current->state = NABTO_COAP_SERVER_REQUEST_STATE_DONE;
                nabto_coap_server_free_request(current);
            } else  if (current->state == NABTO_COAP_SERVER_REQUEST_STATE_RESPONSE) {
                current->state = NABTO_COAP_SERVER_REQUEST_STATE_DONE;
                nabto_coap_server_free_request(current);
            } else {
                current->connection = NULL;
                // A Continue still queued for the request has nowhere to
                // go. Left set, next_event keeps asking to send it while
                // get_connection_send has no connection to send it on.
                current->hasBlock1Ack = false;
                // remove the connection when the response is ready.
            }
        }
    }
    if (requests->ackConnection == connection) {
        requests->ackConnection = NULL;
    }

    if (requests->rstConnection == connection) {
        requests->rstConnection = NULL;
    }

    if (requests->errorConnection == connection) {
        requests->errorConnection = NULL;
    }
}

uint16_t nabto_coap_server_next_message_id(struct nabto_coap_server_requests* requests)
{
    requests->messageId++;
    return requests->messageId;
}

struct nabto_coap_router_node* nabto_coap_router_node_new(struct nabto_coap_server* server)
{
    struct nabto_coap_router_node* node = server->allocator.calloc(1, sizeof(struct nabto_coap_router_node));
    if (node == NULL) {
        return NULL;
    }
    node->pathSegmentsSentinel.next = &node->pathSegmentsSentinel;
    node->pathSegmentsSentinel.prev = &node->pathSegmentsSentinel;
    return node;
}

/**
 * Move the children of child up into node, so child can be freed without
 * freeing its subtree. node must not have a parameter.
 */
static void nabto_coap_router_node_adopt_children(struct nabto_coap_router_node* node, struct nabto_coap_router_node* child)
{
    node->parameter = child->parameter;

    struct nabto_coap_router_path_segment* childSentinel = &child->pathSegmentsSentinel;
    if (childSentinel->next != childSentinel) {
        struct nabto_coap_router_path_segment* first = childSentinel->next;
        struct nabto_coap_router_path_segment* last = childSentinel->prev;
        struct nabto_coap_router_path_segment* sentinel = &node->pathSegmentsSentinel;
        first->prev = sentinel->prev;
        sentinel->prev->next = first;
        last->next = sentinel;
        sentinel->prev = last;
    }
}

void nabto_coap_router_node_free(struct nabto_coap_server* server, struct nabto_coap_router_node* node)
{
    // Free the tree without recursion: detach one child of node at a time,
    // move the child's own children up into node and free the child.
    for (;;) {
        struct nabto_coap_router_node* child;
        if (node->parameter.name != NULL) {
            child = node->parameter.node;
            server->allocator.free(node->parameter.name);
            node->parameter.name = NULL;
            node->parameter.node = NULL;
        } else if (node->pathSegmentsSentinel.next != &node->pathSegmentsSentinel) {
            struct nabto_coap_router_path_segment* current = node->pathSegmentsSentinel.next;
            current->prev->next = current->next;
            current->next->prev = current->prev;
            child = current->node;
            server->allocator.free(current->segment);
            server->allocator.free(current);
        } else {
            break;
        }
        nabto_coap_router_node_adopt_children(node, child);
        server->allocator.free(child);
    }

    server->allocator.free(node);
}

struct nabto_coap_router_path_segment* nabto_coap_router_path_segment_new(struct nabto_coap_server* server)
{
    struct nabto_coap_router_path_segment* segment = server->allocator.calloc(1, sizeof(struct nabto_coap_router_path_segment));
    return segment;
}


void nabto_coap_router_path_segment_free(struct nabto_coap_server* server, struct nabto_coap_router_path_segment* segment)
{
    server->allocator.free(segment);
}
