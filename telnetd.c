//
// telnetd.c - lwIP "raw" telnet daemon
//
// v2.7 / 2026-11-15 / Io Engineering / Terje
//

/*

Copyright (c) 2018-2026, Terje Io
All rights reserved.

Redistribution and use in source and binary forms, with or without modification,
are permitted provided that the following conditions are met:

* Redistributions of source code must retain the above copyright notice, this
list of conditions and the following disclaimer.

* Redistributions in binary form must reproduce the above copyright notice, this
list of conditions and the following disclaimer in the documentation and/or
other materials provided with the distribution.

* Neither the name of the copyright holder nor the names of its contributors may
be used to endorse or promote products derived from this software without
specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

*/

#include "driver.h"

#if TELNET_ENABLE

#include <assert.h>
#include <string.h>

#include "telnetd.h"
#include "networking.h"
#include "grbl/protocol.h"

#ifndef TELNETD_TCP_PRIO
#define TELNETD_TCP_PRIO TCP_PRIO_MIN
#endif

#ifndef TELNETD_POLL_INTERVAL
#define TELNETD_POLL_INTERVAL 2
#endif

typedef struct {
    struct pbuf *p;
    struct pbuf *q;
    uint_fast16_t len;
    void *payload;
} packet_chain_t;

typedef struct
{
    const io_stream_t *stream;
    uint32_t timeout;
    uint32_t timeoutMax;
    struct altcp_pcb *pcb;
    packet_chain_t packet;
    stream_rx_buffer_t rxbuf;
    stream_tx_buffer_t txbuf;
    TickType_t lastSendTime;
    err_t lastErr;
    uint8_t errorCount;
    bool init_ok;
} sessiondata_t;

PROGMEM static const sessiondata_t defaultSettings =
{
    .timeout = 0,
    .timeoutMax = SOCKET_TIMEOUT,
    .pcb = NULL,
    .packet = {0},
    .rxbuf = {0},
    .txbuf = {0},
    .lastSendTime = 0,
    .errorCount = 0,
    .lastErr = ERR_OK
};

static on_network_event_ptr on_network_event;
static tcp_server_t telnet_server;
static sessiondata_t streamSession;
static SemaphoreHandle_t rx_mux;
static enqueue_realtime_command_ptr enqueue_realtime_command = protocol_enqueue_realtime_command;

static void telnet_stream_handler (sessiondata_t *session);

//
// streamGetC - returns -1 if no data available
//
static int32_t streamGetC (void)
{
    int32_t data;

    if(streamSession.rxbuf.tail == streamSession.rxbuf.head)
        return SERIAL_NO_DATA; // no data available else EOF

    data = streamSession.rxbuf.data[streamSession.rxbuf.tail];                          // Get next character
    streamSession.rxbuf.tail = BUFNEXT(streamSession.rxbuf.tail, streamSession.rxbuf);  // and update pointer

    return data;
}

static inline uint16_t streamRxCount (void)
{
    uint_fast16_t head = streamSession.rxbuf.head, tail = streamSession.rxbuf.tail;

    return BUFCOUNT(head, tail, RX_BUFFER_SIZE);
}

FLASHMEM static uint16_t streamRxFree (void)
{
    return (RX_BUFFER_SIZE - 1) - streamRxCount();
}

FLASHMEM static void streamRxFlush (void)
{
    streamSession.rxbuf.tail = streamSession.rxbuf.head;
}

ISR_CODE static void ISR_FUNC(streamRxCancel)(void)
{
    streamSession.rxbuf.data[streamSession.rxbuf.head] = ASCII_CAN;
    streamSession.rxbuf.tail = streamSession.rxbuf.head;
    streamSession.rxbuf.head = BUFNEXT(streamSession.rxbuf.head, streamSession.rxbuf);
}

ISR_CODE static bool ISR_FUNC(streamSuspendInput)(bool suspend)
{
    return stream_rx_suspend(&streamSession.rxbuf, suspend);
}

static bool streamRxPutC (char c)
{
    bool mpg, overflow = false;

    // discard input if MPG has taken over...
    if(!(mpg = hal.stream.state.is_mpg)) {
        if(xSemaphoreTake(rx_mux, portMAX_DELAY) == pdTRUE) {
            if(!enqueue_realtime_command(c)) {                              // If not a real time command attempt to buffer it
                uint_fast16_t next_head = BUFNEXT(streamSession.rxbuf.head, streamSession.rxbuf);
                if((overflow = next_head == streamSession.rxbuf.tail))      // If buffer full
                    streamSession.rxbuf.overflow = true;                    // flag overflow
                else {
                    streamSession.rxbuf.data[streamSession.rxbuf.head] = c; // Add data to buffer and
                    streamSession.rxbuf.head = next_head;                   // update pointer
                }
            }
            xSemaphoreGive(rx_mux);
        }
    }

    return mpg || !overflow;
}

