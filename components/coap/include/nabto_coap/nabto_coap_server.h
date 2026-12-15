#ifndef _NABTO_COAP_SERVER_H_
#define _NABTO_COAP_SERVER_H_

#include <nn/allocator.h>
#include <nn/log.h>
#include <nn/string_map.h>

#include "nabto_coap.h"
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NABTO_COAP_SERVER_LOG_MODULE "coap_server"
struct nabto_coap_server;

enum nabto_coap_server_next_event {
    NABTO_COAP_SERVER_NEXT_EVENT_SEND,
    NABTO_COAP_SERVER_NEXT_EVENT_WAIT,
    NABTO_COAP_SERVER_NEXT_EVENT_NOTHING
};

typedef void* (*nabto_coap_alloc)(size_t size);
typedef void (*nabto_coap_free)(void* data);

struct nabto_coap_server_request;
struct nabto_coap_server_response;
struct nabto_coap_server_resource;
struct nabto_coap_server_request_parameter;
struct nabto_coap_server_observer;

struct nabto_coap_server {
    struct nn_log* logger;
    struct nn_allocator allocator;
    struct nabto_coap_router_node* root;
    uint32_t ackTimeout;
};

/**
 * For each server there can be several request contexts. Each requests context
 * handles all the retransmissions etc for the group of requests. On some
 * systems it can be beneficial to have a requests context pr connection.
 */
struct nabto_coap_server_requests {
    struct nabto_coap_server* server;
    struct nabto_coap_server_request* requestsSentinel;

    nabto_coap_get_stamp getStamp;
    // notify implementation that an event has potentially occured.
    nabto_coap_notify_event notifyEvent;

    // userData for getStamp and notifyEvent
    void* userData;

    uint16_t messageId;

    // At most one pending error response. If errorConnection is non
    // null an error is waiting to be sent; further errors are dropped
    // until it has been sent (a CON client retransmits its request).
    void*            errorConnection;
    nabto_coap_type  errorType; // ACK (piggybacked) for CON requests, NON for NON requests
    uint8_t          errorCode;
    nabto_coap_token errorToken;
    uint16_t         errorMessageId;
    const void*      errorPayload;
    size_t           errorPayloadLength;

    // At most one pending empty ACK, same drop rule as above.
    uint16_t ackMessageId;
    void* ackConnection;

    // At most one pending RST, same drop rule as above.
    uint16_t rstMessageId;
    void* rstConnection;

    size_t maxRequests; // max concurrent requests
    size_t activeRequests;
    size_t maxRequestPayload; // max reassembled request body
    size_t maxObservers; // max observers across all connections
    size_t activeObservers;

    struct nabto_coap_server_observer* observersSentinel;
};

nabto_coap_error nabto_coap_server_init(struct nabto_coap_server* server, struct nn_log* logger, struct nn_allocator* allocator);

nabto_coap_error nabto_coap_server_requests_init(struct nabto_coap_server_requests* requests, struct nabto_coap_server* server, nabto_coap_get_stamp getStamp, nabto_coap_notify_event notifyEvent, void* userData);

void nabto_coap_server_destroy(struct nabto_coap_server* server);

void nabto_coap_server_requests_destroy(struct nabto_coap_server_requests* requests);


void nabto_coap_server_limit_requests(struct nabto_coap_server_requests* requests, size_t limit);

/**
 * Limit the size of a request body. A request whose body, reassembled
 * from Block1 chunks or sent in one packet, would exceed the limit is
 * answered with 4.13 Request Entity Too Large before it reaches the
 * resource handler. Unlimited by default.
 */
void nabto_coap_server_limit_request_size(struct nabto_coap_server_requests* requests, size_t limit);

/**
 * Limit the number of observers on the requests context, counted
 * across all connections. Observers outlive the request which
 * registered them, so nabto_coap_server_limit_requests does not bound
 * them. When the limit is reached
 * nabto_coap_server_request_accept_observe returns
 * NABTO_COAP_ERROR_OUT_OF_MEMORY. Re-registering a token already
 * observing on the same connection replaces that observer and is not
 * refused by the limit. Unlimited by default.
 */
void nabto_coap_server_limit_observers(struct nabto_coap_server_requests* requests, size_t limit);

/**
 * Add resource handlers to a server
 */
typedef void (*nabto_coap_server_resource_handler)(struct nabto_coap_server_request* request, void* userData);

