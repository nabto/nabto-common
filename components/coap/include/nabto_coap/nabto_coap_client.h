#ifndef _NABTO_COAP_CLIENT_H_
#define _NABTO_COAP_CLIENT_H_

#include "stdint.h"
#include "stdbool.h"
#include "nabto_coap.h"

#include <nn/allocator.h>

#ifdef __cplusplus
extern "C" {
#endif

enum nabto_coap_client_next_event {
    // handle a callback
    NABTO_COAP_CLIENT_NEXT_EVENT_CALLBACK,
    // Ready to send the next packet
    NABTO_COAP_CLIENT_NEXT_EVENT_SEND,
    // Wait for a timeout.  We assume it does not make sense to wait
    // if we are sending a packet.
    NABTO_COAP_CLIENT_NEXT_EVENT_WAIT,
    // nothing to do
    NABTO_COAP_CLIENT_NEXT_EVENT_NOTHING
};

enum nabto_coap_client_status {
    NABTO_COAP_CLIENT_STATUS_OK,
    NABTO_COAP_CLIENT_STATUS_DECODE_ERROR,
    NABTO_COAP_CLIENT_STATUS_TIMEOUT,
    NABTO_COAP_CLIENT_STATUS_IN_PROGRESS,
    NABTO_COAP_CLIENT_STATUS_STOPPED,
    NABTO_COAP_CLIENT_STATUS_OBSERVE_NOTIFICATION,
    // The peer rejected the request or the response with a RST.
    NABTO_COAP_CLIENT_STATUS_RESET,
    // The response body is larger than the limit set with
    // nabto_coap_client_limit_response_size.
    NABTO_COAP_CLIENT_STATUS_RESPONSE_TOO_LARGE
};


struct nabto_coap_client_settings {
    uint32_t ackTimeoutMilliseconds;
    uint8_t maxRetransmits;
    size_t maxResponsePayload; // max reassembled response body
};

struct nabto_coap_client_response;
struct nabto_coap_client_request;

// Called when a response to a request is ready and the request can be freed.
typedef void (*nabto_coap_client_request_end_handler)(struct nabto_coap_client_request* request, void* userData);

struct nabto_coap_client {
    struct nabto_coap_client_settings settings;
    struct nn_allocator allocator;
    // list of requests in the client
    struct nabto_coap_client_request* requestsSentinel;
    uint16_t messageIdCounter;
    uint64_t tokenCounter;

    // Notify the implementer that an event has happened.
    nabto_coap_notify_event notifyEvent;

    // Userdata from the implementer.
    void* userData;

    bool needSendRst;
    uint16_t messageIdRst;
    void* connectionRst;

    bool needSendAck;
    uint16_t messageIdAck;
    void* connectionAck;
};


/****************************************
 * called from clients using the module *
 ****************************************/
/**
 * Create a new coap request.
 *
 * @param path is encoded as null terminated strings
 * e.g. /string1/string2/string3 => const char** pathSegments =
 * {"string1", "string2", "string3"}; since these path segments is
 * likely to be in the flash they are required to be kept alive by the
 * caller until the request is freed.
 */
struct nabto_coap_client_request* nabto_coap_client_request_new(struct nabto_coap_client* client, nabto_coap_method method, size_t pathSegmentsLength, const char** pathSegments, nabto_coap_client_request_end_handler endHandler, void* endHandlerUserData, void* connection);

/**
 * Send the coap request, meaning we are finished with building the request
 */
void nabto_coap_client_request_send(struct nabto_coap_client_request* request);

/**
 * Cancel a sent request.
 */
void nabto_coap_client_request_cancel(struct nabto_coap_client_request* request);

/**
 * free a request
 */
void nabto_coap_client_request_free(struct nabto_coap_client_request* request);

/**
 * set the content format of the request body
 */
void nabto_coap_client_request_set_content_format(struct nabto_coap_client_request* request, uint16_t format);

nabto_coap_error nabto_coap_client_request_set_payload(struct nabto_coap_client_request* request, void* payload, size_t payloadLength);

void nabto_coap_client_request_set_nonconfirmable(struct nabto_coap_client_request* request);

/**
 * Sets the timeout for the server to provide a response within
 */
void nabto_coap_client_request_set_timeout(struct nabto_coap_client_request* request, uint32_t timeout);

/**
 * Remove a connection if it has been closed
 */
void nabto_coap_client_remove_connection(struct nabto_coap_client* client, void *connection);

/**
 * set the expeched content format of the response body.
 * this can be called several times.
 */
//void nabto_coap_client_request_accept(struct nabto_coap_client_request* request, uint16_t format);

/**
 * Mark a request as an observe registration (Observe=0).
 * The endHandler will be called for each notification, not just the first response.
 * Must be called before nabto_coap_client_request_send().
 */
void nabto_coap_client_request_observe(struct nabto_coap_client_request* request);

/**
 * Deregister an active observation (sends Observe=1).
 * The endHandler will be called one final time with status OK.
 */
void nabto_coap_client_request_observe_deregister(struct nabto_coap_client_request* request);

/**
 * Get the observe sequence number from a notification response.
 * Returns true if the response carries an Observe option.
 */
bool nabto_coap_client_response_get_observe(struct nabto_coap_client_response* response, uint32_t* observe);

/**
 * Return status of a request
 *
 * @return
 *   NABTO_COAP_CLIENT_STATUS_OK           if ok.
 *   NABTO_COAP_CLIENT_STATUS_TIMEOUT      if request has timedout.
 *   NABTO_COAP_CLIENT_STATUS_IN_PROGRESS  if request is in progress.
 *   NABTO_COAP_CLIENT_STATUS_RESET        if the peer answered with a RST.
 *   NABTO_COAP_CLIENT_STATUS_RESPONSE_TOO_LARGE if the response body is
 *                                         larger than the response limit.
 */
enum nabto_coap_client_status nabto_coap_client_request_get_status(struct nabto_coap_client_request* request);

struct nabto_coap_client_response* nabto_coap_client_request_get_response(struct nabto_coap_client_request* request);

uint16_t nabto_coap_client_response_get_code(struct nabto_coap_client_response* response);
bool nabto_coap_client_response_get_content_format(struct nabto_coap_client_response* response, uint16_t* contentFormat);
bool nabto_coap_client_response_get_payload(struct nabto_coap_client_response* response, const uint8_t** payload, size_t* payloadLength);


/*****************************************
 * called from the module implementation *
 *****************************************/

nabto_coap_error nabto_coap_client_init(struct nabto_coap_client* client, struct nn_allocator* allocator, nabto_coap_notify_event notifyEvent, void* userData);

void nabto_coap_client_destroy(struct nabto_coap_client* client);

/**
 * Stop the client, finish all outstanding handlers.
 *
 * All outstanding request will be freed by the requestor.
 */
void nabto_coap_client_stop(struct nabto_coap_client* client);

/**
 * Limit the size of a response body. A response whose body,
 * reassembled from Block2 blocks or sent in one packet, would exceed
 * the limit is dropped and reported as a decode error. Unlimited by
 * default.
 */
void nabto_coap_client_limit_response_size(struct nabto_coap_client* client, size_t limit);

enum nabto_coap_client_next_event nabto_coap_client_get_next_event(struct nabto_coap_client* client, uint32_t now);

void nabto_coap_client_handle_timeout(struct nabto_coap_client* client, uint32_t now);
void nabto_coap_client_handle_callback(struct nabto_coap_client* client);
/**
 * Write the next packet to send into [buffer, end).
 *
 * @param connection  Set to the connection to send the packet to on
 *   NABTO_COAP_ERROR_OK.
 * @param packetEnd  Set to the end of the packet on NABTO_COAP_ERROR_OK,
 *   the packet is (*packetEnd - buffer) bytes long. NULL otherwise.
 * @return NABTO_COAP_ERROR_OK  The packet is written.
 *   NABTO_COAP_ERROR_NO_PACKET  There is nothing to send.
 *   NABTO_COAP_ERROR_BUFFER_TOO_SMALL  The packet does not fit. It is
 *     kept: call again with a larger buffer, or drop it with
 *     nabto_coap_client_discard_packet. Until one of the two is done,
 *     nabto_coap_client_get_next_event returns
 *     NABTO_COAP_CLIENT_NEXT_EVENT_SEND for it.
 */
nabto_coap_error nabto_coap_client_create_packet2(struct nabto_coap_client* client, uint32_t stamp, uint8_t* buffer, uint8_t* end, void** connection, uint8_t** packetEnd);

/**
 * Drop the packet nabto_coap_client_create_packet2 would write next, as
 * if it had been sent and lost on the way. Use it when the packet cannot
 * be sent, e.g. no buffer could be allocated for it or it does not fit
 * the largest buffer there is. A request is retransmitted when its ACK
 * timeout expires if it is a CON, and ends with a timeout if no response
 * comes. An ACK or RST is not retransmitted; a server which
 * retransmits its CON is answered again, with an RST if the request has
 * ended meanwhile.
 */
void nabto_coap_client_discard_packet(struct nabto_coap_client* client, uint32_t stamp);

/**
 * @deprecated Use nabto_coap_client_create_packet2, which tells a packet
 * which does not fit from no packet and keeps it.
 *
 * @return The end of the packet written to the buffer, or NULL if there
 *   is no packet or it does not fit. A packet which does not fit is
 *   dropped: an ACK or RST is lost and a request ends with
 *   NABTO_COAP_CLIENT_STATUS_DECODE_ERROR.
 */
uint8_t* nabto_coap_client_create_packet(struct nabto_coap_client* client, uint32_t stamp, uint8_t* packet, uint8_t* end, void** connection);
void nabto_coap_client_packet_sent(struct nabto_coap_client* client);

uint32_t nabto_coap_client_get_next_timeout(struct nabto_coap_client* client, uint32_t now);

enum nabto_coap_client_status nabto_coap_client_handle_packet(struct nabto_coap_client* client, uint32_t now, const uint8_t* packet, size_t packetSize, void* connection);

#ifdef __cplusplus
}
#endif

#endif
