/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025 Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: arp.c
 * Description: ARP (Address Resolution Protocol) implementation
 */

#include "arp.h"
#include "ip.h"
#include "net_internal.h"
#include <ir0/kmem.h>
#include <ir0/klog.h>
#include <ir0/clock.h>
#include <string.h>
#include <ir0/spinlock.h>
#include <ir0/netdevice.h>

/* ARP Cache timeout: entries expire after 5 minutes. This matches typical
 * Linux behavior - ARP cache entries are considered stale after a few minutes
 * to handle cases where hosts change MAC addresses or move to different
 * networks. Expired entries are automatically removed during lookup.
 */
#define ARP_CACHE_TIMEOUT_MS (5 * 60 * 1000)  /* 5 minutes */

/* ARP Resolution parameters: when we need to resolve an IP address and it's
 * not in the cache, we send an ARP request and wait for a reply. We retry
 * up to 3 times with a 2 second timeout per attempt, giving us up to 6 seconds
 * total wait time. This is reasonable for local network resolution.
 */
#define ARP_RESOLVE_TIMEOUT_MS 2000  /* 2 seconds per attempt */
#define ARP_RESOLVE_RETRIES 3        /* 3 attempts before giving up */
#define ARP_POLL_INTERVAL_MS 10      /* sleep between NIC polls */

/* Maximum ARP cache entries; oldest (tail) is evicted when full */
#define MAX_ARP_ENTRIES 64

/* ARP Cache Entry */
struct arp_cache_entry {
    ip4_addr_t ip;
    mac_addr_t mac;
    uint64_t timestamp;            /* Cache entry timestamp (milliseconds) */
    struct arp_cache_entry *next;
};

/* ARP Cache: a simple linked list of IP-to-MAC mappings. This is a basic
 * implementation - production systems might use a hash table for O(1) lookups,
 * but for small networks (typical home/office), linear search is acceptable.
 * The cache is updated automatically when ARP packets arrive (requests or replies).
 */
static struct arp_cache_entry *arp_cache = NULL;

/* Our IP addresses: track IP per network interface.
 * We maintain a linked list mapping net_device -> IP address.
 * This allows multiple NICs with different IP addresses.
 */
struct arp_interface_ip {
    struct net_device *dev;
    ip4_addr_t ip;
    struct arp_interface_ip *next;
};

static struct arp_interface_ip *interface_ips = NULL;
static ip4_addr_t my_ip = 0;  /* Default IP (backward compatibility) */

/* ARP Protocol registration */
static struct net_protocol arp_proto;

/* Broadcast MAC address */
static const uint8_t broadcast_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

static ir0_spinlock_t arp_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

static void arp_cache_add(ip4_addr_t ip, const mac_addr_t mac);
static void arp_print_cache(void);

static int arp_lookup_mac(ip4_addr_t ip, mac_addr_t mac_out)
{
    struct arp_cache_entry *entry;
    struct arp_cache_entry *prev = NULL;
    uint64_t now = clock_get_uptime_milliseconds();
    uint64_t flags;

    if (!mac_out)
        return -1;

    flags = ir0_spin_lock_irqsave(&arp_lock);
    entry = arp_cache;
    while (entry)
    {
        if (now - entry->timestamp > ARP_CACHE_TIMEOUT_MS)
        {
            struct arp_cache_entry *next = entry->next;
            if (prev)
                prev->next = next;
            else
                arp_cache = next;
            kfree(entry);
            entry = next;
            continue;
        }
        if (entry->ip == ip)
        {
            memcpy(mac_out, entry->mac, 6);
            ir0_spin_unlock_irqrestore(&arp_lock, flags);
            return 0;
        }
        prev = entry;
        entry = entry->next;
    }
    ir0_spin_unlock_irqrestore(&arp_lock, flags);
    return -1;
}

/**
 * arp_receive_handler - Process incoming ARP packets (requests and replies)
 *
 * This function is called by the networking layer when an ARP packet arrives.
 * ARP (Address Resolution Protocol) is used to map IP addresses to MAC addresses
 * on a local network. The protocol has two message types:
 *
 *   - ARP Request: "Who has IP X? Tell me." (broadcast to all hosts)
 *   - ARP Reply: "I have IP X, my MAC is Y." (unicast to requester)
 *
 * When we receive an ARP request for our IP, we send a reply. For any ARP packet
 * (request or reply), we update our ARP cache with the sender's IP/MAC mapping.
 * This opportunistic caching helps populate the cache without explicit requests.
 *
 * @dev: Network device that received the packet
 * @data: Pointer to ARP packet (after Ethernet header)
 * @len: Length of ARP packet
 * @priv: Private data (unused, provided for protocol handler signature compatibility)
 */
