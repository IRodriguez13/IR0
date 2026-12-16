/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025 Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: icmp.c
 * Description: ICMP (Internet Control Message Protocol) implementation
 */

#include "icmp.h"
#include "ip.h"
#include "net_internal.h"
#include <ir0/sock_icmp.h>
#include <ir0/kmem.h>
#include <ir0/ktm/klog.h>
#include <ir0/clock.h>
#include <string.h>
#include <ir0/spinlock.h>

/* ICMP Protocol registration */
static struct net_protocol icmp_proto;

/**
 * icmp_checksum - Calculate ICMP packet checksum (RFC 792)
 *
 * ICMP uses the same Internet checksum algorithm as IP (RFC 1071). The checksum
 * covers the entire ICMP message (header + payload). This provides error detection
 * for ICMP packets, which are used for network diagnostics and error reporting.
 *
 * The algorithm is identical to ip_checksum(): sum all 16-bit words, fold to
 * 16 bits, take one's complement. See ip_checksum() for detailed explanation.
 *
 * @data: Pointer to ICMP packet data (header + payload)
 * @len: Length of ICMP packet in bytes
 * @return: 16-bit checksum in network byte order
 */
static uint16_t icmp_checksum(const void *data, size_t len)
{
    const uint16_t *words = (const uint16_t *)data;
    uint32_t sum = 0;
    size_t i;

    /* Sum all 16-bit words */
    for (i = 0; i < len / 2; i++)
    {
        sum += ntohs(words[i]);
    }

    /* Handle odd byte */
    if (len & 1)
    {
        sum += ((uint8_t *)data)[len - 1] << 8;
    }

    /* Fold 32-bit sum to 16 bits */
    while (sum >> 16)
    {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }

    /* Return one's complement */
    return htons(~sum);
}

/**
 * icmp_receive_handler - Process incoming ICMP packets
 *
 * ICMP (Internet Control Message Protocol) is used for error reporting and
 * network diagnostics. Common ICMP message types include:
 *
 *   - Echo Request/Reply: Network connectivity testing
 *   - Destination Unreachable: Routing errors, host unreachable
 *   - Time Exceeded: TTL expired (traceroute uses this)
 *
 * This function validates incoming ICMP packets and dispatches them to
 * appropriate handlers based on message type. Currently, we handle Echo
 * Request (respond with Echo Reply) and log other message types.
 *
 * @dev: Network device that received the packet
 * @data: Pointer to ICMP packet (after IP header)
 * @len: Length of ICMP packet
 * @priv: Private data (unused, provided for protocol handler signature compatibility)
 */