static bool streamPutC (const uint8_t c)
{
    uint_fast16_t next_head = BUFNEXT(streamSession.txbuf.head, streamSession.txbuf);

    while(streamSession.txbuf.tail == next_head) {  // Buffer full, block until space is available...
        if(!hal.stream_blocking_callback())
            return false;
    }

    streamSession.txbuf.data[streamSession.txbuf.head] = c; // Add data to buffer
    streamSession.txbuf.head = next_head;                   // and update head pointer

    return true;
}

static void streamWriteS (const char *data)
{
    char c, *ptr = (char *)data;

    while((c = *ptr++) != '\0')
        streamPutC((uint8_t)c);
}

static void streamWrite (const uint8_t *data, uint16_t length)
{
    uint8_t *ptr = (uint8_t *)data;

    while(length--)
        streamPutC(*ptr++);
}

FLASHMEM static uint16_t streamTxCount (void) {

    uint_fast16_t head = streamSession.txbuf.head, tail = streamSession.txbuf.tail;

    return BUFCOUNT(head, tail, TX_BUFFER_SIZE);
}

static int16_t streamTxGetC (void)
{
    int16_t data;

    if(streamSession.txbuf.tail == streamSession.txbuf.head)
        return SERIAL_NO_DATA; // no data available else EOF

    data = streamSession.txbuf.data[streamSession.txbuf.tail];                          // Get next character
    streamSession.txbuf.tail = BUFNEXT(streamSession.txbuf.tail, streamSession.txbuf);  // and update pointer

    return data;
}

FLASHMEM static void streamTxFlush (void)
{
    streamSession.txbuf.tail = streamSession.txbuf.head;
}

FLASHMEM static bool streamEnqueueRtCommand (uint8_t c)
{
    return enqueue_realtime_command(c);
}

FLASHMEM static enqueue_realtime_command_ptr streamSetRtHandler (enqueue_realtime_command_ptr handler)
{
    enqueue_realtime_command_ptr prev = enqueue_realtime_command;

    if(handler)
        enqueue_realtime_command = handler;

    return prev;
}

FLASHMEM static void streamClose (sessiondata_t *session)
{
    streamRxFlush();
    streamTxFlush();

    // Switch I/O stream back to default
    if(session->stream) {
        stream_disconnect(session->stream);
        session->stream = NULL;
    }
}

//
// TCP handlers
//

FLASHMEM static void telnet_state_free (sessiondata_t *session)
{
    SYS_ARCH_DECL_PROTECT(lev);
    SYS_ARCH_PROTECT(lev);

    if(session->packet.p) {
        pbuf_free(session->packet.p);
        session->packet.p = NULL;
    }

    SYS_ARCH_UNPROTECT(lev);
}

FLASHMEM static void telnet_err (void *arg, err_t err)
{
    sessiondata_t *session = arg;

    telnet_state_free(session);

    telnet_server.link_lost = false;

    session->errorCount++;
    session->lastErr = err;
    session->pcb = NULL;
    session->timeout = 0;
    session->lastSendTime = 0;

    streamClose(session);
}

FLASHMEM static err_t telnet_poll (void *arg, struct altcp_pcb *pcb)
{
    sessiondata_t *session = arg;

    if(!session)
        altcp_close(pcb);
    else {
        session->timeout++;
        if(session->timeoutMax && session->timeout > session->timeoutMax)
            altcp_abort(pcb);
    }

    return ERR_OK;
}

FLASHMEM static void telnet_close_conn (sessiondata_t *session, struct altcp_pcb *pcb)
{
    telnet_state_free(session);

    altcp_arg(pcb, NULL);
    altcp_recv(pcb, NULL);
    altcp_sent(pcb, NULL);
    altcp_err(pcb, NULL);
    altcp_poll(pcb, NULL, 1);

    if(altcp_close(pcb) != ERR_OK)
        altcp_poll(pcb, telnet_poll, TELNETD_POLL_INTERVAL);

    session->pcb = NULL;

    // Switch I/O stream back to default
    streamClose(session);
}

