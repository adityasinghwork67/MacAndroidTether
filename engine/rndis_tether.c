/*
 * MacAndroidTether - High-speed, crash-isolated userspace RNDIS engine for macOS
 *
 * Bridges Android USB Tethering (RNDIS) directly to a macOS utun Layer-3
 * virtual network interface using built-in IOKit USB APIs.
 *
 * Features:
 *   - Zero kernel extensions (works on Apple Silicon & SIP-enabled macOS)
 *   - Zero external runtime dependencies (links only IOKit + CoreFoundation)
 *   - Multi-packet RNDIS batch parsing on Bulk IN for high throughput
 *   - Built-in minimal DHCP client & ARP responder over RNDIS Ethernet layer
 *   - Non-destructive split default routing (0.0.0.0/1 + 128.0.0.0/1)
 *   - Static bounded buffers (no per-packet malloc/free churn)
 *   - Automatic reconnect on cable unplug/replug & clean route restoration
 *   - Live JSON status stream for the native SwiftUI menu bar app
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <net/if_utun.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <sys/kern_control.h>
#include <sys/socket.h>
#include <sys/sys_domain.h>
#include <sys/time.h>
#include <unistd.h>

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>

/* ---------- RNDIS Protocol Constants ---------- */

#define RNDIS_MSG_PACKET        0x00000001u
#define RNDIS_MSG_INIT          0x00000002u
#define RNDIS_MSG_INIT_C        0x80000002u
#define RNDIS_MSG_HALT          0x00000003u
#define RNDIS_MSG_QUERY         0x00000004u
#define RNDIS_MSG_QUERY_C       0x80000004u
#define RNDIS_MSG_SET           0x00000005u
#define RNDIS_MSG_SET_C         0x80000005u
#define RNDIS_MSG_RESET         0x00000006u
#define RNDIS_MSG_RESET_C       0x80000006u
#define RNDIS_MSG_INDICATE      0x00000007u
#define RNDIS_MSG_KEEPALIVE     0x00000008u
#define RNDIS_MSG_KEEPALIVE_C   0x80000008u

#define RNDIS_STATUS_SUCCESS    0x00000000u
#define RNDIS_MAJOR_VERSION     1u
#define RNDIS_MINOR_VERSION     0u
#define RNDIS_MAX_TRANSFER_SZ   (64u * 1024u)

#define OID_GEN_MAXIMUM_FRAME_SIZE    0x00010106u
#define OID_GEN_CURRENT_PACKET_FILTER 0x0001010Eu
#define OID_802_3_PERMANENT_ADDRESS   0x01010101u

#define RNDIS_FILTER_DIRECTED   0x00000001u
#define RNDIS_FILTER_MULTICAST  0x00000002u
#define RNDIS_FILTER_ALL_MULTI  0x00000004u
#define RNDIS_FILTER_BROADCAST  0x00000008u

#define USB_CDC_SEND_ENCAPSULATED_CMD 0x00u
#define USB_CDC_GET_ENCAPSULATED_RESP 0x01u

#define ETH_HLEN       14u
#define ETH_TYPE_IPV4  0x0800u
#define ETH_TYPE_ARP   0x0806u
#define ETH_TYPE_IPV6  0x86DDu

#define RNDIS_PKT_HDR_LEN 44u
#define UTUN_AF_HDR_LEN    4u
#define MAX_ETH_FRAME   1600u
#define USB_RX_BUF_SZ  65536u
#define USB_TX_BUF_SZ  65536u
#define RX_RING_SLOTS  8u
#define TX_BATCH_MAX   32u

/* ---------- Little-Endian & Big-Endian Helpers ---------- */

static inline uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}
static inline uint16_t read_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}
static inline uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static inline void write_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}
static inline void write_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static uint64_t now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000ULL);
}

/* ---------- RFC 1071 Checksums ---------- */