/**
 * Add a resource to the coap server.
 *
 * The path of the url is split into a null terminated segments
 * array. i.e. /iam/users/{user}/roles/{role} is encoded as { "iam",
 * "users", "{user}", "roles", "{role}", NULL }
 */
nabto_coap_error nabto_coap_server_add_resource(struct nabto_coap_server* server, nabto_coap_code method, const char** segments, nabto_coap_server_resource_handler handler, void* userData, struct nabto_coap_server_resource** resource);

void nabto_coap_server_remove_resource(struct nabto_coap_server_resource* resource);

/**
 * Find the userdata of a previously added resource.
 * parameters must be an initialized string map
 */
void* nabto_coap_server_find_resource_data(struct nabto_coap_server* server, nabto_coap_code method, const char** segments, struct nn_string_map* parameters);


nabto_coap_error nabto_coap_server_send_error_response(struct nabto_coap_server_request* request, nabto_coap_code status, const char* description);

void nabto_coap_server_response_set_code(struct nabto_coap_server_request* request, nabto_coap_code code);
void nabto_coap_server_response_set_code_human(struct nabto_coap_server_request* request, uint16_t humanCode);

nabto_coap_error nabto_coap_server_response_set_payload(struct nabto_coap_server_request* request, const void* data, size_t dataSize);

void nabto_coap_server_response_set_content_format(struct nabto_coap_server_request* request, uint16_t format);

nabto_coap_error nabto_coap_server_response_ready(struct nabto_coap_server_request* request);

void nabto_coap_server_request_free(struct nabto_coap_server_request* request);

/**
 * request functions
 */

/**
 * Get content format, if no content format is present return -1 else
 * a contentFormat between 0 and 2^16-1 is returned.
 */
int32_t nabto_coap_server_request_get_content_format(struct nabto_coap_server_request* request);

bool nabto_coap_server_request_get_payload(struct nabto_coap_server_request* request, void** payload, size_t* payloadLength);

void* nabto_coap_server_request_get_connection(struct nabto_coap_server_request* request);

const char* nabto_coap_server_request_get_parameter(struct nabto_coap_server_request* request, const char* parameter);

/**
 * Check if a request is an observe registration (GET + Observe=0).
 */
bool nabto_coap_server_request_is_observe(struct nabto_coap_server_request* request);

/**
 * Accept an observe registration from a request handler.
 * Creates an observer entry that will receive future notifications.
 * Must be called before nabto_coap_server_response_ready().
 * Returns NABTO_COAP_ERROR_OUT_OF_MEMORY if the observer could not be
 * allocated or the limit set with nabto_coap_server_limit_observers
 * has been reached; the handler then answers the request as it sees
 * fit, e.g. 5.03 Service Unavailable, or as a plain GET without
 * observe. Returns NABTO_COAP_ERROR_NO_CONNECTION if the connection
 * has been removed since the request arrived.
 */
nabto_coap_error nabto_coap_server_request_accept_observe(struct nabto_coap_server_request* request);

/**
 * Get the observer handle for a request that has had observe accepted.
 * Returns NULL if the request was not accepted as an observe
 * registration, or if the observer has since been removed (by
 * nabto_coap_server_remove_observer, a RST from the client, retransmits
 * exhausted, a notification too large to send, or the connection being
 * removed). Those events invalidate
 * a handle obtained earlier, so call this again instead of caching the
 * handle. The returned pointer can be passed to
 * nabto_coap_server_remove_observer().
 */
struct nabto_coap_server_observer* nabto_coap_server_request_get_observer(struct nabto_coap_server_request* request);

/**
 * Push a notification to all observers of a resource.
 * Each observer receives a CON message with the given payload.
 * Notifications are not sent block-wise: if the notification does not
 * fit the buffer given to nabto_coap_server_handle_send, the
 * observation is ended as by nabto_coap_server_remove_observer.
 */
nabto_coap_error nabto_coap_server_resource_notify(
    struct nabto_coap_server_requests* requests,
    struct nabto_coap_server_resource* resource,
    nabto_coap_code code,
    uint16_t contentFormat,
    const void* payload,
    size_t payloadLength);

/**
 * End an observation from the server, with 5.03 Service Unavailable.
 * Same as nabto_coap_server_remove_observer_with_code.
 */
void nabto_coap_server_remove_observer(struct nabto_coap_server_observer* observer);