//
// Queue incoming packet for processing
//
FLASHMEM static err_t telnet_recv (void *arg, struct altcp_pcb *pcb, struct pbuf *p, err_t err)
{
    sessiondata_t *session = arg;

    if(err != ERR_OK || p == NULL || session == NULL) {

        if (p != NULL) {
            altcp_recved(pcb, p->tot_len);
            pbuf_free(p);
        }

        telnet_close_conn(session, pcb);

    } else if(session->packet.p == NULL) {

        struct pbuf *q = p;
        uint8_t *payload = q->payload;
        uint_fast16_t len = q->len, taken = 0;

        while(q) {

            if(!session->init_ok) {
                session->init_ok = true;
                // Strip Telnet negotiation commands
                while(*payload == 255 && len >= 3 && *(payload + 1) > 250 ) {
                    payload +=3;
                    taken += 3;
                    len -=3;
                }
                if(len == 0 && (q = q->next)) {
                    len = q->len;
                    payload = q->payload;
                }
                if(len == 0)
                    break;
            }

            if(!streamRxPutC(*payload++)) {
                payload--;
                break;
            }

            len--;
            taken++;
            if(len == 0 && (q = q->next)) {
                len = q->len;
                payload = q->payload;
            }
        }

        if(taken)
            altcp_recved(session->pcb, taken);

        if(q == NULL) {
            pbuf_free(p);
            session->packet.p = NULL;
            telnet_stream_handler(session);
        } else {
            session->packet.p = p;
            session->packet.q = q;
            session->packet.len = q->len - (payload - (uint8_t *)q->payload);
            session->packet.payload = payload;
        }
    }

    return ERR_OK;
}

FLASHMEM static err_t telnet_sent (void *arg, struct altcp_pcb *pcb, u16_t ui16len)
{
    sessiondata_t *session = arg;

    session->timeout = 0;

    telnet_stream_handler(session);

    return ERR_OK;
}

FLASHMEM static err_t telnet_accept (void *arg, struct altcp_pcb *pcb, err_t err)
{
    PROGMEM static const io_stream_t telnet_stream = {
        .type = StreamType_Telnet,
        .is_connected = stream_connected,
        .read = streamGetC,
        .write = streamWriteS,
        .write_n = streamWrite,
        .write_char = streamPutC,
        .enqueue_rt_command = streamEnqueueRtCommand,
        .get_rx_buffer_free = streamRxFree,
        .get_tx_buffer_count = streamTxCount,
        .reset_write_buffer = streamTxFlush,
        .reset_read_buffer = streamRxFlush,
        .cancel_read_buffer = streamRxCancel,
        .suspend_read = streamSuspendInput,
        .set_enqueue_rt_handler = streamSetRtHandler
    };

    if((err != ERR_OK) || (pcb == NULL))
        return ERR_VAL;

    sessiondata_t *session = arg;

    if(session->pcb)
        return ERR_CONN; // Busy, refuse connection

    if(telnet_server.link_lost) {
        // Link was previously lost, abort current connection

        altcp_abort(session->pcb);

        telnet_state_free(session);

        telnet_server.link_lost = false;

        return ERR_ABRT;
    }

    streamClose(session);

    memcpy(session, &defaultSettings, sizeof(sessiondata_t));

    session->pcb = pcb;

    altcp_setprio(pcb, TELNETD_TCP_PRIO);
    altcp_recv(pcb, telnet_recv);
    altcp_err(pcb, telnet_err);
    altcp_poll(pcb, telnet_poll, TELNETD_POLL_INTERVAL);
    altcp_sent(pcb, telnet_sent);
    altcp_arg(pcb, &streamSession);
#if LWIP_TCP_KEEPALIVE
//??    pcb->keep_idle = pcb->keep_intvl = 3000;
    altcp_keepalive_enable(pcb, 0, 0, 0);
#endif

    // Switch I/O stream to Telnet connection
    if(stream_connect(&telnet_stream))
        session->stream = &telnet_stream;
    // else abort connection?

    return ERR_OK;
}