static uint16_t inet_checksum(const uint8_t *data, size_t len) {
    uint32_t sum = 0;
    size_t i = 0;
    while (i + 1 < len) {
        sum += (uint32_t)read_be16(data + i);
        i += 2;
    }
    if (i < len) {
        sum += (uint32_t)data[i] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return (uint16_t)(~sum & 0xFFFFu);
}

static uint16_t udp_checksum(uint32_t src_ip_be, uint32_t dst_ip_be,
                             const uint8_t *udp_pkt, size_t udp_len) {
    uint32_t sum = 0;
    sum += (src_ip_be >> 16) & 0xFFFFu;
    sum += src_ip_be & 0xFFFFu;
    sum += (dst_ip_be >> 16) & 0xFFFFu;
    sum += dst_ip_be & 0xFFFFu;
    sum += 17u; /* IPPROTO_UDP */
    sum += (uint32_t)udp_len;

    size_t i = 0;
    while (i + 1 < udp_len) {
        sum += (uint32_t)read_be16(udp_pkt + i);
        i += 2;
    }
    if (i < udp_len) {
        sum += (uint32_t)udp_pkt[i] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    uint16_t csum = (uint16_t)(~sum & 0xFFFFu);
    return (csum == 0) ? 0xFFFFu : csum;
}

/* ---------- RNDIS Packet Framing ---------- */

static size_t rndis_wrap_ethernet(uint8_t *out, size_t out_cap,
                                  const uint8_t *eth, size_t eth_len) {
    size_t total = RNDIS_PKT_HDR_LEN + eth_len;
    if (total > out_cap) {
        return 0;
    }
    memset(out, 0, RNDIS_PKT_HDR_LEN);
    write_le32(out + 0, RNDIS_MSG_PACKET);
    write_le32(out + 4, (uint32_t)total);
    write_le32(out + 8, (uint32_t)(RNDIS_PKT_HDR_LEN - 8u)); /* 36 */
    write_le32(out + 12, (uint32_t)eth_len);
    memcpy(out + RNDIS_PKT_HDR_LEN, eth, eth_len);
    return total;
}

typedef void (*eth_frame_cb_t)(const uint8_t *eth, size_t eth_len, void *ctx);

static size_t rndis_parse_batch(const uint8_t *buf, size_t len,
                                eth_frame_cb_t on_frame, void *ctx) {
    size_t offset = 0;
    size_t frames = 0;
    while (offset + 8u <= len) {
        uint32_t msg_type = read_le32(buf + offset);
        uint32_t msg_len  = read_le32(buf + offset + 4);
        if (msg_len < 8u || msg_len > len - offset) {
            break;
        }
        if (msg_type == RNDIS_MSG_PACKET && msg_len >= RNDIS_PKT_HDR_LEN) {
            uint32_t data_off = read_le32(buf + offset + 8);
            uint32_t data_len = read_le32(buf + offset + 12);
            /* data_off is relative to byte 8 of the RNDIS header */
            size_t abs_off = offset + 8u + (size_t)data_off;
            if (data_len >= ETH_HLEN &&
                abs_off <= offset + msg_len &&
                data_len <= (offset + msg_len) - abs_off) {
                if (on_frame) {
                    on_frame(buf + abs_off, (size_t)data_len, ctx);
                }
                frames++;
            }
        }
        offset += msg_len;
    }
    return frames;
}

/* ---------- Ethernet / ARP / DHCP Structures ---------- */

typedef struct {
    bool     configured;
    bool     has_offer;
    uint32_t xid;
    uint32_t offer_ip;       /* host byte order */
    uint32_t server_ip;      /* host byte order */
    uint32_t our_ip;         /* host byte order */
    uint32_t subnet_mask;    /* host byte order */
    uint32_t gateway_ip;     /* host byte order */
    uint32_t dns_ip;         /* host byte order */
    uint32_t lease_sec;
    uint8_t  our_mac[6];
    uint8_t  gw_mac[6];
    bool     has_gw_mac;
} net_state_t;

static void ip_to_str(uint32_t ip_host, char *buf, size_t len) {
    snprintf(buf, len, "%u.%u.%u.%u",
             (ip_host >> 24) & 0xFFu,
             (ip_host >> 16) & 0xFFu,
             (ip_host >> 8) & 0xFFu,
             ip_host & 0xFFu);
}

static size_t build_eth_ipv4_udp(uint8_t *out, size_t out_cap,
                                 const uint8_t src_mac[6],
                                 const uint8_t dst_mac[6],
                                 uint32_t src_ip_host,
                                 uint32_t dst_ip_host,
                                 uint16_t src_port,
                                 uint16_t dst_port,
                                 const uint8_t *payload,
                                 size_t payload_len) {
    size_t udp_len = 8u + payload_len;
    size_t ip_len  = 20u + udp_len;
    size_t total   = ETH_HLEN + ip_len;
    if (total > out_cap) {
        return 0;
    }

    memcpy(out + 0, dst_mac, 6);
    memcpy(out + 6, src_mac, 6);
    write_be16(out + 12, ETH_TYPE_IPV4);

    uint8_t *ip = out + ETH_HLEN;
    memset(ip, 0, 20);
    ip[0] = 0x45; /* IPv4, IHL=5 */
    write_be16(ip + 2, (uint16_t)ip_len);
    ip[8] = 64;   /* TTL */
    ip[9] = 17;   /* UDP */
    write_be32(ip + 12, src_ip_host);
    write_be32(ip + 16, dst_ip_host);
    write_be16(ip + 10, inet_checksum(ip, 20));

    uint8_t *udp = ip + 20;
    write_be16(udp + 0, src_port);
    write_be16(udp + 2, dst_port);
    write_be16(udp + 4, (uint16_t)udp_len);
    write_be16(udp + 6, 0);
    memcpy(udp + 8, payload, payload_len);
    write_be16(udp + 6, udp_checksum(src_ip_host, dst_ip_host, udp, udp_len));

    return total;
}

static size_t build_dhcp_packet(uint8_t *out, size_t out_cap,
                                const net_state_t *ns,
                                uint8_t msg_type,
                                uint32_t req_ip_host,
                                uint32_t server_ip_host) {
    uint8_t dhcp[320];
    memset(dhcp, 0, sizeof(dhcp));
    dhcp[0] = 1; /* BOOTREQUEST */
    dhcp[1] = 1; /* Ethernet */
    dhcp[2] = 6; /* MAC len */
    write_be32(dhcp + 4, ns->xid);
    write_be16(dhcp + 10, 0x8000u); /* Broadcast flag */
    memcpy(dhcp + 28, ns->our_mac, 6);

    /* DHCP magic cookie 99.130.83.99 */
    dhcp[236] = 99; dhcp[237] = 130; dhcp[238] = 83; dhcp[239] = 99;

    size_t opt = 240;
    /* Option 53: DHCP Message Type */
    dhcp[opt++] = 53; dhcp[opt++] = 1; dhcp[opt++] = msg_type;

    if (msg_type == 3 && req_ip_host != 0) { /* DHCPREQUEST */
        dhcp[opt++] = 50; dhcp[opt++] = 4;
        write_be32(dhcp + opt, req_ip_host); opt += 4;
        if (server_ip_host != 0) {
            dhcp[opt++] = 54; dhcp[opt++] = 4;
            write_be32(dhcp + opt, server_ip_host); opt += 4;
        }
    }

    /* Option 55: Parameter Request List (mask, router, DNS) */
    dhcp[opt++] = 55; dhcp[opt++] = 3;
    dhcp[opt++] = 1; dhcp[opt++] = 3; dhcp[opt++] = 6;

    /* End option */
    dhcp[opt++] = 255;

    static const uint8_t bcast_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    return build_eth_ipv4_udp(out, out_cap, ns->our_mac, bcast_mac,
                              0u, 0xFFFFFFFFu, 68u, 67u, dhcp, opt);
}

static uint8_t parse_dhcp_reply(const uint8_t *eth, size_t eth_len, net_state_t *ns) {
    if (eth_len < ETH_HLEN + 20u + 8u + 240u) {
        return 0;
    }
    if (read_be16(eth + 12) != ETH_TYPE_IPV4) {
        return 0;
    }
    const uint8_t *ip = eth + ETH_HLEN;
    uint8_t ihl = (uint8_t)((ip[0] & 0x0Fu) * 4u);
    if (ihl < 20u || ip[9] != 17u || eth_len < ETH_HLEN + ihl + 8u + 240u) {
        return 0;
    }
    const uint8_t *udp = ip + ihl;
    if (read_be16(udp + 2) != 68u) {
        return 0;
    }
    const uint8_t *dhcp = udp + 8;
    size_t dhcp_len = eth_len - (size_t)(dhcp - eth);
    if (dhcp_len < 240u || dhcp[0] != 2u) { /* BOOTREPLY */
        return 0;
    }
    if (read_be32(dhcp + 4) != ns->xid) {
        return 0;
    }
    if (dhcp[236] != 99 || dhcp[237] != 130 || dhcp[238] != 83 || dhcp[239] != 99) {
        return 0;
    }

    uint32_t yiaddr = read_be32(dhcp + 16);
    uint8_t  msg_type = 0;
    uint32_t mask = 0xFFFFFF00u;
    uint32_t router = 0;
    uint32_t dns = 0;
    uint32_t server_id = 0;
    uint32_t lease = 3600u;

    size_t i = 240;
    while (i < dhcp_len) {
        uint8_t code = dhcp[i++];
        if (code == 0) continue;   /* pad */
        if (code == 255) break;    /* end */
        if (i >= dhcp_len) break;
        uint8_t olen = dhcp[i++];
        if (i + olen > dhcp_len) break;

        if (code == 53 && olen == 1) {
            msg_type = dhcp[i];
        } else if (code == 1 && olen == 4) {
            mask = read_be32(dhcp + i);
        } else if (code == 3 && olen >= 4) {
            router = read_be32(dhcp + i);
        } else if (code == 6 && olen >= 4) {
            dns = read_be32(dhcp + i);
        } else if (code == 51 && olen == 4) {
            lease = read_be32(dhcp + i);
        } else if (code == 54 && olen == 4) {
            server_id = read_be32(dhcp + i);
        }
        i += olen;
    }

    if (msg_type == 2) { /* DHCPOFFER */
        ns->has_offer = true;
        ns->offer_ip  = yiaddr;
        ns->server_ip = server_id ? server_id : router;
        ns->subnet_mask = mask;
        ns->gateway_ip  = router ? router : server_id;
        ns->dns_ip      = dns ? dns : ns->gateway_ip;
        ns->lease_sec   = lease;
    } else if (msg_type == 5) { /* DHCPACK */
        ns->configured  = true;
        ns->our_ip      = yiaddr;
        ns->server_ip   = server_id ? server_id : router;
        ns->subnet_mask = mask;
        ns->gateway_ip  = router ? router : server_id;
        ns->dns_ip      = dns ? dns : ns->gateway_ip;
        ns->lease_sec   = lease;
        memcpy(ns->gw_mac, eth + 6, 6);
        ns->has_gw_mac = true;
    }
    return msg_type;
}

static size_t build_arp_packet(uint8_t *out, size_t out_cap,
                               uint16_t opcode,
                               const uint8_t sender_mac[6],
                               uint32_t sender_ip_host,
                               const uint8_t target_mac[6],
                               uint32_t target_ip_host) {
    if (out_cap < ETH_HLEN + 28u) {
        return 0;
    }
    static const uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    memcpy(out + 0, (opcode == 1) ? bcast : target_mac, 6);
    memcpy(out + 6, sender_mac, 6);
    write_be16(out + 12, ETH_TYPE_ARP);

    uint8_t *arp = out + ETH_HLEN;
    write_be16(arp + 0, 1u);             /* HTYPE: Ethernet */
    write_be16(arp + 2, ETH_TYPE_IPV4);  /* PTYPE: IPv4 */
    arp[4] = 6u;                         /* HLEN */
    arp[5] = 4u;                         /* PLEN */
    write_be16(arp + 6, opcode);
    memcpy(arp + 8, sender_mac, 6);
    write_be32(arp + 14, sender_ip_host);
    memcpy(arp + 18, target_mac, 6);
    write_be32(arp + 24, target_ip_host);
    return ETH_HLEN + 28u;
}

static size_t eth_to_utun(uint8_t *out, size_t out_cap,
                          const uint8_t *eth, size_t eth_len) {
    if (eth_len <= ETH_HLEN) {
        return 0;
    }
    uint16_t etype = read_be16(eth + 12);
    uint32_t af = 0;
    if (etype == ETH_TYPE_IPV4) {
        af = (uint32_t)AF_INET;
    } else if (etype == ETH_TYPE_IPV6) {
        af = (uint32_t)AF_INET6;
    } else {
        return 0;
    }
    size_t ip_len = eth_len - ETH_HLEN;
    if (UTUN_AF_HDR_LEN + ip_len > out_cap) {
        return 0;
    }
    write_be32(out, af);
    memcpy(out + UTUN_AF_HDR_LEN, eth + ETH_HLEN, ip_len);
    return UTUN_AF_HDR_LEN + ip_len;
}

static size_t utun_to_eth(uint8_t *out, size_t out_cap,
                          const uint8_t *utun_pkt, size_t utun_len,
                          const uint8_t src_mac[6], const uint8_t dst_mac[6]) {
    if (utun_len <= UTUN_AF_HDR_LEN) {
        return 0;
    }
    uint32_t af = read_be32(utun_pkt);
    uint16_t etype = 0;
    if (af == (uint32_t)AF_INET) {
        etype = ETH_TYPE_IPV4;
    } else if (af == (uint32_t)AF_INET6) {
        etype = ETH_TYPE_IPV6;
    } else {
        return 0;
    }
    size_t ip_len = utun_len - UTUN_AF_HDR_LEN;
    if (ETH_HLEN + ip_len > out_cap) {
        return 0;
    }
    memcpy(out + 0, dst_mac, 6);
    memcpy(out + 6, src_mac, 6);
    write_be16(out + 12, etype);
    memcpy(out + ETH_HLEN, utun_pkt + UTUN_AF_HDR_LEN, ip_len);
    return ETH_HLEN + ip_len;
}

/* ---------- Global Runtime State & Status Reporting ---------- */

static atomic_bool g_stop = false;
static atomic_bool g_reconnect = false;
static bool g_json_status = false;
static bool g_manage_dns  = true;

typedef struct {
    atomic_uint_fast64_t rx_bytes;
    atomic_uint_fast64_t tx_bytes;
    atomic_uint_fast64_t rx_packets;
    atomic_uint_fast64_t tx_packets;
} stats_t;

static stats_t g_stats;

static void handle_signal(int sig) {
    (void)sig;
    atomic_store(&g_stop, true);
}

static void handle_reconnect_signal(int sig) {
    (void)sig;
    atomic_store(&g_reconnect, true);
}

static void emit_status(const char *state, const char *device, const char *iface,
                        const char *ip, const char *gw, const char *dns,
                        uint32_t mtu, uint64_t uptime_sec,
                        uint64_t rx_bps, uint64_t tx_bps,
                        const char *message) {
    if (g_json_status) {
        uint64_t rx_b = atomic_load(&g_stats.rx_bytes);
        uint64_t tx_b = atomic_load(&g_stats.tx_bytes);
        uint64_t rx_p = atomic_load(&g_stats.rx_packets);
        uint64_t tx_p = atomic_load(&g_stats.tx_packets);
        printf("{\"state\":\"%s\",\"device\":\"%s\",\"iface\":\"%s\","
               "\"ip\":\"%s\",\"gateway\":\"%s\",\"dns\":\"%s\","
               "\"mtu\":%u,\"uptime_sec\":%llu,"
               "\"rx_bytes\":%llu,\"tx_bytes\":%llu,"
               "\"rx_packets\":%llu,\"tx_packets\":%llu,"
               "\"rx_bps\":%llu,\"tx_bps\":%llu,"
               "\"message\":\"%s\"}\n",
               state ? state : "",
               device ? device : "",
               iface ? iface : "",
               ip ? ip : "",
               gw ? gw : "",
               dns ? dns : "",
               mtu,
               (unsigned long long)uptime_sec,
               (unsigned long long)rx_b,
               (unsigned long long)tx_b,
               (unsigned long long)rx_p,
               (unsigned long long)tx_p,
               (unsigned long long)rx_bps,
               (unsigned long long)tx_bps,
               message ? message : "");
        fflush(stdout);
    } else {
        if (strcmp(state, "connected") == 0) {
            fprintf(stdout, "[%s] %s | %s (%s -> %s) | ↓ %.2f Mbps ↑ %.2f Mbps\n",
                    state, device ? device : "Android", iface ? iface : "",
                    ip ? ip : "", gw ? gw : "",
                    (double)rx_bps * 8.0 / 1e6,
                    (double)tx_bps * 8.0 / 1e6);
        } else {
            fprintf(stdout, "[%s] %s\n", state, message ? message : "");
        }
        fflush(stdout);
    }
}

/* ---------- IOKit USB RNDIS Device Discovery & I/O ---------- */

typedef struct {
    IOUSBDeviceInterface300    **dev;
    IOUSBInterfaceInterface300 **ctrl_if;
    IOUSBInterfaceInterface300 **data_if;
    uint8_t ctrl_if_num;
    uint8_t bulk_in_pipe;
    uint8_t bulk_out_pipe;
    uint16_t vid;
    uint16_t pid;
    char name[128];
} usb_rndis_t;

static bool is_rndis_class(uint8_t cls, uint8_t sub, uint8_t proto) {
    /* Standard Android RNDIS control interface classes */
    if (cls == 0xE0 && sub == 0x01 && proto == 0x03) return true; /* Wireless RNDIS */
    if (cls == 0xEF && sub == 0x04 && proto == 0x01) return true; /* Misc / IAD RNDIS */
    if (cls == 0x02 && sub == 0x02 && proto == 0xFF) return true; /* CDC ACM Vendor RNDIS */
    return false;
}

static bool is_cdc_ncm_class(uint8_t cls, uint8_t sub) {
    return (cls == 0x02 && sub == 0x0D);
}

static void get_io_device_name(io_service_t svc, char *out, size_t out_len) {
    CFTypeRef ref = IORegistryEntryCreateCFProperty(svc, CFSTR("USB Product Name"),
                                                    kCFAllocatorDefault, 0);
    if (!ref) {
        ref = IORegistryEntryCreateCFProperty(svc, CFSTR("kUSBProductString"),
                                              kCFAllocatorDefault, 0);
    }
    if (ref && CFGetTypeID(ref) == CFStringGetTypeID()) {
        if (CFStringGetCString((CFStringRef)ref, out, (CFIndex)out_len,
                               kCFStringEncodingUTF8)) {
            /* Strip quotes or backslashes for safe JSON */
            for (size_t i = 0; out[i]; i++) {
                if (out[i] == '"' || out[i] == '\\') out[i] = ' ';
            }
            CFRelease(ref);
            return;
        }
    }
    if (ref) CFRelease(ref);
    snprintf(out, out_len, "Android USB Device");
}

static void list_usb_devices(void) {
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    if (!match) {
        fprintf(stderr, "Failed to create IOKit USB matching dict\n");
        return;
    }
    io_iterator_t iter = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) {
        fprintf(stderr, "Failed to enumerate USB services\n");
        return;
    }

    int count = 0;
    io_service_t svc;
    while ((svc = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        char name[128];
        get_io_device_name(svc, name, sizeof(name));

        IOCFPlugInInterface **plug = NULL;
        SInt32 score = 0;
        IOUSBDeviceInterface300 **dev = NULL;
        if (IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID,
                                              kIOCFPlugInInterfaceID, &plug, &score) == KERN_SUCCESS && plug) {
            (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID300),
                                    (LPVOID *)&dev);
            (*plug)->Release(plug);
        }
        if (dev) {
            uint16_t vid = 0, pid = 0;
            (*dev)->GetDeviceVendor(dev, &vid);
            (*dev)->GetDeviceProduct(dev, &pid);
            bool found_rndis = false, found_ncm = false;

            IOUSBFindInterfaceRequest req = {
                .bInterfaceClass    = kIOUSBFindInterfaceDontCare,
                .bInterfaceSubClass = kIOUSBFindInterfaceDontCare,
                .bInterfaceProtocol = kIOUSBFindInterfaceDontCare,
                .bAlternateSetting  = kIOUSBFindInterfaceDontCare,
            };
            io_iterator_t if_iter = IO_OBJECT_NULL;
            if ((*dev)->CreateInterfaceIterator(dev, &req, &if_iter) == KERN_SUCCESS) {
                io_service_t if_svc;
                while ((if_svc = IOIteratorNext(if_iter)) != IO_OBJECT_NULL) {
                    IOCFPlugInInterface **if_plug = NULL;
                    IOUSBInterfaceInterface300 **iface = NULL;
                    if (IOCreatePlugInInterfaceForService(if_svc, kIOUSBInterfaceUserClientTypeID,
                                                          kIOCFPlugInInterfaceID, &if_plug, &score) == KERN_SUCCESS && if_plug) {
                        (*if_plug)->QueryInterface(if_plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300),
                                                   (LPVOID *)&iface);
                        (*if_plug)->Release(if_plug);
                    }
                    if (iface) {
                        uint8_t cls = 0, sub = 0, proto = 0;
                        (*iface)->GetInterfaceClass(iface, &cls);
                        (*iface)->GetInterfaceSubClass(iface, &sub);
                        (*iface)->GetInterfaceProtocol(iface, &proto);
                        if (is_rndis_class(cls, sub, proto)) found_rndis = true;
                        if (is_cdc_ncm_class(cls, sub)) found_ncm = true;
                        (*iface)->Release(iface);
                    }
                    IOObjectRelease(if_svc);
                }
                IOObjectRelease(if_iter);
            }

            if (g_json_status) {
                printf("{\"vid\":\"0x%04x\",\"pid\":\"0x%04x\",\"name\":\"%s\","
                       "\"rndis\":%s,\"ncm\":%s}\n",
                       vid, pid, name,
                       found_rndis ? "true" : "false",
                       found_ncm ? "true" : "false");
            } else {
                printf("  %04x:%04x  %-32s %s%s\n",
                       vid, pid, name,
                       found_rndis ? "[RNDIS - Supported]" : "",
                       found_ncm ? "[CDC-NCM - Native macOS]" : "");
            }
            count++;
            (*dev)->Release(dev);
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(iter);
    if (!g_json_status && count == 0) {
        printf("  No USB devices detected.\n");
    }
}

static void usb_rndis_close(usb_rndis_t *u) {
    if (u->data_if) {
        (*u->data_if)->USBInterfaceClose(u->data_if);
        (*u->data_if)->Release(u->data_if);
        u->data_if = NULL;
    }
    if (u->ctrl_if) {
        (*u->ctrl_if)->USBInterfaceClose(u->ctrl_if);
        (*u->ctrl_if)->Release(u->ctrl_if);
        u->ctrl_if = NULL;
    }
    if (u->dev) {
        (*u->dev)->USBDeviceClose(u->dev);
        (*u->dev)->Release(u->dev);
        u->dev = NULL;
    }
}

static bool usb_rndis_find_and_open(usb_rndis_t *u) {
    memset(u, 0, sizeof(*u));
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    if (!match) return false;

    io_iterator_t iter = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) {
        return false;
    }

    bool opened = false;
    io_service_t svc;
    while (!opened && (svc = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        IOCFPlugInInterface **plug = NULL;
        SInt32 score = 0;
        IOUSBDeviceInterface300 **dev = NULL;
        if (IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID,
                                              kIOCFPlugInInterfaceID, &plug, &score) == KERN_SUCCESS && plug) {
            (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID300),
                                    (LPVOID *)&dev);
            (*plug)->Release(plug);
        }
        if (!dev) {
            IOObjectRelease(svc);
            continue;
        }

        IOUSBFindInterfaceRequest req = {
            .bInterfaceClass    = kIOUSBFindInterfaceDontCare,
            .bInterfaceSubClass = kIOUSBFindInterfaceDontCare,
            .bInterfaceProtocol = kIOUSBFindInterfaceDontCare,
            .bAlternateSetting  = kIOUSBFindInterfaceDontCare,
        };
        io_iterator_t if_iter = IO_OBJECT_NULL;
        bool has_rndis_ctrl = false;
        bool has_cdc_data   = false;
        if ((*dev)->CreateInterfaceIterator(dev, &req, &if_iter) == KERN_SUCCESS) {
            io_service_t if_svc;
            while ((if_svc = IOIteratorNext(if_iter)) != IO_OBJECT_NULL) {
                IOCFPlugInInterface **if_plug = NULL;
                IOUSBInterfaceInterface300 **iface = NULL;
                if (IOCreatePlugInInterfaceForService(if_svc, kIOUSBInterfaceUserClientTypeID,
                                                      kIOCFPlugInInterfaceID, &if_plug, &score) == KERN_SUCCESS && if_plug) {
                    (*if_plug)->QueryInterface(if_plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300),
                                               (LPVOID *)&iface);
                    (*if_plug)->Release(if_plug);
                }
                if (iface) {
                    uint8_t cls = 0, sub = 0, proto = 0;
                    (*iface)->GetInterfaceClass(iface, &cls);
                    (*iface)->GetInterfaceSubClass(iface, &sub);
                    (*iface)->GetInterfaceProtocol(iface, &proto);
                    if (is_rndis_class(cls, sub, proto)) has_rndis_ctrl = true;
                    if (cls == 0x0A) has_cdc_data = true;
                    (*iface)->Release(iface);
                }
                IOObjectRelease(if_svc);
            }
            IOObjectRelease(if_iter);
        }

        if (!has_rndis_ctrl || !has_cdc_data) {
            (*dev)->Release(dev);
            IOObjectRelease(svc);
            continue;
        }

        get_io_device_name(svc, u->name, sizeof(u->name));
        (*dev)->GetDeviceVendor(dev, &u->vid);
        (*dev)->GetDeviceProduct(dev, &u->pid);

        IOReturn kr = (*dev)->USBDeviceOpenSeize(dev);
        if (kr != kIOReturnSuccess) {
            kr = (*dev)->USBDeviceOpen(dev);
        }
        if (kr != kIOReturnSuccess) {
            (*dev)->Release(dev);
            IOObjectRelease(svc);
            continue;
        }

        u->dev = dev;

        /* Ensure configuration 1 is active */
        uint8_t num_cfg = 0;
        (*dev)->GetNumberOfConfigurations(dev, &num_cfg);
        if (num_cfg > 0) {
            IOUSBConfigurationDescriptorPtr cfg_desc = NULL;
            if ((*dev)->GetConfigurationDescriptorPtr(dev, 0, &cfg_desc) == kIOReturnSuccess && cfg_desc) {
                (*dev)->SetConfiguration(dev, cfg_desc->bConfigurationValue);
            }
        }

        if ((*dev)->CreateInterfaceIterator(dev, &req, &if_iter) == KERN_SUCCESS) {
            io_service_t if_svc;
            while ((if_svc = IOIteratorNext(if_iter)) != IO_OBJECT_NULL) {
                IOCFPlugInInterface **if_plug = NULL;
                IOUSBInterfaceInterface300 **iface = NULL;
                if (IOCreatePlugInInterfaceForService(if_svc, kIOUSBInterfaceUserClientTypeID,
                                                      kIOCFPlugInInterfaceID, &if_plug, &score) == KERN_SUCCESS && if_plug) {
                    (*if_plug)->QueryInterface(if_plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300),
                                               (LPVOID *)&iface);
                    (*if_plug)->Release(if_plug);
                }
                if (iface) {
                    uint8_t cls = 0, sub = 0, proto = 0, if_num = 0;
                    (*iface)->GetInterfaceClass(iface, &cls);
                    (*iface)->GetInterfaceSubClass(iface, &sub);
                    (*iface)->GetInterfaceProtocol(iface, &proto);
                    (*iface)->GetInterfaceNumber(iface, &if_num);

                    if (!u->ctrl_if && is_rndis_class(cls, sub, proto)) {
                        if ((*iface)->USBInterfaceOpen(iface) == kIOReturnSuccess) {
                            u->ctrl_if = iface;
                            u->ctrl_if_num = if_num;
                            iface = NULL;
                        }
                    } else if (!u->data_if && cls == 0x0A) {
                        if ((*iface)->USBInterfaceOpen(iface) == kIOReturnSuccess) {
                            uint8_t num_eps = 0;
                            (*iface)->GetNumEndpoints(iface, &num_eps);
                            uint8_t bin = 0, bout = 0;
                            for (uint8_t p = 1; p <= num_eps; p++) {
                                uint8_t dir = 0, num = 0, xfer = 0, interval = 0;
                                uint16_t maxpkt = 0;
                                if ((*iface)->GetPipeProperties(iface, p, &dir, &num, &xfer,
                                                                &maxpkt, &interval) == kIOReturnSuccess) {
                                    if (xfer == kUSBBulk && dir == kUSBIn)  bin = p;
                                    if (xfer == kUSBBulk && dir == kUSBOut) bout = p;
                                }
                            }
                            if (bin && bout) {
                                u->data_if = iface;
                                u->bulk_in_pipe = bin;
                                u->bulk_out_pipe = bout;
                                iface = NULL;
                            } else {
                                (*iface)->USBInterfaceClose(iface);
                            }
                        }
                    }
                    if (iface) (*iface)->Release(iface);
                }
                IOObjectRelease(if_svc);
            }
            IOObjectRelease(if_iter);
        }

        if (u->ctrl_if && u->data_if) {
            opened = true;
        } else {
            usb_rndis_close(u);
        }
        IOObjectRelease(svc);
    }

    IOObjectRelease(iter);
    return opened;
}