static void arp_receive_handler(struct net_device *dev, const void *data, 
                                 size_t len, void *priv)
{
    (void)priv;
    
    if (len < sizeof(struct arp_header))
    {
        klog_warn("ARP", "Packet too short");
        return;
    }
    
    const struct arp_header *arp = (const struct arp_header *)data;
    
    /* Validate ARP packet format. ARP was designed to work with different
     * hardware and protocol types (not just Ethernet/IP), so we must verify
     * we're dealing with Ethernet hardware and IPv4 protocol. The length fields
     * must match: 6 bytes for MAC addresses, 4 bytes for IPv4 addresses.
     */
    if (ntohs(arp->hw_type) != ARP_HW_TYPE_ETHERNET ||
        ntohs(arp->proto_type) != ARP_PROTO_TYPE_IPV4 ||
        arp->hw_len != 6 ||
        arp->proto_len != 4)
    {
        klog_warn("ARP", "Invalid ARP packet format");
        return;
    }
    
    uint16_t opcode = ntohs(arp->opcode);
    
    /* Keep IPs in network byte order for comparisons and cache operations.
     * The ARP header stores IPs in network byte order (big-endian), and we
     * maintain them that way in the cache to avoid conversion overhead.
     */
    ip4_addr_t sender_ip = arp->sender_ip;  /* Already in network byte order */
    ip4_addr_t target_ip = arp->target_ip;  /* Already in network byte order */
    
    klog_info_fmt("ARP", "Received ARP packet: opcode=%d, sender_ip=" IP4_FMT ", target_ip=" IP4_FMT,
                  (int)opcode, IP4_ARGS(ntohl(sender_ip)), IP4_ARGS(ntohl(target_ip)));
    klog_info_fmt("ARP", "Sender MAC: %02x:%02x:%02x:%02x:%02x:%02x",
                  arp->sender_mac[0], arp->sender_mac[1], arp->sender_mac[2],
                  arp->sender_mac[3], arp->sender_mac[4], arp->sender_mac[5]);
    klog_info_fmt("ARP", "Target MAC: %02x:%02x:%02x:%02x:%02x:%02x",
                  arp->target_mac[0], arp->target_mac[1], arp->target_mac[2],
                  arp->target_mac[3], arp->target_mac[4], arp->target_mac[5]);
    
    if (opcode == ARP_OP_REQUEST)
    {
        klog_info("ARP", "ARP Request received");
        
        /* Opportunistic cache update: even if the request isn't for us, we
         * learn the sender's IP/MAC mapping. This helps populate our cache
         * passively - we don't need to send our own requests for every host
         * we see on the network. This is a standard ARP optimization.
         */
        arp_cache_add(sender_ip, arp->sender_mac);
        
        /* Check if the ARP request is asking for our IP address on this interface.
         * We check both the interface-specific IP and the default IP (for backward
         * compatibility).
         */
        ip4_addr_t interface_ip = 0;
        {
            uint64_t flags = ir0_spin_lock_irqsave(&arp_lock);
            struct arp_interface_ip *if_ip = interface_ips;
            while (if_ip)
            {
                if (if_ip->dev == dev)
                {
                    interface_ip = if_ip->ip;
                    break;
                }
                if_ip = if_ip->next;
            }
            ir0_spin_unlock_irqrestore(&arp_lock, flags);
        }
        
        /* Log IPs for debugging - CRITICAL for debugging ARP replies */
        klog_info_fmt("ARP", "ARP Request check: target=" IP4_FMT ", my_ip=" IP4_FMT ", interface_ip=" IP4_FMT,
                      IP4_ARGS(ntohl(target_ip)), IP4_ARGS(ntohl(my_ip)), IP4_ARGS(ntohl(interface_ip)));
        klog_info_fmt("ARP", "Device: %s, target matches my_ip=%d, target matches interface_ip=%d",
                      dev->name ? dev->name : "unknown",
                      (target_ip == my_ip) ? 1 : 0,
                      (target_ip == interface_ip) ? 1 : 0);
        
        if (target_ip == interface_ip || target_ip == my_ip)
        {
            klog_info("ARP", "ARP Request is for us, sending reply");
            klog_info_fmt("ARP", "Using sender_ip=" IP4_FMT " in reply, our IP will be " IP4_FMT,
                          IP4_ARGS(ntohl(arp->sender_ip)),
                          IP4_ARGS(ntohl((interface_ip != 0) ? interface_ip : my_ip)));
            
            /* Send ARP Reply */
            struct arp_header *reply = (struct arp_header *)kmalloc(sizeof(struct arp_header));
            if (!reply)
                return;
            
            memset(reply, 0, sizeof(struct arp_header));
            reply->hw_type = htons(ARP_HW_TYPE_ETHERNET);
            reply->proto_type = htons(ARP_PROTO_TYPE_IPV4);
            reply->hw_len = 6;
            reply->proto_len = 4;
            reply->opcode = htons(ARP_OP_REPLY);
            
            /* Sender (us): use interface-specific IP if available, else default */
            memcpy(reply->sender_mac, dev->dev_addr, 6);
            reply->sender_ip = (interface_ip != 0) ? interface_ip : my_ip;
            
            /* Target (request sender) */
            memcpy(reply->target_mac, arp->sender_mac, 6);
            reply->target_ip = arp->sender_ip;
            
            /* Send reply to the sender */
            if (net_send(dev, ETHERTYPE_ARP, arp->sender_mac, reply, sizeof(struct arp_header)) == 0)
            {
                klog_info("ARP", "ARP Reply sent");
            }
            else
            {
                klog_error("ARP", "Failed to send ARP Reply");
            }
            
            kfree(reply);
        }
    }
    else if (opcode == ARP_OP_REPLY)
    {
        klog_info("ARP", "ARP Reply received");
        
        /* Update ARP cache with sender information */
        arp_cache_add(sender_ip, arp->sender_mac);
        
        klog_info_fmt("ARP", "Resolved IP " IP4_FMT " -> MAC %02x:%02x:%02x:%02x:%02x:%02x",
                      IP4_ARGS(ntohl(sender_ip)),
                      arp->sender_mac[0], arp->sender_mac[1], arp->sender_mac[2],
                      arp->sender_mac[3], arp->sender_mac[4], arp->sender_mac[5]);
    }
}