FLASHMEM void telnet_stream_handler (sessiondata_t *session)
{
    static uint_fast16_t tx_len = 0;
    static uint8_t txbuf[TX_BUFFER_SIZE];

    uint_fast16_t len;

    if(session->pcb == NULL)
        return;

#if LWIP_TCP_KEEPALIVE
    if(altcp_is_dead(session->pcb)) {
        telnet_close_conn(session, session->pcb);
        return;
    }
#endif

    // 1. Process pending input packet

    if(session->packet.p) {

        struct pbuf *q = session->packet.q;
        uint8_t *payload = session->packet.payload;
        uint_fast16_t taken = 0;

        len = session->packet.len;

        while(q) {

            if(!streamRxPutC(*payload++)) {
                payload--;
                break;
            }

            len--;
            taken++;
            if(len == 0 && (q = q->next)) {
                len = q->len;
                payload = q->payload;
            }
        }

        if(taken)
            altcp_recved(session->pcb, taken);

        if(q == NULL) {
            pbuf_free(session->packet.p);
            session->packet.p = NULL;
        } else {
            session->packet.q = q;
            session->packet.len = q->len - (payload - (uint8_t *)q->payload);
            session->packet.payload = payload;
        }
    }

    // 2. Process output stream

    if(tx_len == 0 && (len = streamTxCount())) {

        int16_t c;

        while(len) {
            if((c = (uint8_t)streamTxGetC()) == SERIAL_NO_DATA)
                break;
            txbuf[tx_len++] = (uint8_t)c;
            len--;
        }
    }

    if(tx_len) {

        err_t err;

        len = tx_len;

        do {
            if((err = altcp_write(session->pcb, txbuf, (u16_t)len, TCP_WRITE_FLAG_COPY)) == ERR_MEM)
                len = altcp_sndqueuelen(session->pcb) >= TCP_SND_QUEUELEN ? 1 : len / 2;
        } while(err == ERR_MEM && len > 1);

        if(err == ERR_OK) {
            if(tx_len != len)
                memmove(txbuf, &txbuf[len + 1], tx_len - len);
            tx_len -= len;
            altcp_output(session->pcb);
            session->lastSendTime = xTaskGetTickCount();
        }
    }
}

FLASHMEM void telnetd_poll (void)
{
    static bool in_poll = false;

    if(in_poll)
        return;  // Prevent reentrancy from stream_tx_blocking callback

    in_poll = true;
    telnet_stream_handler(&streamSession);
    in_poll = false;
}

FLASHMEM void telnetd_close_connections (void)
{
    streamClose(&streamSession);
}

FLASHMEM void telnetd_stop (void)
{
    if(telnet_server.pcb != NULL) {

        if(streamSession.pcb != NULL) {

            altcp_arg(streamSession.pcb, NULL);
            altcp_recv(streamSession.pcb, NULL);
            altcp_sent(streamSession.pcb, NULL);
            altcp_err(streamSession.pcb, NULL);
            altcp_poll(streamSession.pcb, NULL, 1);

            altcp_abort(streamSession.pcb);

            // Switch grbl I/O stream back to default
            streamClose(&streamSession);
        }

        telnet_state_free(&streamSession);

        altcp_close(telnet_server.pcb);

        telnet_server.pcb = NULL;
    }
}

FLASHMEM static void onNetworkEvent (const char *interface, network_status_t status)
{
    if((telnet_server.link_lost = !status.flags.link_up) && streamSession.pcb)
        telnet_close_conn(&streamSession, streamSession.pcb);

    on_network_event(interface, status);
}

FLASHMEM static err_t telnetd_init_pcb (struct altcp_pcb *pcb, u16_t port)
{
    err_t err = ERR_USE;

    telnet_server.port = port;

    if(pcb && (err = altcp_bind(pcb, IP_ANY_TYPE, port)) == ERR_OK) {

        on_network_event = networking.event;
        networking.event = onNetworkEvent;

        telnet_server.pcb = altcp_listen(pcb);

        altcp_arg(telnet_server.pcb, &streamSession);
        altcp_accept(telnet_server.pcb, telnet_accept);
    }

    return err;
}

FLASHMEM bool telnetd_init (uint16_t port)
{
    err_t err = ERR_VAL;

    if((rx_mux = xSemaphoreCreateMutex())) {
        struct altcp_pcb *pcb = altcp_tcp_new_ip_type(IPADDR_TYPE_ANY);
        err = telnetd_init_pcb(pcb, port);
    }

    return err == ERR_OK;
}

#if TELNET_ENABLE_TELNETS

FLASHMEM bool telnetd_inits (struct altcp_tls_config *conf, uint16_t port)
{
    err_t err = ERR_VAL;
#if LWIP_ALTCP_TLS
    struct altcp_pcb *pcb_tls = altcp_tls_new(conf, IPADDR_TYPE_ANY);
    LWIP_ASSERT("telnetd_inits: altcp_tls_new failed", pcb_tls != NULL);
    err = telnetd_init_pcb(pcb_tls, port);
#else /* LWIP_ALTCP_TLS */
    LWIP_UNUSED_ARG(conf);
#endif /* LWIP_ALTCP_TLS */

    return err == ERR_OK;
}

#endif //  TELNET_ENABLE_TELNETS

#endif