static bool rndis_ctrl_send(usb_rndis_t *u, uint8_t *buf, uint16_t len) {
    IOUSBDevRequest req;
    memset(&req, 0, sizeof(req));
    req.bmRequestType = USBmakebmRequestType(kUSBOut, kUSBClass, kUSBInterface);
    req.bRequest      = USB_CDC_SEND_ENCAPSULATED_CMD;
    req.wValue        = 0;
    req.wIndex        = u->ctrl_if_num;
    req.wLength       = len;
    req.pData         = buf;
    return ((*u->ctrl_if)->ControlRequest(u->ctrl_if, 0, &req) == kIOReturnSuccess);
}

static int rndis_ctrl_recv(usb_rndis_t *u, uint8_t *buf, uint16_t cap) {
    for (int attempt = 0; attempt < 25; attempt++) {
        IOUSBDevRequest req;
        memset(&req, 0, sizeof(req));
        req.bmRequestType = USBmakebmRequestType(kUSBIn, kUSBClass, kUSBInterface);
        req.bRequest      = USB_CDC_GET_ENCAPSULATED_RESP;
        req.wValue        = 0;
        req.wIndex        = u->ctrl_if_num;
        req.wLength       = cap;
        req.pData         = buf;
        IOReturn kr = (*u->ctrl_if)->ControlRequest(u->ctrl_if, 0, &req);
        if (kr == kIOReturnSuccess && req.wLenDone >= 8) {
            return (int)req.wLenDone;
        }
        usleep(10000);
    }
    return -1;
}

