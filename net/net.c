/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025 Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: net.c
 * Description: Networking abstraction layer core implementation.
 *
 * This module implements the core networking abstraction layer that bridges
 * hardware network drivers (Layer 2 - Data Link) with network protocols
 * (Layer 3+ - Network and above). The design follows a layered architecture:
 *
 *   Layer 1 (Physical): NIC drivers behind <ir0/netdevice.h> (net/dev.c)
 *   Layer 2 (Data Link): Ethernet frames, MAC addressing
 *   Layer 3 (Network): IP protocol (IPv4)
 *   Layer 4+ (Transport/Application): ICMP, UDP
 *
 * The abstraction provides:
 * - Protocol registration: Protocols (ARP, IP, ICMP) register handlers
 * - Frame encapsulation and demultiplexing live in net/core.rs (Rust)
 * - net_deliver(): the C protocols of each EtherType, until they move too
 *
 * The key design is polymorphism: drivers implement struct net_device_ops,
 * and protocols register handlers that get called when frames arrive. This
 * allows adding new drivers or protocols without modifying existing code.
 */

#include "arp.h"
#include "ip.h"
#include "icmp.h"
#include "udp.h"
#include "tcp.h"
#include "dhcp.h"
#include "net_internal.h"
#include <ir0/cmdline.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/net.h>
#include <ir0/netdevice.h>
#include <ir0/kmem.h>
#include <ir0/klog.h>
#include <ir0/process.h>
#include <string.h>

/* Registered protocol handlers. Protocols register themselves when their
 * init() functions run during init_net_stack(). Devices live in net/dev.c.
 */
static struct net_protocol *protocols = NULL;




/* --- Protocol Registration System --- */

/**
 * net_register_protocol - Register a protocol handler for incoming frames
 *
 * Protocol implementations (ARP, IP, etc.) call this during initialization to
 * register their receive handler. When frames arrive with a matching EtherType
 * or IP protocol number, the handler will be called.
 *
 * Protocols can register for either:
 *   - Layer 2 (EtherType): ARP, IP register via ethertype field
 *   - Layer 3+ (IP protocol): ICMP and UDP register via ipproto field
 *
 * The protocol structure must persist for the lifetime of the protocol. This
 * function is idempotent: registering the same protocol twice is a no-op.
 *
 * @proto: Protocol registration structure (must persist)
 * @return: 0 on success, -1 on error
 */
int net_register_protocol(struct net_protocol *proto)
{
    if (!proto || !proto->name || !proto->handler)
        return -1;

    /* Check if already registered */
    struct net_protocol *curr = protocols;
    while (curr)
    {
        if (curr == proto)
        {
            klog_info_fmt("NET", "Protocol already registered: %s",
                          proto->name ? proto->name : "(null)");
            return 0;
        }
        curr = curr->next;
    }

    /* Add to protocol list */
    proto->next = protocols;
    protocols = proto;

    if (proto->ethertype != 0 && proto->ipproto != 0)
        klog_info_fmt("NET",
                      "Registered protocol: %s (EtherType: 0x%x) (IP Proto: 0x%x)",
                      proto->name, (unsigned)proto->ethertype,
                      (unsigned)proto->ipproto);
    else if (proto->ethertype != 0)
        klog_info_fmt("NET", "Registered protocol: %s (EtherType: 0x%x)",
                      proto->name, (unsigned)proto->ethertype);
    else if (proto->ipproto != 0)
        klog_info_fmt("NET", "Registered protocol: %s (IP Proto: 0x%x)",
                      proto->name, (unsigned)proto->ipproto);
    else
        klog_info_fmt("NET", "Registered protocol: %s", proto->name);

    return 0;
}

/**
 * net_find_protocol_by_ethertype - Find protocol handler by EtherType (Layer 2)
 *
 * This function searches the registered protocols list for a handler matching
 * the given EtherType. Used by net_deliver() to route incoming Ethernet frames
 * to the correct protocol handler. EtherTypes identify Layer 2 protocols like
 * ARP (0x0806) and IP (0x0800).
 *
 * Time complexity: O(n) where n is number of registered protocols. This is
 * acceptable since protocol registration is small (typically < 10 protocols).
 * For higher performance, we could use a hash table keyed by EtherType.
 *
 * @ethertype: Ethernet type in host byte order (e.g., ETHERTYPE_ARP, ETHERTYPE_IP)
 * @return: Protocol structure if found, NULL otherwise
 */
static struct net_protocol *net_find_protocol_by_ethertype(uint16_t ethertype)
{
    struct net_protocol *curr = protocols;
    while (curr)
    {
        if (curr->ethertype == ethertype)
            return curr;
        curr = curr->next;
    }
    return NULL;
}

