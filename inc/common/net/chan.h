/*
Copyright (C) 1997-2001 Id Software, Inc.

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#pragma once

#include "common/msg.h"
#include "common/net/net.h"
#include "common/sizebuf.h"

typedef enum {
    NETCHAN_OLD,
    NETCHAN_NEW
} netchan_type_t;

/* Q2PRO-X 1.5 — optional datagram-send adapter (Ping adaptation).
 *
 * The netchan builds a complete, final datagram in a stack buffer and then
 * hands it to exactly one dispatcher.  With no adapter installed that
 * dispatcher is the same inline NET_SendPacket() call the engine always
 * made, so the default path is byte-for-byte and cost-for-cost unchanged.
 *
 * With an adapter installed the netchan still owns sequencing, reliable
 * state and fragmentation; the adapter owns only WHEN the already-finished
 * bytes reach the socket.  It receives immutable metadata rather than
 * re-parsing the wire header, and it must COPY the payload before returning
 * because `data` points into the caller's stack frame.
 *
 * This seam is deliberately on the netchan and not on NET_SendPacket(), so
 * connectionless handshakes, status/browser probes, downloads and server
 * traffic can never be routed through it. */
typedef struct {
    netsrc_t        sock;
    const netadr_t *address;
    unsigned        outgoing_sequence;
    int             dup_index;      /* 0-based ordinal within this send      */
    int             dup_count;      /* total duplicates of this datagram     */
    bool            fragment;
    const void     *data;
    size_t          len;
} netchan_datagram_t;

typedef void (*netchan_send_fn_t)(const netchan_datagram_t *dg, void *user);

typedef struct {
    netchan_type_t  type;
    int         protocol;
    unsigned    maxpacketlen;

    netsrc_t    sock;

    unsigned    dropped;            // between last packet and previous
    unsigned    total_dropped;      // for statistics
    unsigned    total_received;

    unsigned    last_received;      // for timeouts
    unsigned    last_sent;          // for retransmits

    int         qport;              // qport value to write when transmitting
    netadr_t    remote_address;

    sizebuf_t   message;            // writing buffer for reliable data

    bool        reliable_ack_pending;   // set to true each time reliable is received
    bool        fragment_pending;

    // sequencing variables
    unsigned    incoming_sequence;
    unsigned    incoming_acknowledged;
    unsigned    outgoing_sequence;

    bool        incoming_reliable_acknowledged; // single bit
    bool        incoming_reliable_sequence;     // single bit, maintained local
    bool        reliable_sequence;          // single bit
    unsigned    last_reliable_sequence;     // sequence number of last send
    unsigned    fragment_sequence;

    // message is copied to this buffer when it is first transferred
    unsigned    reliable_length;
    byte        *reliable_buf;      // unacked reliable message

    sizebuf_t   fragment_in;
    sizebuf_t   fragment_out;

    /* Optional final-datagram dispatch adapter; NULL = direct send.
     * Netchan_Close() memsets the channel, so an adapter can never outlive
     * the connection it was installed on. */
    netchan_send_fn_t   send_adapter;
    void               *send_adapter_user;
} netchan_t;

extern cvar_t       *net_qport;
extern cvar_t       *net_maxmsglen;
extern cvar_t       *net_chantype;

void Netchan_Init(void);
void Netchan_OutOfBand(netsrc_t sock, const netadr_t *adr,
                       const char *format, ...) q_printf(3, 4);
void Netchan_Setup(netchan_t *chan, netsrc_t sock, netchan_type_t type,
                   const netadr_t *adr, int qport, size_t maxpacketlen, int protocol);
int Netchan_Transmit(netchan_t *chan, size_t length, const void *data, int numpackets);
int Netchan_TransmitNextFragment(netchan_t *chan);
bool Netchan_Process(netchan_t *chan);
bool Netchan_ShouldUpdate(const netchan_t *chan);
void Netchan_Close(netchan_t *chan);

/* Install / remove the optional datagram adapter.  Passing NULL restores the
 * direct inline send path. */
void Netchan_SetSendAdapter(netchan_t *chan, netchan_send_fn_t fn, void *user);

static inline bool Netchan_SeqTooBig(const netchan_t *chan)
{
    return chan->outgoing_sequence >= BIT(31 - chan->type) - 256;
}

#define OOB_PRINT(sock, addr, data) \
    NET_SendPacket(sock, CONST_STR_LEN("\xff\xff\xff\xff" data), addr)