static uint32_t g_req_id = 1;

static void rndis_halt_device(usb_rndis_t *u) {
    if (!u || !u->ctrl_if) return;
    uint8_t tx[12];
    memset(tx, 0, sizeof(tx));
    write_le32(tx + 0, RNDIS_MSG_HALT);
    write_le32(tx + 4, 12u);
    write_le32(tx + 8, g_req_id++);
    (void)rndis_ctrl_send(u, tx, sizeof(tx));
}

static bool rndis_init_device(usb_rndis_t *u, uint32_t *out_mtu) {
    uint8_t tx[256], rx[1024];

    /* 1. REMOTE_NDIS_INITIALIZE_MSG */
    memset(tx, 0, 24);
    write_le32(tx + 0,  RNDIS_MSG_INIT);
    write_le32(tx + 4,  24u);
    write_le32(tx + 8,  g_req_id++);
    write_le32(tx + 12, RNDIS_MAJOR_VERSION);
    write_le32(tx + 16, RNDIS_MINOR_VERSION);
    write_le32(tx + 20, RNDIS_MAX_TRANSFER_SZ);

    if (!rndis_ctrl_send(u, tx, 24)) return false;
    int n = rndis_ctrl_recv(u, rx, sizeof(rx));
    if (n < 52 || read_le32(rx) != RNDIS_MSG_INIT_C ||
        read_le32(rx + 12) != RNDIS_STATUS_SUCCESS) {
        return false;
    }

    uint32_t max_transfer = read_le32(rx + 28);
    if (out_mtu) {
        *out_mtu = (max_transfer >= 1500) ? 1500u : 1400u;
    }

    /* 2. Query OID_GEN_MAXIMUM_FRAME_SIZE */
    memset(tx, 0, 28);
    write_le32(tx + 0,  RNDIS_MSG_QUERY);
    write_le32(tx + 4,  28u);
    write_le32(tx + 8,  g_req_id++);
    write_le32(tx + 12, OID_GEN_MAXIMUM_FRAME_SIZE);
    write_le32(tx + 16, 0u);
    write_le32(tx + 20, 0u);
    write_le32(tx + 24, 0u);
    if (rndis_ctrl_send(u, tx, 28)) {
        n = rndis_ctrl_recv(u, rx, sizeof(rx));
        if (n >= 28 && read_le32(rx) == RNDIS_MSG_QUERY_C &&
            read_le32(rx + 12) == RNDIS_STATUS_SUCCESS && out_mtu) {
            uint32_t buflen = read_le32(rx + 16);
            uint32_t bufoff = read_le32(rx + 20);
            if (buflen == 4 && 8u + bufoff + 4u <= (uint32_t)n) {
                uint32_t frame_sz = read_le32(rx + 8u + bufoff);
                if (frame_sz >= 576 && frame_sz <= 1500) *out_mtu = frame_sz;
            }
        }
    }

    /* 3. Set OID_GEN_CURRENT_PACKET_FILTER */
    uint32_t filter = RNDIS_FILTER_DIRECTED | RNDIS_FILTER_BROADCAST |
                      RNDIS_FILTER_MULTICAST | RNDIS_FILTER_ALL_MULTI;
    memset(tx, 0, 32);
    write_le32(tx + 0,  RNDIS_MSG_SET);
    write_le32(tx + 4,  32u);
    write_le32(tx + 8,  g_req_id++);
    write_le32(tx + 12, OID_GEN_CURRENT_PACKET_FILTER);
    write_le32(tx + 16, 4u);
    write_le32(tx + 20, 20u); /* offset from byte 8 */
    write_le32(tx + 24, 0u);
    write_le32(tx + 28, filter);
    if (!rndis_ctrl_send(u, tx, 32)) return false;
    n = rndis_ctrl_recv(u, rx, sizeof(rx));
    if (n < 16 || read_le32(rx) != RNDIS_MSG_SET_C ||
        read_le32(rx + 12) != RNDIS_STATUS_SUCCESS) {
        return false;
    }

    return true;
}