/**
 * End an observation from the server. The client is sent a final
 * notification with the given code, which should be an error such as
 * 4.03 Forbidden when access was revoked, and no Observe option, so it
 * learns that the observation is over (RFC 7641 section 3.2). The
 * observer gets no further notifications and is freed once the final
 * one is acknowledged, reset or its retransmissions run out, or when
 * its connection is removed; until then it counts against
 * nabto_coap_server_limit_observers. The handle is invalid after this
 * call, and nabto_coap_server_request_get_observer returns NULL.
 */
void nabto_coap_server_remove_observer_with_code(struct nabto_coap_server_observer* observer, nabto_coap_code code);

/**
 * handle packets and events
 */
void nabto_coap_server_handle_packet(struct nabto_coap_server_requests* requests, void* connection, const uint8_t* packet, size_t packetSize);

void nabto_coap_server_remove_connection(struct nabto_coap_server_requests* requests, void* connection);

enum nabto_coap_server_next_event nabto_coap_server_next_event(struct nabto_coap_server_requests* requests);

/**
 * Write the next packet to send into [buffer, end).
 *
 * @param packetEnd  Set to the end of the packet on NABTO_COAP_ERROR_OK,
 *   the packet is (*packetEnd - buffer) bytes long. NULL otherwise.
 * @return NABTO_COAP_ERROR_OK  The packet is written, send it to the
 *     connection nabto_coap_server_get_connection_send returned before
 *     this call.
 *   NABTO_COAP_ERROR_NO_PACKET  There is nothing to send.
 *   NABTO_COAP_ERROR_BUFFER_TOO_SMALL  The packet does not fit. It is
 *     kept: call again with a larger buffer, or drop it with
 *     nabto_coap_server_discard_send. Until one of the two is done,
 *     nabto_coap_server_next_event returns
 *     NABTO_COAP_SERVER_NEXT_EVENT_SEND for it.
 *
 * A notification whose header fits but whose options or payload do not
 * is the exception. Notifications are not sent block-wise, so it would
 * not fit on a retry either: the observation is ended as by
 * nabto_coap_server_remove_observer, and its final notification, which
 * is only the header, is written and NABTO_COAP_ERROR_OK returned. The
 * client can register again and get the representation block-wise in
 * the response.
 */
nabto_coap_error nabto_coap_server_handle_send2(struct nabto_coap_server_requests* requests, uint8_t* buffer, uint8_t* end, uint8_t** packetEnd);

/**
 * @deprecated Use nabto_coap_server_handle_send2, which tells a packet
 * which does not fit from no packet.
 *
 * @return The ptr where bytes have been written till in the buffer.
 *   The number of bytes written is calculated as (ptr - buffer). If
 *   the function returns NULL there is not a valid packet in the
 *   buffer. If non null is returned, the ptr is between buffer and
 *   end.
 *
 * If NULL is returned while nabto_coap_server_next_event returns
 * NABTO_COAP_SERVER_NEXT_EVENT_SEND, an ACK, RST, error response or the
 * header of a notification did not fit the buffer. The packet is kept,
 * so retry with a larger buffer, or call
 * nabto_coap_server_discard_send if the buffer cannot grow: the next
 * event stays SEND until one of the two is done. A response or a Block1
 * Continue which does not fit is taken as sent and lost.
 */
uint8_t* nabto_coap_server_handle_send(struct nabto_coap_server_requests* requests, uint8_t* buffer, uint8_t* end);

/**
 * Drop the packet nabto_coap_server_handle_send2 would send next, as if
 * it had been sent and lost on the way. Use it when the packet cannot
 * be sent, e.g. no buffer could be allocated for it or it does not fit
 * the largest buffer there is. A response or notification which is a
 * CON is retransmitted when its timeout expires. An ACK, RST or error
 * response is not retransmitted by the server; a client which sent a
 * CON retransmits it and gets the ACK or error response then.
 */
void nabto_coap_server_discard_send(struct nabto_coap_server_requests* requests);
void nabto_coap_server_handle_timeout(struct nabto_coap_server_requests* requests);

bool nabto_coap_server_get_next_timeout(struct nabto_coap_server_requests* requests, uint32_t* nextTimeout);
int32_t nabto_coap_server_stamp_diff_now(struct nabto_coap_server_requests* requests, uint32_t stamp);
uint32_t nabto_coap_server_stamp_now(struct nabto_coap_server_requests* requests);


// get the connection the server wants to send data on.
void* nabto_coap_server_get_connection_send(struct nabto_coap_server_requests* requests);

#ifdef __cplusplus
} // extern "C"
#endif

#endif