/**
 * arp_init - Initialize ARP protocol
 * @return: 0 on success, -1 on error
 */
int arp_init(void)
{
    klog_info("ARP", "Initializing ARP protocol");
    
    memset(&arp_proto, 0, sizeof(arp_proto));
    arp_proto.name = "ARP";
    arp_proto.ethertype = ETHERTYPE_ARP;
    arp_proto.handler = arp_receive_handler;
    arp_proto.priv = NULL;
    
    /* Set default IP (should be configurable per interface) */
    /* QEMU user mode networking default: 10.0.2.15 */
    my_ip = ip_make_addr(10, 0, 2, 15);
    
    int ret = net_register_protocol(&arp_proto);
    if (ret == 0)
    {
        klog_info("ARP", "ARP protocol registered");
        /* Print initial cache state (should be empty) */
        arp_print_cache();
    }
    else
    {
        klog_error("ARP", "Failed to register ARP protocol");
    }
    
    return ret;
}

/* Remove the tail entry (oldest insert for prepend-only list) */
static void arp_cache_remove_oldest(void)
{
    if (!arp_cache)
        return;

    if (!arp_cache->next)
    {
        kfree(arp_cache);
        arp_cache = NULL;
        return;
    }

    struct arp_cache_entry *prev = arp_cache;
    while (prev->next->next)
        prev = prev->next;

    struct arp_cache_entry *tail = prev->next;
    prev->next = NULL;
    kfree(tail);
}

/**
 * arp_cache_add - Add or update an entry in the ARP cache
 *
 * This function maintains the ARP cache by adding new entries or updating
 * existing ones. If an entry for the IP already exists, it's updated with
 * the new MAC address and timestamp (this handles cases where a host changes
 * its MAC address or we receive updated information). If no entry exists,
 * a new one is created and added to the front of the list.
 *
 * The cache is updated automatically whenever we receive ARP packets (requests
 * or replies), allowing us to build up knowledge of the network passively.
 * This is called opportunistic caching - we learn mappings without explicitly
 * requesting them.
 *
 * @ip: IP address (in network byte order)
 * @mac: MAC address (6 bytes)
 */