static bool usb_bulk_write(usb_rndis_t *u, uint8_t *buf, uint32_t len) {
    IOReturn kr = (*u->data_if)->WritePipeTO(u->data_if, u->bulk_out_pipe,
                                             buf, len, 500, 1000);
    if (kr == kIOUSBPipeStalled) {
        (*u->data_if)->ClearPipeStallBothEnds(u->data_if, u->bulk_out_pipe);
        return false;
    }
    return (kr == kIOReturnSuccess);
}

static IOReturn usb_bulk_read(usb_rndis_t *u, uint8_t *buf, uint32_t *len_io) {
    IOReturn kr = (*u->data_if)->ReadPipeTO(u->data_if, u->bulk_in_pipe,
                                            buf, len_io, 100, 200);
    if (kr == kIOUSBPipeStalled) {
        (*u->data_if)->ClearPipeStallBothEnds(u->data_if, u->bulk_in_pipe);
    }
    return kr;
}

/* ---------- macOS utun & Route Management ---------- */

static int utun_open(char *ifname_out, size_t ifname_cap) {
    int fd = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
    if (fd < 0) return -1;

    struct ctl_info info;
    memset(&info, 0, sizeof(info));
    strlcpy(info.ctl_name, UTUN_CONTROL_NAME, sizeof(info.ctl_name));
    if (ioctl(fd, CTLIOCGINFO, &info) < 0) {
        close(fd);
        return -1;
    }

    struct sockaddr_ctl sc;
    memset(&sc, 0, sizeof(sc));
    sc.sc_len     = sizeof(sc);
    sc.sc_family  = AF_SYSTEM;
    sc.ss_sysaddr = AF_SYS_CONTROL;
    sc.sc_id      = info.ctl_id;
    sc.sc_unit    = 0; /* auto-assign free utunN */

    if (connect(fd, (struct sockaddr *)&sc, sizeof(sc)) < 0) {
        close(fd);
        return -1;
    }

    socklen_t optlen = (socklen_t)ifname_cap;
    if (getsockopt(fd, SYSPROTO_CONTROL, UTUN_OPT_IFNAME, ifname_out, &optlen) < 0) {
        close(fd);
        return -1;
    }

    /* Tune utun socket buffers to 4 MB so fast 5G bursts never drop packets */
    int sockbuf = 4 * 1024 * 1024;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sockbuf, sizeof(sockbuf));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sockbuf, sizeof(sockbuf));
    return fd;
}

static bool configure_routes_and_if(const char *ifname, uint32_t ip, uint32_t gw,
                                    uint32_t dns, uint32_t mtu) {
    char ip_s[32], gw_s[32], dns_s[32], cmd[1024];
    ip_to_str(ip, ip_s, sizeof(ip_s));
    ip_to_str(gw, gw_s, sizeof(gw_s));
    ip_to_str(dns, dns_s, sizeof(dns_s));

    snprintf(cmd, sizeof(cmd),
             "/sbin/ifconfig %s inet %s %s mtu %u up",
             ifname, ip_s, gw_s, mtu);
    if (system(cmd) != 0) return false;

    /* Non-destructive split default routes */
    snprintf(cmd, sizeof(cmd),
             "/sbin/route -n add -net 0.0.0.0/1 -interface %s >/dev/null 2>&1", ifname);
    (void)system(cmd);
    snprintf(cmd, sizeof(cmd),
             "/sbin/route -n add -net 128.0.0.0/1 -interface %s >/dev/null 2>&1", ifname);
    (void)system(cmd);

    if (g_manage_dns && dns != 0) {
        /* Register MacAndroidTether as a macOS Dynamic Store IPv4 + DNS service
         * AND publish PrimaryInterface/PrimaryService so Safari, Chrome, and
         * Network.framework apps recognize the Mac as online even when Wi-Fi is OFF. */
        snprintf(cmd, sizeof(cmd),
                 "/usr/sbin/scutil >/dev/null 2>&1 <<EOF\n"
                 "d.init\n"
                 "d.add Addresses * %s\n"
                 "d.add DestAddresses * %s\n"
                 "d.add InterfaceName %s\n"
                 "set State:/Network/Service/MacAndroidTether/IPv4\n"
                 "d.init\n"
                 "d.add ServerAddresses * %s 1.1.1.1 8.8.8.8\n"
                 "d.add SupplementalMatchDomains * \"\"\n"
                 "set State:/Network/Service/MacAndroidTether/DNS\n"
                 "d.init\n"
                 "d.add PrimaryInterface %s\n"
                 "d.add PrimaryService MacAndroidTether\n"
                 "d.add Router %s\n"
                 "set State:/Network/Global/IPv4\n"
                 "quit\n"
                 "EOF",
                 ip_s, gw_s, ifname, dns_s, ifname, gw_s);
        (void)system(cmd);
    }
    return true;
}

static void cleanup_routes(const char *ifname) {
    if (ifname && ifname[0]) {
        char cmd[256];
        snprintf(cmd, sizeof(cmd),
                 "/sbin/route -n delete -net 0.0.0.0/1 -interface %s >/dev/null 2>&1", ifname);
        (void)system(cmd);
        snprintf(cmd, sizeof(cmd),
                 "/sbin/route -n delete -net 128.0.0.0/1 -interface %s >/dev/null 2>&1", ifname);
        (void)system(cmd);
    }
    if (g_manage_dns) {
        (void)system(
            "/usr/sbin/scutil >/dev/null 2>&1 <<EOF\n"
            "remove State:/Network/Service/MacAndroidTether/IPv4\n"
            "remove State:/Network/Service/MacAndroidTether/DNS\n"
            "remove State:/Network/Global/IPv4\n"
            "quit\n"
            "EOF");
    }
}