static void icmp_receive_handler(struct net_device *dev, const void *data,
                                 size_t len, void *priv)
{
    const struct ip_rx_context *rx_ctx = (const struct ip_rx_context *)priv;
    ip4_addr_t src_ip = rx_ctx ? rx_ctx->src_addr : 0;
    uint8_t rx_ttl = rx_ctx ? rx_ctx->ttl : 0;

    if (len < sizeof(struct icmp_header))
    {
        klog_warn("ICMP", "Packet too short");
        return;
    }

    const struct icmp_header *icmp = (const struct icmp_header *)data;

    /* Verify ICMP checksum to detect corruption. We temporarily zero the
     * checksum field, recalculate, then restore. If the received checksum
     * matches our calculation, the packet is valid. If not, we drop it.
     */
    uint16_t received_checksum = icmp->checksum;
    uint8_t *icmp_scratch = kmalloc(len);
    uint16_t calculated_checksum;

    if (!icmp_scratch)
    {
        klog_warn("ICMP", "No memory to verify checksum");
        return;
    }
    memcpy(icmp_scratch, data, len);
    ((struct icmp_header *)icmp_scratch)->checksum = 0;
    calculated_checksum = icmp_checksum(icmp_scratch, len);
    kfree(icmp_scratch);

    if (received_checksum != calculated_checksum)
    {
        klog_warn("ICMP", "Checksum mismatch");
        return;
    }

    /* Extract message type and code. The type identifies the ICMP message
     * category (Echo Request, Destination Unreachable, etc.). The code
     * provides additional detail within that category (e.g., different
     * reasons for "destination unreachable").
     */
    uint8_t type = icmp->type;
    uint8_t code = icmp->code;

    klog_info_fmt("ICMP", "Received ICMP packet: type=%d, code=%d",
                  (int)type, (int)code);

    /*
     * Deliver to SOCK_RAW IPPROTO_ICMP sockets (raw(7)). Skip echo
     * requests: the kernel auto-replies and userspace did not send them.
     */
    if (type != ICMP_TYPE_ECHO_REQUEST)
        sock_icmp_rx_deliver((uint32_t)src_ip,
                             (uint32_t)(rx_ctx ? rx_ctx->dest_addr : 0),
                             rx_ttl, data, len);

    switch (type)
    {
        case ICMP_TYPE_ECHO_REQUEST:
        {
            /* Echo Request: respond with Echo Reply (RFC 792). We copy the
             * entire packet (including
             * any payload data), change the type to Echo Reply, recalculate
             * the checksum, and send it back to the source.
             */
            klog_info("ICMP", "Echo Request received, sending Echo Reply");

            /* Allocate buffer for reply. We use the same length as the request
             * to preserve any payload data (RFC 792: the reply returns the
             * request's data unchanged, often a timestamp for the RTT).
             */
            size_t reply_len = len;
            if (reply_len > 1500)
                reply_len = 1500;
            uint8_t *reply = kmalloc(reply_len);
            if (!reply)
            {
                klog_error("ICMP", "Failed to allocate memory for ICMP reply");
                return;
            }

            /* Copy original packet: header and payload. We'll modify the header
             * fields (type, code, checksum) but preserve the rest, including
             * the echo identifier and sequence number, which the requester uses
             * to match replies to requests.
             */
            memcpy(reply, data, reply_len);

            struct icmp_header *reply_icmp = (struct icmp_header *)reply;

            /* Modify header for Echo Reply. Type changes from ECHO_REQUEST (8)
             * to ECHO_REPLY (0). Code is always 0 for echo messages. We zero
             * the checksum before recalculating (checksum field must be 0 during
             * calculation).
             */
            reply_icmp->type = ICMP_TYPE_ECHO_REPLY;
            reply_icmp->code = 0;
            reply_icmp->checksum = 0;

            /* Recalculate checksum. Since we changed the type field, the checksum
             * must be recalculated. The payload and other fields remain unchanged.
             */
            reply_icmp->checksum = icmp_checksum(reply, reply_len);

            if (src_ip == 0)
            {
                klog_warn("ICMP", "Cannot send Echo Reply: source IP not available");
                kfree(reply);
                return;
            }

            /* Send reply via IP layer */
            int ret = ip_send(dev, src_ip, IPPROTO_ICMP, reply, reply_len);
            if (ret != 0)
            {
                klog_error("ICMP", "Failed to send ICMP Echo Reply");
            }
            else
            {
                klog_info("ICMP", "ICMP Echo Reply sent");
            }

            kfree(reply);
            break;
        }

        case ICMP_TYPE_ECHO_REPLY:
            /* For the raw sockets above, where requests come from. */
            break;

        case ICMP_TYPE_DEST_UNREACH:
        {
            /* Destination Unreachable: indicates a routing or delivery problem.
             * Common codes include:
             *   0: Network unreachable (no route to network)
             *   1: Host unreachable (host not on network)
             *   3: Port unreachable (UDP/TCP port not open)
             *
             * This is useful for network diagnostics. A full implementation might
             * trigger retransmission in upper-layer protocols or notify the
             * application that initiated the failed connection.
             */
            klog_warn_fmt("ICMP", "Destination Unreachable: code=%d", (int)code);
            break;
        }

        case ICMP_TYPE_TIME_EXCEEDED:
        {
            /* Time Exceeded: TTL (Time To Live) expired during routing. This
             * happens when a packet's TTL reaches zero before reaching its
             * destination, often due to routing loops or the destination being
             * too many hops away. The traceroute utility uses this message type
             * to discover the path packets take through the network.
             */
            klog_warn_fmt("ICMP", "Time Exceeded: code=%d", (int)code);
            break;
        }

        default:
        {
            /* Unhandled ICMP message type. ICMP has many message types we don't
             * implement (Redirect, Parameter Problem, Timestamp, etc.). For
             * now, we just log them. A full implementation might handle more
             * types for better network diagnostics and error reporting.
             */
            klog_info_fmt("ICMP", "Unhandled ICMP message type: %d", (int)type);
            break;
        }
    }
}

/**
 * icmp_init - Initialize ICMP protocol
 * @return: 0 on success, -1 on error
 */
int icmp_init(void)
{
    klog_info("ICMP", "Initializing ICMP protocol");

    /* Register ICMP protocol handler */
    memset(&icmp_proto, 0, sizeof(icmp_proto));
    icmp_proto.name = "ICMP";
    icmp_proto.ethertype = 0;  /* ICMP doesn't have an EtherType */
    icmp_proto.ipproto = IPPROTO_ICMP;
    icmp_proto.handler = icmp_receive_handler;
    icmp_proto.priv = NULL;

    if (net_register_protocol(&icmp_proto) != 0)
    {
        klog_error("ICMP", "Failed to register ICMP protocol");
        return -1;
    }

    klog_info("ICMP", "ICMP protocol initialized");
    return 0;
}