int net_deliver(struct net_device *dev, uint16_t ethertype, const void *payload,
		size_t len)
{
	struct net_protocol *proto = net_find_protocol_by_ethertype(ethertype);

	if (!proto)
		return -ENOPROTOOPT;
	proto->handler(dev, payload, len, proto->priv);
	return 0;
}

/**
 * net_find_protocol_by_ipproto - Find protocol handler by IP protocol number (Layer 3+)
 *
 * This function searches for a protocol handler registered for a specific IP
 * protocol number. Used by the IP layer (ip_receive_handler) to route incoming
 * IP packets to upper-layer protocols (this stack: ICMP and UDP). IP
 * protocol numbers identify what type of data is in the IP payload.
 *
 * Common protocol numbers (IANA; IR0 implements 1 and 17 only):
 *   - 1: ICMP (Internet Control Message Protocol)
 *   - 17: UDP (User Datagram Protocol)
 *
 * @ipproto: IP protocol number (e.g., IPPROTO_ICMP=1, IPPROTO_UDP=17)
 * @return: Protocol structure if found, NULL otherwise
 */
struct net_protocol *net_find_protocol_by_ipproto(uint8_t ipproto)
{
    struct net_protocol *curr = protocols;
    while (curr)
    {
        if (curr->ipproto == ipproto)
            return curr;
        curr = curr->next;
    }
    return NULL;
}

/**
 * init_net_stack - Initialize the complete network stack
 *
 * This function performs the full initialization sequence for the networking
 * subsystem. It must be called during kernel boot before any network operations
 * can be performed. The initialization order is critical:
 *
 *   1. NIC drivers: probe and register their devices
 *   2. ARP protocol: Must initialize before IP (IP needs ARP for MAC resolution)
 *   3. IP protocol: Must initialize before ICMP (ICMP is carried over IP)
 *   4. ICMP protocol: Depends on IP for packet delivery
 *
 * If any step fails, the function returns an error and the stack is considered
 * uninitialized. Subsequent network operations may fail or panic.
 *
 * Thread safety: This function should only be called once during boot, before
 * interrupts are enabled. It's not safe to call concurrently.
 *
 * @return: 0 on success, -1 if any initialization step fails
 */
int init_net_stack(void)
{
    struct net_device *dev;

    klog_info("NET", "Initializing network stack");
    
    /* Initialize network drivers first. These register net_device structures
     * that protocols will use for sending packets. Drivers probe hardware
     * and set up interrupt handlers. If hardware isn't present, drivers
     * gracefully return without registering devices.
     */
    if (net_stack_probe_drivers() != 0)
    {
        klog_warn("NET", "Some network drivers failed to probe");
    }

    /* In-kernel IP autoconfiguration brings every probed interface up,
     * as Linux ipconfig does before it configures them.
     */
    for_each_netdev(dev)
        (void)dev_open(dev);
    
    /* Initialize network protocols in dependency order. ARP must come before
     * IP because IP uses ARP to resolve MAC addresses. IP must come before
     * ICMP because ICMP packets are encapsulated in IP. This ordering ensures
     * that when a protocol initializes, its dependencies are already available.
     */
    if (arp_init() != 0)
    {
        klog_error("NET", "Failed to initialize ARP protocol");
        return -1;
    }
    
    if (ip_init() != 0)
    {
        klog_error("NET", "Failed to initialize IP protocol");
        return -1;
    }
    
    if (icmp_init() != 0)
    {
        klog_error("NET", "Failed to initialize ICMP protocol");
        return -1;
    }
    
    if (udp_init() != 0)
    {
        klog_error("NET", "Failed to initialize UDP protocol");
        return -1;
    }

    if (tcp_init() != 0)
    {
        klog_error("NET", "Failed to initialize TCP protocol");
        return -1;
    }

    klog_info("NET", "Network stack initialized successfully");
    return 0;
}

static void ip_auto_config_task(void)
{
	(void)dhcp_init();
	process_exit(0);
}

/*
 * Linux ip_auto_config() (net/ipv4/ipconfig.c), but in a task: the boot goes
 * on with the static address until the lease arrives, if it does.
 */
void net_rx_start(void)
{
	if (spawn_kernel(net_rx_thread, "net_rx") < 0)
		klog_error("NET", "net_rx: cannot start the receive thread");
}

void ip_auto_config(void)
{
	if (ir0_cmdline_ip_dhcp() &&
	    spawn_kernel(ip_auto_config_task, "ipconfig") < 0)
		klog_warn("NET", "ip=dhcp: no task for the DHCP client");
}