/* ---------- Forwarding Context ---------- */

typedef struct {
    usb_rndis_t *usb;
    net_state_t *ns;
    int          utun_fd;
    uint8_t      tx_eth[MAX_ETH_FRAME];
    uint8_t      tx_usb[USB_TX_BUF_SZ];
    uint8_t      utun_pkt[MAX_ETH_FRAME];
} bridge_ctx_t;

static void on_rx_ethernet(const uint8_t *eth, size_t eth_len, void *opaque) {
    bridge_ctx_t *bc = (bridge_ctx_t *)opaque;
    if (eth_len < ETH_HLEN) return;

    uint16_t etype = read_be16(eth + 12);
    if (etype == ETH_TYPE_ARP && eth_len >= ETH_HLEN + 28u) {
        const uint8_t *arp = eth + ETH_HLEN;
        uint16_t op = read_be16(arp + 6);
        uint32_t spa = read_be32(arp + 14);
        uint32_t tpa = read_be32(arp + 24);
        if (op == 1u && bc->ns->our_ip != 0 && tpa == bc->ns->our_ip) {
            /* ARP Request for our IP -> reply */
            size_t elen = build_arp_packet(bc->tx_eth, sizeof(bc->tx_eth), 2u,
                                           bc->ns->our_mac, bc->ns->our_ip,
                                           arp + 8, spa);
            size_t ulen = rndis_wrap_ethernet(bc->tx_usb, sizeof(bc->tx_usb),
                                              bc->tx_eth, elen);
            if (ulen > 0) (void)usb_bulk_write(bc->usb, bc->tx_usb, (uint32_t)ulen);
        } else if (op == 2u && spa == bc->ns->gateway_ip) {
            memcpy(bc->ns->gw_mac, arp + 8, 6);
            bc->ns->has_gw_mac = true;
        }
        return;
    }

    if (!bc->ns->configured) {
        (void)parse_dhcp_reply(eth, eth_len, bc->ns);
        return;
    }

    if (bc->utun_fd >= 0) {
        size_t ulen = eth_to_utun(bc->utun_pkt, sizeof(bc->utun_pkt), eth, eth_len);
        if (ulen > 0) {
            ssize_t w = write(bc->utun_fd, bc->utun_pkt, ulen);
            if (w > 0) {
                atomic_fetch_add(&g_stats.rx_bytes, (uint64_t)w);
                atomic_fetch_add(&g_stats.rx_packets, 1);
            }
        }
    }
}

typedef struct {
    bridge_ctx_t *bc;
    atomic_bool   session_alive;
} tx_thread_arg_t;

static void *utun_to_usb_thread(void *arg) {
    tx_thread_arg_t *ta = (tx_thread_arg_t *)arg;
    bridge_ctx_t *bc = ta->bc;
    uint8_t in_buf[MAX_ETH_FRAME];
    uint8_t eth_buf[MAX_ETH_FRAME];
    uint8_t usb_buf[USB_TX_BUF_SZ];

    /* Set non-blocking for fast multi-packet batch draining after poll() */
    int flags = fcntl(bc->utun_fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(bc->utun_fd, F_SETFL, flags | O_NONBLOCK);
    }

    static const uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

    while (!atomic_load(&g_stop) && !atomic_load(&g_reconnect) && atomic_load(&ta->session_alive)) {
        struct pollfd pfd = { .fd = bc->utun_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 100);
        if (pr <= 0) continue;

        /* Batch up to TX_BATCH_MAX outbound frames into one USB Bulk OUT transfer */
        size_t batch_len = 0;
        size_t batch_bytes = 0;
        uint32_t batch_pkts = 0;

        while (batch_pkts < TX_BATCH_MAX &&
               batch_len + RNDIS_PKT_HDR_LEN + MAX_ETH_FRAME <= sizeof(usb_buf)) {
            ssize_t n = read(bc->utun_fd, in_buf, sizeof(in_buf));
            if (n <= 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                break;
            }
            if (n <= (ssize_t)UTUN_AF_HDR_LEN) continue;

            const uint8_t *dst_mac = bc->ns->has_gw_mac ? bc->ns->gw_mac : bcast;
            size_t elen = utun_to_eth(eth_buf, sizeof(eth_buf), in_buf, (size_t)n,
                                      bc->ns->our_mac, dst_mac);
            if (elen == 0) continue;

            size_t ulen = rndis_wrap_ethernet(usb_buf + batch_len,
                                              sizeof(usb_buf) - batch_len,
                                              eth_buf, elen);
            if (ulen == 0) break;

            batch_len   += ulen;
            batch_bytes += (size_t)n;
            batch_pkts++;
        }

        if (batch_len == 0) continue;

        if (usb_bulk_write(bc->usb, usb_buf, (uint32_t)batch_len)) {
            atomic_fetch_add(&g_stats.tx_bytes, (uint64_t)batch_bytes);
            atomic_fetch_add(&g_stats.tx_packets, (uint64_t)batch_pkts);
        } else if (atomic_load(&g_stop) || atomic_load(&g_reconnect)) {
            break;
        }
    }
    return NULL;
}

/* ---------- Pipelined Multi-URB Async USB RX Ring ---------- */

typedef struct rx_ring_s rx_ring_t;

typedef struct {
    rx_ring_t *ring;
    uint8_t    buf[USB_RX_BUF_SZ];
    bool       in_flight;
} rx_slot_t;

struct rx_ring_s {
    bridge_ctx_t   *bc;
    rx_slot_t       slots[RX_RING_SLOTS];
    atomic_int      active_count;
    atomic_bool     dead;
    CFRunLoopRef    rl;
    uint64_t        conn_start_ms;
    uint64_t        last_stat_ms;
    uint64_t        last_rx_bytes;
    uint64_t        last_tx_bytes;
    char            ip_s[32];
    char            gw_s[32];
    char            dns_s[32];
    char            ifname[IFNAMSIZ];
    uint32_t        mtu;
};

static void rx_async_cb(void *refcon, IOReturn result, void *arg0);

static void rx_submit_slot(rx_slot_t *slot) {
    rx_ring_t *ring = slot->ring;
    if (atomic_load(&g_stop) || atomic_load(&g_reconnect) || atomic_load(&ring->dead)) {
        slot->in_flight = false;
        return;
    }
    usb_rndis_t *u = ring->bc->usb;
    atomic_fetch_add(&ring->active_count, 1);
    slot->in_flight = true;
    IOReturn kr = (*u->data_if)->ReadPipeAsync(u->data_if, u->bulk_in_pipe,
                                               slot->buf, USB_RX_BUF_SZ,
                                               rx_async_cb, slot);
    if (kr != kIOReturnSuccess) {
        slot->in_flight = false;
        atomic_fetch_sub(&ring->active_count, 1);
        atomic_store(&ring->dead, true);
        if (ring->rl) CFRunLoopStop(ring->rl);
    }
}

static void rx_async_cb(void *refcon, IOReturn result, void *arg0) {
    rx_slot_t *slot = (rx_slot_t *)refcon;
    rx_ring_t *ring = slot->ring;
    size_t n = (size_t)(uintptr_t)arg0;

    slot->in_flight = false;
    atomic_fetch_sub(&ring->active_count, 1);

    if (result == kIOReturnSuccess && n > 0) {
        rndis_parse_batch(slot->buf, n, on_rx_ethernet, ring->bc);
        rx_submit_slot(slot);
        return;
    }

    if (result == kIOUSBPipeStalled && !atomic_load(&g_stop) && !atomic_load(&g_reconnect)) {
        usb_rndis_t *u = ring->bc->usb;
        (*u->data_if)->ClearPipeStallBothEnds(u->data_if, u->bulk_in_pipe);
        rx_submit_slot(slot);
        return;
    }

    if (result == kIOReturnAborted || atomic_load(&g_stop) || atomic_load(&g_reconnect)) {
        if (ring->rl && atomic_load(&ring->active_count) == 0) {
            CFRunLoopStop(ring->rl);
        }
        return;
    }

    /* Fatal USB disconnect or hardware error */
    atomic_store(&ring->dead, true);
    if (ring->rl) CFRunLoopStop(ring->rl);
}