static void arp_cache_add(ip4_addr_t ip, const mac_addr_t mac)
{
    uint64_t flags;
    struct arp_cache_entry *entry;
    struct arp_cache_entry *fresh;
    size_t cache_count = 0;

    if (!mac)
        return;

    /* Allocated before arp_lock; freed after it when the IP is cached. */
    fresh = (struct arp_cache_entry *)kmalloc(sizeof(struct arp_cache_entry));
    flags = ir0_spin_lock_irqsave(&arp_lock);
    /* If the entry already exists, update it rather than creating a
     * duplicate.
     */
    entry = arp_cache;
    while (entry)
    {
        if (entry->ip == ip)
            break;
        entry = entry->next;
    }

    if (entry)
    {
        /* Update existing entry: MAC address might have changed (host moved,
         * NIC replaced), or timestamp needs refreshing to prevent expiration.
         */
        memcpy(entry->mac, mac, 6);
        entry->timestamp = clock_get_uptime_milliseconds();
        ir0_spin_unlock_irqrestore(&arp_lock, flags);
        if (fresh)
            kfree(fresh);
        klog_info_fmt("ARP", "Updated ARP cache entry for IP " IP4_FMT, IP4_ARGS(ntohl(ip)));
        return;
    }

    if (!fresh)
    {
        ir0_spin_unlock_irqrestore(&arp_lock, flags);
        klog_error("ARP", "Failed to allocate ARP cache entry");
        return;
    }

    for (struct arp_cache_entry *e = arp_cache; e; e = e->next)
        cache_count++;

    while (cache_count >= MAX_ARP_ENTRIES)
    {
        arp_cache_remove_oldest();
        cache_count--;
    }

    /* Create new entry */
    entry = fresh;
    entry->ip = ip;
    memcpy(entry->mac, mac, 6);
    entry->timestamp = clock_get_uptime_milliseconds();
    entry->next = arp_cache;
    arp_cache = entry;
    ir0_spin_unlock_irqrestore(&arp_lock, flags);
    klog_info_fmt("ARP", "Added ARP cache entry: IP " IP4_FMT " -> MAC %02x:%02x:%02x:%02x:%02x:%02x",
                  IP4_ARGS(ntohl(ip)),
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/**
 * arp_send_request - Send ARP request for given IP address
 * @dev: Network device to send on
 * @target_ip: IP address to resolve
 */
static void arp_send_request(struct net_device *dev, ip4_addr_t target_ip)
{
    klog_info_fmt("ARP", "Sending ARP request for IP " IP4_FMT, IP4_ARGS(ntohl(target_ip)));
    
    struct arp_header *request = (struct arp_header *)kmalloc(sizeof(struct arp_header));
    if (!request)
    {
        klog_error("ARP", "Failed to allocate ARP request");
        return;
    }
    
    memset(request, 0, sizeof(struct arp_header));
    request->hw_type = htons(ARP_HW_TYPE_ETHERNET);
    request->proto_type = htons(ARP_PROTO_TYPE_IPV4);
    request->hw_len = 6;
    request->proto_len = 4;
    request->opcode = htons(ARP_OP_REQUEST);
    
    /* Sender (us): prefer per-interface IP when configured */
    memcpy(request->sender_mac, dev->dev_addr, 6);
    {
        ip4_addr_t sender_ip = my_ip;
        ip4_addr_t if_ip;

        if (arp_get_interface_ip(dev, &if_ip) == 0)
            sender_ip = if_ip;
        request->sender_ip = sender_ip;
    }
    
    /* Target (unknown MAC, IP to resolve) */
    memset(request->target_mac, 0, 6);
    /* target_ip is already in network byte order */
    request->target_ip = target_ip;
    
    /* Send ARP request as broadcast */
    if (net_send(dev, ETHERTYPE_ARP, broadcast_mac, request, sizeof(struct arp_header)) == 0)
    {
        klog_info("ARP", "ARP Request sent");
    }
    else
    {
        klog_error("ARP", "Failed to send ARP Request");
    }
    
    kfree(request);
}

/**
 * arp_resolve - Resolve an IP address to a MAC address
 *
 * This is the main ARP resolution function used by the IP layer when it needs
 * to send a packet to a specific IP address. The resolution process:
 *
 *   1. Check ARP cache (fast path - most common case)
 *   2. If not cached, send ARP request and wait for reply
 *   3. Retry up to ARP_RESOLVE_RETRIES times with timeout per attempt
 *   4. Update cache and return MAC on success
 *
 * The function blocks until resolution completes or all retries are exhausted.
 * During the wait, it polls the network driver to ensure received packets
 * (including ARP replies) are processed promptly, since we might be waiting
 * for an interrupt-driven packet arrival.
 *
 * @dev: Network device to use for sending ARP requests
 * @ip: IP address to resolve (in network byte order)
 * @mac: Buffer to store resolved MAC address (6 bytes)
 * @return: 0 on success, -1 if resolution fails after all retries
 */
int arp_resolve(struct net_device *dev, ip4_addr_t ip, mac_addr_t mac)
{
    /* Our own interface address resolves to our MAC directly. */
    ip4_addr_t interface_ip = 0;
    if (dev)
    {
        if (arp_get_interface_ip(dev, &interface_ip) == 0 && ip == interface_ip)
        {
            /* This is our interface IP, use our MAC */
            memcpy(mac, dev->dev_addr, 6);
            klog_info_fmt("ARP", "IP " IP4_FMT " is our interface IP, using our MAC", IP4_ARGS(ntohl(ip)));
            return 0;
        }
    }
    
    /* Check if this is our default IP */
    struct ip_config cfg;
    ip_get_config(&cfg);
    if (ip == my_ip || ip == cfg.addr)
    {
        /* This is our own IP, use our MAC */
        if (dev)
        {
            memcpy(mac, dev->dev_addr, 6);
            klog_info_fmt("ARP", "IP " IP4_FMT " is our own IP, using our MAC", IP4_ARGS(ntohl(ip)));
            return 0;
        }
        return -1;  /* No device, can't get MAC */
    }
    
    /* Fast path: check ARP cache first. Most resolutions will hit the cache
     * since we opportunistically update it when ARP packets arrive. This
     * avoids sending unnecessary ARP requests for hosts we've recently
     * communicated with.
     */
    if (arp_lookup_mac(ip, mac) == 0)
    {
        klog_info_fmt("ARP", "IP " IP4_FMT " resolved from cache", IP4_ARGS(ntohl(ip)));
        return 0;
    }
    
    /* Cache miss: send a request and wait for the reply, up to
     * ARP_RESOLVE_TIMEOUT_MS per attempt. Between polls of the NIC the
     * caller sleeps on the clock (clock_sleep), so other tasks run; a
     * signal aborts the resolution.
     */
    klog_info_fmt("ARP", "IP " IP4_FMT " not in cache, attempting resolution", IP4_ARGS(ntohl(ip)));

    for (int retry = 0; retry < ARP_RESOLVE_RETRIES; retry++)
    {
        uint64_t start_time;

        if (retry > 0)
        {
            klog_info_fmt("ARP", "Retry %d/%d for IP " IP4_FMT,
                        retry, ARP_RESOLVE_RETRIES, IP4_ARGS(ntohl(ip)));
        }

        arp_send_request(dev, ip);
        start_time = clock_get_uptime_milliseconds();

        for (;;)
        {
            uint64_t elapsed = clock_get_uptime_milliseconds() - start_time;

            /* Process received frames: Ethernet -> IP -> ARP. */
            net_stack_poll();
            if (arp_lookup_mac(ip, mac) == 0)
            {
                klog_info_fmt("ARP", "IP " IP4_FMT " resolved after %d ms (attempt %d)",
                            IP4_ARGS(ntohl(ip)), (int)elapsed, retry + 1);
                return 0;
            }
            if (elapsed >= ARP_RESOLVE_TIMEOUT_MS)
                break;
            if (clock_sleep(ARP_POLL_INTERVAL_MS) < 0)
            {
                klog_info("ARP", "Resolution interrupted by a signal");
                return -1;
            }
        }

        klog_warn_fmt("ARP", "Timeout waiting for ARP reply after %d ms (attempt %d/%d)",
                       ARP_RESOLVE_TIMEOUT_MS, retry + 1, ARP_RESOLVE_RETRIES);
    }

    klog_error_fmt("ARP", "Failed to resolve IP " IP4_FMT " after %d attempts",
                 IP4_ARGS(ntohl(ip)), ARP_RESOLVE_RETRIES);
    return -1;
}

/**
 * arp_print_cache - Print all entries in ARP cache
 */
static void arp_print_cache(void)
{
    uint64_t flags;
    struct arp_cache_entry *entry;
    int count = 0;
    
    klog_info("ARP", "ARP Cache:");
    
    flags = ir0_spin_lock_irqsave(&arp_lock);
    entry = arp_cache;
    if (!entry)
    {
        ir0_spin_unlock_irqrestore(&arp_lock, flags);
        klog_info("ARP", "  (cache empty)");
        return;
    }
    
    while (entry)
    {
        klog_info_fmt("ARP", "  %d. IP " IP4_FMT " -> MAC %02x:%02x:%02x:%02x:%02x:%02x",
                      ++count,
                      IP4_ARGS(ntohl(entry->ip)),
                      entry->mac[0], entry->mac[1], entry->mac[2],
                      entry->mac[3], entry->mac[4], entry->mac[5]);
        entry = entry->next;
    }
    ir0_spin_unlock_irqrestore(&arp_lock, flags);
    klog_info_fmt("ARP", "Total entries: %d", count);
}

/**
 * arp_set_my_ip - Update ARP's default IP address (synchronize with IP layer)
 * @ip: New IP address in network byte order
 */
void arp_set_my_ip(ip4_addr_t ip)
{
    uint64_t flags = ir0_spin_lock_irqsave(&arp_lock);
    my_ip = ip;
    ir0_spin_unlock_irqrestore(&arp_lock, flags);
    klog_info_fmt("ARP", "Updated ARP default IP address to " IP4_FMT, IP4_ARGS(ntohl(ip)));
}

/**
 * arp_set_interface_ip - Set IP address for a specific network interface
 * @dev: Network device
 * @ip: IP address in network byte order
 * @return: 0 on success, -1 on error
 */
int arp_set_interface_ip(struct net_device *dev, ip4_addr_t ip)
{
    uint64_t flags;
    struct arp_interface_ip *fresh;

    if (!dev)
        return -1;

    /* Allocated before arp_lock; freed after it when @dev has an entry. */
    fresh = kmalloc(sizeof(struct arp_interface_ip));
    flags = ir0_spin_lock_irqsave(&arp_lock);
    /* Check if interface already has an IP */
    struct arp_interface_ip *if_ip = interface_ips;
    while (if_ip)
    {
        if (if_ip->dev == dev)
        {
            /* Update existing IP */
            if_ip->ip = ip;
            ir0_spin_unlock_irqrestore(&arp_lock, flags);
            if (fresh)
                kfree(fresh);
            klog_info_fmt("ARP", "Updated IP for interface %s: " IP4_FMT,
                        dev->name, IP4_ARGS(ntohl(ip)));
            return 0;
        }
        if_ip = if_ip->next;
    }

    if (!fresh)
    {
        ir0_spin_unlock_irqrestore(&arp_lock, flags);
        return -1;
    }

    /* Create new interface IP entry */
    if_ip = fresh;
    if_ip->dev = dev;
    if_ip->ip = ip;
    if_ip->next = interface_ips;
    interface_ips = if_ip;
    ir0_spin_unlock_irqrestore(&arp_lock, flags);
    klog_info_fmt("ARP", "Set IP for interface %s: " IP4_FMT,
                dev->name, IP4_ARGS(ntohl(ip)));
    return 0;
}

/**
 * arp_get_interface_ip - Get IP address for a specific network interface
 * @dev: Network device
 * @ip: Output parameter for IP address
 * @return: 0 on success, -1 if interface has no IP
 */
int arp_get_interface_ip(struct net_device *dev, ip4_addr_t *ip)
{
    uint64_t flags;

    if (!dev || !ip)
        return -1;

    flags = ir0_spin_lock_irqsave(&arp_lock);
    struct arp_interface_ip *if_ip = interface_ips;
    while (if_ip)
    {
        if (if_ip->dev == dev)
        {
            *ip = if_ip->ip;
            ir0_spin_unlock_irqrestore(&arp_lock, flags);
            return 0;
        }
        if_ip = if_ip->next;
    }
    ir0_spin_unlock_irqrestore(&arp_lock, flags);
    return -1;
}