static void rx_timer_cb(CFRunLoopTimerRef timer, void *info) {
    (void)timer;
    rx_ring_t *ring = (rx_ring_t *)info;

    if (atomic_load(&g_stop) || atomic_load(&g_reconnect) || atomic_load(&ring->dead)) {
        usb_rndis_t *u = ring->bc->usb;
        (*u->data_if)->AbortPipe(u->data_if, u->bulk_in_pipe);
        if (ring->rl) CFRunLoopStop(ring->rl);
        return;
    }

    uint64_t t = now_ms();
    if (t - ring->last_stat_ms >= 1000ULL) {
        uint64_t dt_ms = t - ring->last_stat_ms;
        uint64_t cur_rx = atomic_load(&g_stats.rx_bytes);
        uint64_t cur_tx = atomic_load(&g_stats.tx_bytes);
        uint64_t rx_bps = ((cur_rx - ring->last_rx_bytes) * 1000ULL) / dt_ms;
        uint64_t tx_bps = ((cur_tx - ring->last_tx_bytes) * 1000ULL) / dt_ms;
        ring->last_rx_bytes = cur_rx;
        ring->last_tx_bytes = cur_tx;
        ring->last_stat_ms  = t;
        emit_status("connected", ring->bc->usb->name, ring->ifname,
                    ring->ip_s, ring->gw_s, ring->dns_s, ring->mtu,
                    (t - ring->conn_start_ms) / 1000ULL, rx_bps, tx_bps,
                    "USB tethering active");
    }
}

static bool run_dhcp_handshake(bridge_ctx_t *bc) {
    uint8_t rx_buf[USB_RX_BUF_SZ];
    uint32_t start = (uint32_t)(now_ms() & 0xFFFFFFFFu);
    bc->ns->xid = start ^ 0x5A3C9E11u;
    bc->ns->configured = false;
    bc->ns->has_offer  = false;

    for (int attempt = 0; attempt < 5 && !atomic_load(&g_stop); attempt++) {
        size_t elen = build_dhcp_packet(bc->tx_eth, sizeof(bc->tx_eth),
                                        bc->ns, 1 /* DISCOVER */, 0, 0);
        size_t ulen = rndis_wrap_ethernet(bc->tx_usb, sizeof(bc->tx_usb),
                                          bc->tx_eth, elen);
        if (ulen == 0 || !usb_bulk_write(bc->usb, bc->tx_usb, (uint32_t)ulen)) {
            return false;
        }

        uint64_t deadline = now_ms() + 1800ULL;
        while (now_ms() < deadline && !atomic_load(&g_stop)) {
            uint32_t rlen = sizeof(rx_buf);
            IOReturn kr = usb_bulk_read(bc->usb, rx_buf, &rlen);
            if (kr == kIOReturnSuccess && rlen > 0) {
                rndis_parse_batch(rx_buf, rlen, on_rx_ethernet, bc);
                if (bc->ns->has_offer) break;
            } else if (kr != kIOUSBTransactionTimeout && kr != kIOReturnSuccess) {
                return false;
            }
        }
        if (bc->ns->has_offer) break;
    }

    if (!bc->ns->has_offer) return false;

    for (int attempt = 0; attempt < 5 && !atomic_load(&g_stop); attempt++) {
        size_t elen = build_dhcp_packet(bc->tx_eth, sizeof(bc->tx_eth),
                                        bc->ns, 3 /* REQUEST */,
                                        bc->ns->offer_ip, bc->ns->server_ip);
        size_t ulen = rndis_wrap_ethernet(bc->tx_usb, sizeof(bc->tx_usb),
                                          bc->tx_eth, elen);
        if (ulen == 0 || !usb_bulk_write(bc->usb, bc->tx_usb, (uint32_t)ulen)) {
            return false;
        }

        uint64_t deadline = now_ms() + 1800ULL;
        while (now_ms() < deadline && !atomic_load(&g_stop)) {
            uint32_t rlen = sizeof(rx_buf);
            IOReturn kr = usb_bulk_read(bc->usb, rx_buf, &rlen);
            if (kr == kIOReturnSuccess && rlen > 0) {
                rndis_parse_batch(rx_buf, rlen, on_rx_ethernet, bc);
                if (bc->ns->configured) return true;
            } else if (kr != kIOUSBTransactionTimeout && kr != kIOReturnSuccess) {
                return false;
            }
        }
    }
    return bc->ns->configured;
}

/* ---------- Self-Test Mode (no root or hardware required) ---------- */

static int run_selftest(void) {
    int passed = 0;
    uint8_t eth[MAX_ETH_FRAME], usb[USB_TX_BUF_SZ], utun[MAX_ETH_FRAME], out_eth[MAX_ETH_FRAME];

    /* 1. Test DHCP Discover framing + RNDIS wrap + batch parse */
    net_state_t ns;
    memset(&ns, 0, sizeof(ns));
    ns.xid = 0x12345678u;
    uint8_t mac[6] = {0x02, 0x54, 0x48, 0x10, 0x20, 0x30};
    memcpy(ns.our_mac, mac, 6);

    size_t dlen = build_dhcp_packet(eth, sizeof(eth), &ns, 1, 0, 0);
    if (dlen < ETH_HLEN + 20 + 8 + 240) {
        fprintf(stderr, "FAIL: DHCP Discover too short (%zu)\n", dlen);
        return 1;
    }
    size_t rlen1 = rndis_wrap_ethernet(usb, sizeof(usb), eth, dlen);
    size_t rlen2 = rndis_wrap_ethernet(usb + rlen1, sizeof(usb) - rlen1, eth, dlen);
    if (rlen1 == 0 || rlen2 == 0) {
        fprintf(stderr, "FAIL: RNDIS wrap failed\n");
        return 1;
    }
    size_t batch_count = rndis_parse_batch(usb, rlen1 + rlen2, NULL, NULL);
    if (batch_count != 2) {
        fprintf(stderr, "FAIL: Expected 2 frames in RNDIS batch, got %zu\n", batch_count);
        return 1;
    }
    passed++;

    /* 2. Test Ethernet <-> utun conversion (IPv4) */
    uint8_t ip_sample[28];
    memset(ip_sample, 0, sizeof(ip_sample));
    ip_sample[0] = 0x45;
    write_be16(ip_sample + 2, 28);
    memcpy(eth, mac, 6);
    memcpy(eth + 6, mac, 6);
    write_be16(eth + 12, ETH_TYPE_IPV4);
    memcpy(eth + ETH_HLEN, ip_sample, sizeof(ip_sample));

    size_t ulen = eth_to_utun(utun, sizeof(utun), eth, ETH_HLEN + sizeof(ip_sample));
    if (ulen != UTUN_AF_HDR_LEN + sizeof(ip_sample) || read_be32(utun) != (uint32_t)AF_INET) {
        fprintf(stderr, "FAIL: eth_to_utun IPv4 conversion\n");
        return 1;
    }
    size_t back_len = utun_to_eth(out_eth, sizeof(out_eth), utun, ulen, mac, mac);
    if (back_len != ETH_HLEN + sizeof(ip_sample) ||
        read_be16(out_eth + 12) != ETH_TYPE_IPV4) {
        fprintf(stderr, "FAIL: utun_to_eth IPv4 conversion\n");
        return 1;
    }
    passed++;

    /* 3. Test ARP request build */
    uint8_t zero_mac[6] = {0};
    size_t alen = build_arp_packet(eth, sizeof(eth), 1, mac, 0xC0A82A02u, zero_mac, 0xC0A82A81u);
    if (alen != ETH_HLEN + 28u || read_be16(eth + 12) != ETH_TYPE_ARP) {
        fprintf(stderr, "FAIL: ARP packet build\n");
        return 1;
    }
    passed++;

    /* 4. Test IPv4 header checksum verification */
    uint8_t ip_hdr[20];
    memset(ip_hdr, 0, sizeof(ip_hdr));
    ip_hdr[0] = 0x45;
    write_be16(ip_hdr + 2, 40);
    ip_hdr[8] = 64;
    ip_hdr[9] = 17;
    write_be32(ip_hdr + 12, 0xC0A82A02u);
    write_be32(ip_hdr + 16, 0xC0A82A81u);
    write_be16(ip_hdr + 10, inet_checksum(ip_hdr, 20));
    if (inet_checksum(ip_hdr, 20) != 0) {
        fprintf(stderr, "FAIL: IPv4 checksum verification\n");
        return 1;
    }
    passed++;

    printf("SELFTEST OK (%d/4 suites passed)\n", passed);
    return 0;
}

/* ---------- Main Entry Point ---------- */

static void usage(const char *prog) {
    printf("Usage: %s [options]\n"
           "  --list         List USB devices and highlight RNDIS / CDC-NCM phones\n"
           "  --selftest     Run offline protocol unit tests (no root required)\n"
           "  --json-status  Emit live JSON status lines for GUI integration\n"
           "  --no-dns       Do not modify macOS Wi-Fi DNS servers\n"
           "  --help         Show this help\n", prog);
}

int main(int argc, char **argv) {
    bool do_list = false;
    bool do_selftest = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--list") == 0) {
            do_list = true;
        } else if (strcmp(argv[i], "--selftest") == 0) {
            do_selftest = true;
        } else if (strcmp(argv[i], "--json-status") == 0) {
            g_json_status = true;
        } else if (strcmp(argv[i], "--no-dns") == 0) {
            g_manage_dns = false;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }

    if (do_selftest) {
        return run_selftest();
    }
    if (do_list) {
        list_usb_devices();
        return 0;
    }

    if (geteuid() != 0) {
        emit_status("error", "", "", "", "", "", 0, 0, 0, 0,
                    "Administrator privileges are required to create utun and configure routes. Run with sudo or via the app.");
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT,  handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGUSR1, handle_reconnect_signal);

    int lock_fd = open("/tmp/mac_android_tether.lock", O_CREAT | O_RDWR, 0644);
    if (lock_fd >= 0 && flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        emit_status("error", "", "", "", "", "", 0, 0, 0, 0,
                    "Another MacAndroidTether engine is already running. Click Disconnect or Refresh.");
        close(lock_fd);
        return 1;
    }

    emit_status("scanning", "", "", "", "", "", 0, 0, 0, 0,
                "Waiting for Android phone with USB Tethering enabled...");

    while (!atomic_load(&g_stop)) {
        usb_rndis_t usb;
        if (!usb_rndis_find_and_open(&usb)) {
            usleep(800000);
            continue;
        }

        atomic_store(&g_reconnect, false);
        emit_status("connecting", usb.name, "", "", "", "", 0, 0, 0, 0,
                    "Initializing RNDIS link...");

        uint32_t mtu = 1500;
        if (!rndis_init_device(&usb, &mtu)) {
            emit_status("reconnecting", usb.name, "", "", "", "", 0, 0, 0, 0,
                        "RNDIS init failed; retrying...");
            usb_rndis_close(&usb);
            sleep(1);
            continue;
        }

        net_state_t ns;
        memset(&ns, 0, sizeof(ns));
        uint64_t seed = now_ms();
        ns.our_mac[0] = 0x02; /* locally administered unicast */
        ns.our_mac[1] = 0x54;
        ns.our_mac[2] = 0x48;
        ns.our_mac[3] = (uint8_t)((seed >> 16) & 0xFFu);
        ns.our_mac[4] = (uint8_t)((seed >> 8) & 0xFFu);
        ns.our_mac[5] = (uint8_t)(seed & 0xFFu);

        bridge_ctx_t bc;
        memset(&bc, 0, sizeof(bc));
        bc.usb = &usb;
        bc.ns  = &ns;
        bc.utun_fd = -1;

        emit_status("dhcp", usb.name, "", "", "", "", mtu, 0, 0, 0,
                    "Requesting IP address from phone via DHCP...");

        if (!run_dhcp_handshake(&bc)) {
            emit_status("reconnecting", usb.name, "", "", "", "", mtu, 0, 0, 0,
                        "DHCP timeout; retrying...");
            usb_rndis_close(&usb);
            sleep(1);
            continue;
        }

        char ifname[IFNAMSIZ];
        memset(ifname, 0, sizeof(ifname));
        int utun_fd = utun_open(ifname, sizeof(ifname));
        if (utun_fd < 0) {
            emit_status("error", usb.name, "", "", "", "", mtu, 0, 0, 0,
                        "Failed to open macOS utun interface.");
            usb_rndis_close(&usb);
            sleep(2);
            continue;
        }
        bc.utun_fd = utun_fd;

        char ip_s[32], gw_s[32], dns_s[32];
        ip_to_str(ns.our_ip, ip_s, sizeof(ip_s));
        ip_to_str(ns.gateway_ip, gw_s, sizeof(gw_s));
        ip_to_str(ns.dns_ip, dns_s, sizeof(dns_s));

        if (!configure_routes_and_if(ifname, ns.our_ip, ns.gateway_ip, ns.dns_ip, mtu)) {
            cleanup_routes(ifname);
            close(utun_fd);
            usb_rndis_close(&usb);
            emit_status("error", usb.name, ifname, ip_s, gw_s, dns_s, mtu, 0, 0, 0,
                        "Failed to configure utun routes.");
            sleep(2);
            continue;
        }

        atomic_store(&g_stats.rx_bytes, 0);
        atomic_store(&g_stats.tx_bytes, 0);
        atomic_store(&g_stats.rx_packets, 0);
        atomic_store(&g_stats.tx_packets, 0);

        tx_thread_arg_t ta = { .bc = &bc };
        atomic_store(&ta.session_alive, true);
        pthread_t tx_tid;
        pthread_create(&tx_tid, NULL, utun_to_usb_thread, &ta);

        uint64_t conn_start_ms = now_ms();
        emit_status("connected", usb.name, ifname, ip_s, gw_s, dns_s, mtu,
                    0, 0, 0, "USB tethering active");

        static rx_ring_t ring;
        memset(&ring, 0, sizeof(ring));
        ring.bc = &bc;
        ring.rl = CFRunLoopGetCurrent();
        ring.conn_start_ms = conn_start_ms;
        ring.last_stat_ms  = conn_start_ms;
        ring.mtu = mtu;
        strlcpy(ring.ip_s, ip_s, sizeof(ring.ip_s));
        strlcpy(ring.gw_s, gw_s, sizeof(ring.gw_s));
        strlcpy(ring.dns_s, dns_s, sizeof(ring.dns_s));
        strlcpy(ring.ifname, ifname, sizeof(ring.ifname));
        atomic_store(&ring.active_count, 0);
        atomic_store(&ring.dead, false);

        CFRunLoopSourceRef ev_src = NULL;
        if ((*usb.data_if)->CreateInterfaceAsyncEventSource(usb.data_if, &ev_src) == kIOReturnSuccess && ev_src) {
            CFRunLoopAddSource(ring.rl, ev_src, kCFRunLoopDefaultMode);

            CFRunLoopTimerContext tctx = { 0, &ring, NULL, NULL, NULL };
            CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
                kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 0.25, 0.25, 0, 0,
                rx_timer_cb, &tctx);
            CFRunLoopAddTimer(ring.rl, timer, kCFRunLoopDefaultMode);

            /* Submit all RX_RING_SLOTS buffers upfront for zero-gap USB pipelining */
            for (uint32_t s = 0; s < RX_RING_SLOTS; s++) {
                ring.slots[s].ring = &ring;
                rx_submit_slot(&ring.slots[s]);
            }

            if (!atomic_load(&ring.dead)) {
                CFRunLoopRun();
            }

            (*usb.data_if)->AbortPipe(usb.data_if, usb.bulk_in_pipe);
            /* Drain any cancelled callbacks before removing event source */
            for (int drain = 0; drain < 20 && atomic_load(&ring.active_count) > 0; drain++) {
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
            }

            CFRunLoopRemoveTimer(ring.rl, timer, kCFRunLoopDefaultMode);
            CFRelease(timer);
            CFRunLoopRemoveSource(ring.rl, ev_src, kCFRunLoopDefaultMode);
            CFRelease(ev_src);
        } else {
            /* Safe synchronous fallback if async source creation fails */
            uint8_t rx_buf[USB_RX_BUF_SZ];
            uint64_t last_stat_ms = conn_start_ms;
            uint64_t last_rx_bytes = 0, last_tx_bytes = 0;
            while (!atomic_load(&g_stop) && !atomic_load(&g_reconnect)) {
                uint32_t rlen = sizeof(rx_buf);
                IOReturn kr = usb_bulk_read(&usb, rx_buf, &rlen);
                if (kr == kIOReturnSuccess && rlen > 0) {
                    rndis_parse_batch(rx_buf, rlen, on_rx_ethernet, &bc);
                } else if (kr != kIOUSBTransactionTimeout && kr != kIOReturnSuccess) {
                    break;
                }
                uint64_t t = now_ms();
                if (t - last_stat_ms >= 1000ULL) {
                    uint64_t dt_ms = t - last_stat_ms;
                    uint64_t cur_rx = atomic_load(&g_stats.rx_bytes);
                    uint64_t cur_tx = atomic_load(&g_stats.tx_bytes);
                    uint64_t rx_bps = ((cur_rx - last_rx_bytes) * 1000ULL) / dt_ms;
                    uint64_t tx_bps = ((cur_tx - last_tx_bytes) * 1000ULL) / dt_ms;
                    last_rx_bytes = cur_rx;
                    last_tx_bytes = cur_tx;
                    last_stat_ms  = t;
                    emit_status("connected", usb.name, ifname, ip_s, gw_s, dns_s, mtu,
                                (t - conn_start_ms) / 1000ULL, rx_bps, tx_bps,
                                "USB tethering active");
                }
            }
        }

        atomic_store(&ta.session_alive, false);
        pthread_join(tx_tid, NULL);

        cleanup_routes(ifname);
        close(utun_fd);
        rndis_halt_device(&usb);
        usb_rndis_close(&usb);

        if (!atomic_load(&g_stop)) {
            if (atomic_load(&g_reconnect)) {
                atomic_store(&g_reconnect, false);
                emit_status("reconnecting", "", "", "", "", "", 0, 0, 0, 0,
                            "Refreshing USB RNDIS link...");
                usleep(400000);
            } else {
                emit_status("reconnecting", "", "", "", "", "", 0, 0, 0, 0,
                            "USB disconnected; waiting to reconnect...");
                sleep(1);
            }
        }
    }

    emit_status("stopped", "", "", "", "", "", 0, 0, 0, 0, "Disconnected cleanly.");
    return 0;
}
