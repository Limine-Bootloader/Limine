#if defined(UEFI)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <efi.h>
#include <pxe/snp_tftp.h>
#include <fs/file.h>
#include <lib/libc.h>
#include <lib/misc.h>
#include <lib/part.h>
#include <lib/print.h>
#include <mm/pmm.h>
#include <pxe/tftp.h>
#include <sys/cpu.h>

#define ETH_HDR_LEN 14
#define ETH_MIN_FRAME 60
#define ETH_TYPE_IPV4 0x0800
#define ETH_TYPE_ARP 0x0806

#define ARP_HDR_LEN 28
#define ARP_OP_REQUEST 1
#define ARP_OP_REPLY 2

#define IPV4_HDR_LEN 20
#define IPV4_PROTO_UDP 17
#define UDP_HDR_LEN 8

#define DHCP_CLIENT_PORT 68
#define DHCP_SERVER_PORT 67
#define DHCP_MSG_DISCOVER 1
#define DHCP_MSG_OFFER 2
#define DHCP_MSG_REQUEST 3
#define DHCP_MSG_ACK 5

#define TFTP_PORT 69
#define TFTP_OP_RRQ 1
#define TFTP_OP_DATA 3
#define TFTP_OP_ACK 4
#define TFTP_OP_ERROR 5
#define TFTP_OP_OACK 6
#define TFTP_ERR_OPTNEG 8

#define TFTP_DEFAULT_BLKSIZE 512
#define TFTP_MAX_BLKSIZE 1024
#define TFTP_FRAME_BUF_SIZE 2048
#define SNP_RETRY_COUNT 5
#define SNP_TX_TIMEOUT_MS 50
#define SNP_TIMEOUT_MS 1000
#define ARP_TIMEOUT_MS 500
#define SNP_MAX_RX_PER_WAIT 4096

// Persistent transmit buffer so firmware never sees a freed buffer if
// GetStatus() fails to recycle it (UEFI 2.11 section 24.1).
static uint8_t snp_tx_buf[TFTP_FRAME_BUF_SIZE];
static uint8_t snp_rx_buf[TFTP_FRAME_BUF_SIZE];
static bool snp_tx_in_flight = false;

static bool ipv4_is_zero(const uint8_t ip[4]) {
    return ip[0] == 0 && ip[1] == 0 && ip[2] == 0 && ip[3] == 0;
}

static uint16_t be16_read(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void be16_write(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xff);
}

static uint32_t inet_checksum_add(uint32_t sum, const uint8_t *buf, size_t len) {
    size_t i = 0;
    for (; i + 1 < len; i += 2) {
        sum += (uint32_t)be16_read(&buf[i]);
    }
    if (i < len) {
        sum += (uint32_t)buf[i] << 8;
    }
    return sum;
}

static uint16_t inet_checksum_finish(uint32_t sum) {
    while ((sum >> 16) != 0) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

static uint16_t udp_checksum(
    const uint8_t src_ip[4],
    const uint8_t dst_ip[4],
    const uint8_t *udp,
    size_t udp_len
) {
    uint8_t pseudo[12];
    memcpy(&pseudo[0], src_ip, 4);
    memcpy(&pseudo[4], dst_ip, 4);
    pseudo[8] = 0;
    pseudo[9] = IPV4_PROTO_UDP;
    be16_write(&pseudo[10], (uint16_t)udp_len);

    uint32_t sum = inet_checksum_add(0, pseudo, sizeof(pseudo));
    sum = inet_checksum_add(sum, udp, udp_len);
    return inet_checksum_finish(sum);
}

// RFC 2131 section 3: the magic cookie 99.130.83.99 introduces DHCP options.
static const uint8_t *dhcp_find_opt(
    const union efi_pxe_base_code_packet *packet,
    uint8_t code,
    uint8_t min_len
) {
    static const uint8_t dhcp_magic[4] = { 99, 130, 83, 99 };

    if (packet->dhcpv4.bootp_opcode != 2
     || memcmp(&packet->dhcpv4.dhcp_magik, dhcp_magic, 4) != 0) {
        return NULL;
    }

    const uint8_t *raw = packet->raw;
    size_t max = sizeof(union efi_pxe_base_code_packet);
    size_t i = offsetof(struct efi_pxe_base_code_dhcpv4_packet, dhcp_options);

    while (i < max) {
        uint8_t opt = raw[i];
        if (opt == 255) {
            break;
        }
        if (opt == 0) {
            i++;
            continue;
        }
        if (i + 1 >= max) {
            break;
        }
        uint8_t len = raw[i + 1];
        if (i + 2 + len > max) {
            break;
        }
        if (opt == code && len >= min_len) {
            return &raw[i + 2];
        }
        i += 2 + len;
    }

    return NULL;
}

static void dhcp_server_ip(const union efi_pxe_base_code_packet *packet, uint8_t out_ip[4]) {
    if (packet->dhcpv4.bootp_opcode != 2) {
        return;
    }
    if (!ipv4_is_zero(packet->dhcpv4.bootp_si_addr)) {
        memcpy(out_ip, packet->dhcpv4.bootp_si_addr, 4);
        return;
    }
    const uint8_t *srv_id = dhcp_find_opt(packet, 54, 4);
    if (srv_id != NULL) {
        memcpy(out_ip, srv_id, 4);
    }
}

// U-Boot does not pass its serverip environment variable through EFI PXE mode,
// but it forwards bootargs via LoadedImage->LoadOptions (UTF-16LE).
static bool parse_load_options_server_ip(uint8_t out_ip[4]) {
    struct efi_guid loaded_img_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    struct efi_loaded_image_protocol *loaded_image = NULL;
    efi_status status = gBS->handle_protocol(
        efi_image_handle, &loaded_img_guid, (void **)&loaded_image
    );
    if (status != EFI_SUCCESS || loaded_image == NULL
     || loaded_image->load_options == NULL || loaded_image->load_options_size < 2) {
        return false;
    }

    const uint16_t *opt = loaded_image->load_options;
    size_t len = loaded_image->load_options_size / 2;
    static const char key[] = "serverip=";
    size_t key_len = sizeof(key) - 1;

    for (size_t i = 0; i + key_len < len && opt[i] != 0; i++) {
        if (i > 0 && opt[i - 1] != ' ' && opt[i - 1] != '\t') {
            continue;
        }
        bool match = true;
        for (size_t k = 0; k < key_len; k++) {
            if (opt[i + k] != (uint16_t)key[k]) {
                match = false;
                break;
            }
        }
        if (!match) {
            continue;
        }

        char ip_str[16];
        size_t pos = i + key_len;
        size_t j = 0;
        while (pos < len && opt[pos] != 0 && opt[pos] != ' ' && opt[pos] != '\t') {
            if (opt[pos] > 0x7f || j + 1 >= sizeof(ip_str)) {
                return false;
            }
            ip_str[j++] = (char)opt[pos++];
        }
        ip_str[j] = '\0';
        return inet_pton(ip_str, out_ip) == 0;
    }

    return false;
}

// UEFI 2.11 section 24.1: firmware owns the transmit buffer until GetStatus()
// returns that exact pointer in TxBuf.
static bool snp_wait_tx_recycle(struct efi_simple_network_protocol *snp) {
    uint64_t recycle_deadline = rdtsc_deadline((uint64_t)SNP_TX_TIMEOUT_MS * 1000);
    for (size_t waited = 0; waited < SNP_TX_TIMEOUT_MS; ) {
        void *recycled = NULL;
        efi_status status = snp->get_status(snp, NULL, &recycled);
        if (status != EFI_SUCCESS) {
            return false;
        }
        if (recycled == snp_tx_buf) {
            snp_tx_in_flight = false;
            return true;
        }
        if (rdtsc_deadline_expired(recycle_deadline)) {
            return false;
        }
        if (recycled == NULL) {
            gBS->stall(1000);
            waited++;
        }
    }

    return false;
}

static bool snp_transmit_frame(
    struct efi_simple_network_protocol *snp,
    size_t frame_len
) {
    if (frame_len < ETH_MIN_FRAME) {
        memset(&snp_tx_buf[frame_len], 0, ETH_MIN_FRAME - frame_len);
        frame_len = ETH_MIN_FRAME;
    }

    uint64_t tx_deadline = rdtsc_deadline((uint64_t)SNP_TX_TIMEOUT_MS * 1000);
    bool queued = false;
    for (size_t waited = 0; waited < SNP_TX_TIMEOUT_MS; waited++) {
        efi_status status = snp->transmit(snp, 0, frame_len, snp_tx_buf, NULL, NULL, NULL);
        if (status == EFI_SUCCESS) {
            queued = true;
            break;
        }
        if (status != EFI_NOT_READY) {
            return false;
        }
        if (rdtsc_deadline_expired(tx_deadline)) {
            return false;
        }
        gBS->stall(1000);
    }

    if (!queued) {
        return false;
    }

    snp_tx_in_flight = true;
    return snp_wait_tx_recycle(snp);
}

static bool snp_send_arp(
    struct efi_simple_network_protocol *snp,
    const uint8_t local_mac[6],
    const uint8_t local_ip[4],
    const uint8_t dst_mac[6],
    const uint8_t target_mac[6],
    const uint8_t target_ip[4],
    uint16_t oper
) {
    if (snp_tx_in_flight && !snp_wait_tx_recycle(snp)) {
        return false;
    }

    memcpy(&snp_tx_buf[0], dst_mac, 6);
    memcpy(&snp_tx_buf[6], local_mac, 6);
    be16_write(&snp_tx_buf[12], ETH_TYPE_ARP);

    uint8_t *arp = &snp_tx_buf[ETH_HDR_LEN];
    be16_write(&arp[0], 1);
    be16_write(&arp[2], ETH_TYPE_IPV4);
    arp[4] = 6;
    arp[5] = 4;
    be16_write(&arp[6], oper);
    memcpy(&arp[8], local_mac, 6);
    memcpy(&arp[14], local_ip, 4);
    memcpy(&arp[18], target_mac, 6);
    memcpy(&arp[24], target_ip, 4);

    return snp_transmit_frame(snp, ETH_HDR_LEN + ARP_HDR_LEN);
}

static bool snp_send_udp(
    struct efi_simple_network_protocol *snp,
    const uint8_t local_mac[6],
    const uint8_t dst_mac[6],
    const uint8_t local_ip[4],
    const uint8_t dst_ip[4],
    uint16_t src_port,
    uint16_t dst_port,
    const uint8_t *payload,
    size_t payload_len
) {
    static uint16_t ip_ident = 1;

    if (snp_tx_in_flight && !snp_wait_tx_recycle(snp)) {
        return false;
    }

    size_t udp_len = UDP_HDR_LEN + payload_len;
    size_t ip_len = IPV4_HDR_LEN + udp_len;
    if (ETH_HDR_LEN + ip_len > TFTP_FRAME_BUF_SIZE) {
        return false;
    }

    memcpy(&snp_tx_buf[0], dst_mac, 6);
    memcpy(&snp_tx_buf[6], local_mac, 6);
    be16_write(&snp_tx_buf[12], ETH_TYPE_IPV4);

    uint8_t *ip = &snp_tx_buf[ETH_HDR_LEN];
    memset(ip, 0, IPV4_HDR_LEN);
    ip[0] = 0x45;
    be16_write(&ip[2], (uint16_t)ip_len);
    be16_write(&ip[4], ip_ident++);
    ip[8] = 64;
    ip[9] = IPV4_PROTO_UDP;
    memcpy(&ip[12], local_ip, 4);
    memcpy(&ip[16], dst_ip, 4);
    uint16_t ip_csum = inet_checksum_finish(inet_checksum_add(0, ip, IPV4_HDR_LEN));
    be16_write(&ip[10], ip_csum);

    uint8_t *udp = &ip[IPV4_HDR_LEN];
    be16_write(&udp[0], src_port);
    be16_write(&udp[2], dst_port);
    be16_write(&udp[4], (uint16_t)udp_len);
    be16_write(&udp[6], 0);
    memcpy(&udp[UDP_HDR_LEN], payload, payload_len);

    // RFC 768: a zero computed UDP checksum is transmitted as 0xffff.
    uint16_t udp_csum = udp_checksum(local_ip, dst_ip, udp, udp_len);
    if (udp_csum == 0) {
        udp_csum = 0xffff;
    }
    be16_write(&udp[6], udp_csum);

    return snp_transmit_frame(snp, ETH_HDR_LEN + ip_len);
}

static void snp_maybe_reply_arp(
    struct efi_simple_network_protocol *snp,
    const uint8_t local_mac[6],
    const uint8_t local_ip[4],
    const uint8_t *arp,
    size_t arp_len
) {
    if (arp_len < ARP_HDR_LEN || ipv4_is_zero(local_ip)) {
        return;
    }
    if (be16_read(&arp[0]) != 1 || be16_read(&arp[2]) != ETH_TYPE_IPV4
     || arp[4] != 6 || arp[5] != 4 || be16_read(&arp[6]) != ARP_OP_REQUEST) {
        return;
    }
    if (memcmp(&arp[24], local_ip, 4) != 0) {
        return;
    }
    snp_send_arp(snp, local_mac, local_ip, &arp[8], &arp[8], &arp[14], ARP_OP_REPLY);
}

static bool snp_arp_resolve(
    struct efi_simple_network_protocol *snp,
    const uint8_t local_mac[6],
    const uint8_t local_ip[4],
    const uint8_t target_ip[4],
    uint8_t out_mac[6]
) {
    static bool cached = false;
    static uint8_t cached_ip[4];
    static uint8_t cached_mac[6];

    if (cached && memcmp(cached_ip, target_ip, 4) == 0) {
        memcpy(out_mac, cached_mac, 6);
        return true;
    }

    static const uint8_t broadcast_mac[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    static const uint8_t zero_mac[6] = { 0, 0, 0, 0, 0, 0 };

    for (size_t attempt = 0; attempt < SNP_RETRY_COUNT; attempt++) {
        snp_send_arp(
            snp, local_mac, local_ip, broadcast_mac, zero_mac, target_ip, ARP_OP_REQUEST
        );

        uint64_t deadline = rdtsc_deadline((uint64_t)ARP_TIMEOUT_MS * 1000);
        for (size_t waited = 0, pkts = 0;
             waited < ARP_TIMEOUT_MS && pkts < SNP_MAX_RX_PER_WAIT; ) {
            if (rdtsc_deadline_expired(deadline)) {
                break;
            }
            size_t hdr_size = 0;
            size_t rx_size = TFTP_FRAME_BUF_SIZE;
            uint16_t proto = 0;
            efi_status status = snp->receive(
                snp, &hdr_size, &rx_size, snp_rx_buf, NULL, NULL, &proto
            );
            if (status != EFI_SUCCESS) {
                gBS->stall(1000);
                waited++;
                continue;
            }
            pkts++;
            if (proto != ETH_TYPE_ARP || hdr_size < ETH_HDR_LEN
             || rx_size < hdr_size + ARP_HDR_LEN) {
                continue;
            }

            const uint8_t *arp = &snp_rx_buf[hdr_size];
            size_t arp_len = rx_size - hdr_size;
            if (be16_read(&arp[0]) != 1 || be16_read(&arp[2]) != ETH_TYPE_IPV4
             || arp[4] != 6 || arp[5] != 4) {
                continue;
            }
            uint16_t oper = be16_read(&arp[6]);
            if (oper == ARP_OP_REPLY && memcmp(&arp[14], target_ip, 4) == 0) {
                memcpy(out_mac, &arp[8], 6);
                memcpy(cached_ip, target_ip, 4);
                memcpy(cached_mac, out_mac, 6);
                cached = true;
                return true;
            }
            if (oper == ARP_OP_REQUEST) {
                snp_maybe_reply_arp(snp, local_mac, local_ip, arp, arp_len);
            }
        }
    }

    return false;
}

static bool snp_recv_udp(
    struct efi_simple_network_protocol *snp,
    const uint8_t local_mac[6],
    const uint8_t local_ip[4],
    const uint8_t *want_src_ip,
    uint16_t want_dst_port,
    uint16_t *src_port_out,
    bool lock_src_port,
    size_t min_payload,
    const uint8_t **payload_out,
    size_t *payload_len_out
) {
    uint64_t deadline = rdtsc_deadline((uint64_t)SNP_TIMEOUT_MS * 1000);
    for (size_t waited = 0, pkts = 0; waited < SNP_TIMEOUT_MS && pkts < SNP_MAX_RX_PER_WAIT; ) {
        if (rdtsc_deadline_expired(deadline)) {
            break;
        }
        size_t hdr_size = 0;
        size_t rx_size = TFTP_FRAME_BUF_SIZE;
        uint16_t proto = 0;
        efi_status status = snp->receive(
            snp, &hdr_size, &rx_size, snp_rx_buf, NULL, NULL, &proto
        );
        if (status != EFI_SUCCESS) {
            gBS->stall(1000);
            waited++;
            continue;
        }
        pkts++;
        if (hdr_size < ETH_HDR_LEN || rx_size < hdr_size) {
            continue;
        }

        const uint8_t *frame_body = &snp_rx_buf[hdr_size];
        size_t frame_body_len = rx_size - hdr_size;

        if (proto == ETH_TYPE_ARP) {
            snp_maybe_reply_arp(snp, local_mac, local_ip, frame_body, frame_body_len);
            continue;
        }
        if (proto != ETH_TYPE_IPV4 || frame_body_len < IPV4_HDR_LEN) {
            continue;
        }

        if ((frame_body[0] >> 4) != 4) {
            continue;
        }
        size_t ihl = (size_t)(frame_body[0] & 0x0f) * 4;
        size_t ip_total = be16_read(&frame_body[2]);
        if (ihl < IPV4_HDR_LEN || ip_total < ihl || ip_total > frame_body_len) {
            continue;
        }
        if (inet_checksum_finish(inet_checksum_add(0, frame_body, ihl)) != 0) {
            continue;
        }
        if ((be16_read(&frame_body[6]) & 0x3fff) != 0) {
            continue;
        }
        if (frame_body[9] != IPV4_PROTO_UDP) {
            continue;
        }
        if (want_src_ip != NULL && memcmp(&frame_body[12], want_src_ip, 4) != 0) {
            continue;
        }
        if (!ipv4_is_zero(local_ip) && memcmp(&frame_body[16], local_ip, 4) != 0) {
            continue;
        }

        const uint8_t *udp = &frame_body[ihl];
        size_t ip_body = ip_total - ihl;
        if (ip_body < UDP_HDR_LEN) {
            continue;
        }
        uint16_t src_port = be16_read(&udp[0]);
        uint16_t dst_port = be16_read(&udp[2]);
        size_t udp_len = be16_read(&udp[4]);
        if (dst_port != want_dst_port || udp_len < UDP_HDR_LEN + min_payload
         || udp_len > ip_body) {
            continue;
        }
        if (be16_read(&udp[6]) != 0
         && udp_checksum(&frame_body[12], &frame_body[16], udp, udp_len) != 0) {
            continue;
        }
        if (lock_src_port && src_port != *src_port_out) {
            continue;
        }

        if (src_port_out != NULL) {
            *src_port_out = src_port;
        }
        *payload_out = &udp[UDP_HDR_LEN];
        *payload_len_out = udp_len - UDP_HDR_LEN;
        return true;
    }

    return false;
}

static bool snp_recv_dhcp(
    struct efi_simple_network_protocol *snp,
    const uint8_t local_mac[6],
    uint32_t xid,
    uint8_t want_msg,
    union efi_pxe_base_code_packet *out_pkt
) {
    static const uint8_t zero_ip[4] = { 0, 0, 0, 0 };
    uint64_t deadline = rdtsc_deadline((uint64_t)SNP_TIMEOUT_MS * 1000);

    for (size_t attempt = 0; attempt < 16; attempt++) {
        if (rdtsc_deadline_expired(deadline)) {
            break;
        }
        const uint8_t *udp_data = NULL;
        size_t udp_data_len = 0;
        bool received = snp_recv_udp(
            snp, local_mac, zero_ip, NULL, DHCP_CLIENT_PORT, NULL, false, 240,
            &udp_data, &udp_data_len
        );
        if (!received) {
            return false;
        }

        size_t bootp_len = MIN(udp_data_len, sizeof(union efi_pxe_base_code_packet));
        memset(out_pkt, 0, sizeof(union efi_pxe_base_code_packet));
        memcpy(out_pkt->raw, udp_data, bootp_len);

        if (out_pkt->dhcpv4.bootp_opcode != 2
         || out_pkt->dhcpv4.bootp_ident != xid
         || memcmp(out_pkt->dhcpv4.bootp_hw_addr, local_mac, 6) != 0) {
            continue;
        }

        const uint8_t *msg_type = dhcp_find_opt(out_pkt, 53, 1);
        if (msg_type != NULL && msg_type[0] == want_msg) {
            return true;
        }
    }

    return false;
}

static bool dhcp_send_msg(
    struct efi_simple_network_protocol *snp,
    const uint8_t local_mac[6],
    uint32_t xid,
    uint8_t msg_type,
    const uint8_t *req_ip,
    const uint8_t *server_id,
    union efi_pxe_base_code_packet *req
) {
    static const uint8_t broadcast_mac[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    static const uint8_t zero_ip[4] = { 0, 0, 0, 0 };
    static const uint8_t broadcast_ip[4] = { 255, 255, 255, 255 };
    static const uint8_t dhcp_magic[4] = { 99, 130, 83, 99 };

    memset(req, 0, sizeof(union efi_pxe_base_code_packet));
    req->dhcpv4.bootp_opcode = 1;
    req->dhcpv4.bootp_hw_type = 1;
    req->dhcpv4.bootp_hw_addr_len = 6;
    req->dhcpv4.bootp_ident = xid;
    // RFC 2131 section 4.1: request broadcast replies while unconfigured.
    be16_write((uint8_t *)&req->dhcpv4.bootp_flags, 0x8000);
    memcpy(req->dhcpv4.bootp_hw_addr, local_mac, 6);
    memcpy(&req->dhcpv4.dhcp_magik, dhcp_magic, 4);

    size_t o = offsetof(struct efi_pxe_base_code_dhcpv4_packet, dhcp_options);
    req->raw[o++] = 53;
    req->raw[o++] = 1;
    req->raw[o++] = msg_type;
    if (req_ip != NULL) {
        req->raw[o++] = 50;
        req->raw[o++] = 4;
        memcpy(&req->raw[o], req_ip, 4);
        o += 4;
    }
    if (server_id != NULL && !ipv4_is_zero(server_id)) {
        req->raw[o++] = 54;
        req->raw[o++] = 4;
        memcpy(&req->raw[o], server_id, 4);
        o += 4;
    }
    req->raw[o++] = 55;
    req->raw[o++] = 3;
    req->raw[o++] = 1;
    req->raw[o++] = 3;
    req->raw[o++] = 54;
    req->raw[o++] = 255;

    return snp_send_udp(
        snp, local_mac, broadcast_mac, zero_ip, broadcast_ip,
        DHCP_CLIENT_PORT, DHCP_SERVER_PORT, req->raw, MAX(o, (size_t)300)
    );
}

static bool snp_dhcp(
    struct efi_simple_network_protocol *snp,
    const uint8_t local_mac[6],
    union efi_pxe_base_code_packet *ack_out
) {
    uint32_t xid = (((uint32_t)local_mac[2] << 24) | ((uint32_t)local_mac[3] << 16)
                 | ((uint32_t)local_mac[4] << 8) | local_mac[5]) ^ (uint32_t)0x4c494d49;

    union efi_pxe_base_code_packet *req = ext_mem_alloc(sizeof(union efi_pxe_base_code_packet));
    union efi_pxe_base_code_packet *offer = ext_mem_alloc(sizeof(union efi_pxe_base_code_packet));
    bool ok = false;

    bool got_offer = false;
    for (size_t attempt = 0; attempt < SNP_RETRY_COUNT && !got_offer; attempt++) {
        bool sent = dhcp_send_msg(
            snp, local_mac, xid, DHCP_MSG_DISCOVER, NULL, NULL, req
        );
        if (!sent) {
            goto done;
        }
        got_offer = snp_recv_dhcp(snp, local_mac, xid, DHCP_MSG_OFFER, offer);
    }

    if (!got_offer) {
        goto done;
    }

    uint8_t server_id[4];
    const uint8_t *opt_srv = dhcp_find_opt(offer, 54, 4);
    if (opt_srv != NULL) {
        memcpy(server_id, opt_srv, 4);
    } else {
        memcpy(server_id, offer->dhcpv4.bootp_si_addr, 4);
    }

    for (size_t attempt = 0; attempt < SNP_RETRY_COUNT && !ok; attempt++) {
        bool sent = dhcp_send_msg(
            snp, local_mac, xid, DHCP_MSG_REQUEST,
            offer->dhcpv4.bootp_yi_addr, server_id, req
        );
        if (!sent) {
            goto done;
        }
        ok = snp_recv_dhcp(snp, local_mac, xid, DHCP_MSG_ACK, ack_out);
    }

done:
    pmm_free(offer, sizeof(union efi_pxe_base_code_packet));
    pmm_free(req, sizeof(union efi_pxe_base_code_packet));
    return ok;
}

static size_t tftp_build_rrq(
    uint8_t *out,
    size_t max_len,
    const char *name,
    bool with_opts,
    size_t req_blksize
) {
    size_t pos = 0;
    size_t name_len = strlen(name);
    const char *mode = "octet";
    size_t mode_len = strlen(mode);

    if (2 + name_len + 1 + mode_len + 1 > max_len) {
        return 0;
    }

    be16_write(&out[pos], TFTP_OP_RRQ);
    pos += 2;
    memcpy(&out[pos], name, name_len + 1);
    pos += name_len + 1;
    memcpy(&out[pos], mode, mode_len + 1);
    pos += mode_len + 1;

    if (with_opts) {
        char blk_str[8];
        size_t blk_digits = 0;
        size_t tmp = req_blksize;
        char rev[8];
        while (tmp > 0 && blk_digits < sizeof(rev)) {
            rev[blk_digits++] = (char)('0' + (tmp % 10));
            tmp /= 10;
        }
        for (size_t i = 0; i < blk_digits; i++) {
            blk_str[i] = rev[blk_digits - 1 - i];
        }
        blk_str[blk_digits] = '\0';

        static const char blksize_key[] = "blksize";
        size_t extra = sizeof(blksize_key) + blk_digits + 1;
        if (pos + extra <= max_len) {
            memcpy(&out[pos], blksize_key, sizeof(blksize_key));
            pos += sizeof(blksize_key);
            memcpy(&out[pos], blk_str, blk_digits + 1);
            pos += blk_digits + 1;
        }
    }

    return pos;
}

static void tftp_send_ack(
    struct efi_simple_network_protocol *snp,
    const uint8_t local_mac[6],
    const uint8_t dst_mac[6],
    const uint8_t local_ip[4],
    const uint8_t server_ip[4],
    uint16_t local_port,
    uint16_t server_tid,
    uint16_t block
) {
    uint8_t ack[4];
    be16_write(&ack[0], TFTP_OP_ACK);
    be16_write(&ack[2], block);
    snp_send_udp(
        snp, local_mac, dst_mac, local_ip, server_ip, local_port, server_tid,
        ack, sizeof(ack)
    );
}

static bool tftp_append(
    uint8_t **buf,
    size_t *cap,
    size_t *size,
    const uint8_t *data,
    size_t len
) {
    if (len == 0) {
        return true;
    }

    size_t needed = CHECKED_ADD(*size, len, return false);
    if (needed > *cap) {
        size_t new_cap = *cap == 0 ? 4096 : *cap;
        while (new_cap < needed) {
            new_cap = CHECKED_MUL(new_cap, (size_t)2, new_cap = needed; break);
        }
        if (*buf == NULL) {
            *buf = ext_mem_alloc(new_cap);
        } else {
            *buf = pmm_realloc(*buf, *cap, new_cap);
        }
        *cap = new_cap;
    }

    memcpy(*buf + *size, data, len);
    *size = needed;
    return true;
}

// Minimal RFC 1350/2348 TFTP client over EFI_SIMPLE_NETWORK_PROTOCOL
// (UEFI 2.11 section 24.1), for firmware such as U-Boot whose
// EFI_PXE_BASE_CODE_PROTOCOL.Mtftp() returns EFI_UNSUPPORTED.
struct file_handle *snp_tftp_open(
    struct volume *part,
    const union efi_ip_address *server_ip_in,
    bool explicit_server,
    const char *name
) {
    static uint16_t port_counter = 0;
    static bool snp_dhcp_valid = false;
    static union efi_pxe_base_code_packet snp_dhcp_ack;

    struct efi_guid snp_guid = EFI_SIMPLE_NETWORK_PROTOCOL_GUID;
    struct efi_simple_network_protocol *snp = NULL;
    efi_status status = gBS->handle_protocol(part->efi_handle, &snp_guid, (void **)&snp);
    if (status != EFI_SUCCESS || snp == NULL || snp->mode == NULL) {
        printv("snp_tftp: handle_protocol(SNP) failed (%X)\n", (uint64_t)status);
        return NULL;
    }

    if (snp->mode->state == EFI_SIMPLE_NETWORK_STOPPED) {
        status = snp->start(snp);
        if (status != EFI_SUCCESS && status != EFI_ALREADY_STARTED) {
            printv("snp_tftp: snp->start() failed (%X)\n", (uint64_t)status);
            return NULL;
        }
    }
    if (snp->mode->state == EFI_SIMPLE_NETWORK_STARTED) {
        status = snp->initialize(snp, 0, 0);
        if (status != EFI_SUCCESS) {
            printv("snp_tftp: snp->initialize() failed (%X)\n", (uint64_t)status);
            return NULL;
        }
    }
    if (snp->mode->state != EFI_SIMPLE_NETWORK_INITIALIZED || snp->mode->hw_address_size != 6) {
        printv("snp_tftp: unexpected SNP state %u (hw_len %u)\n",
               snp->mode->state, snp->mode->hw_address_size);
        return NULL;
    }

    uint8_t local_mac[6];
    memcpy(local_mac, snp->mode->current_address.addr, 6);

    uint8_t rrq_buf[512];
    uint8_t *file_buf = NULL;
    size_t file_cap = 0;
    size_t file_size = 0;
    struct file_handle *handle = NULL;

    struct efi_pxe_base_code_mode *pxe_mode = part->pxe_base_code->mode;
    const union efi_pxe_base_code_packet *dhcp_pkt = snp_dhcp_valid
        ? &snp_dhcp_ack
        : &pxe_mode->dhcp_ack;

    uint8_t local_ip[4];
    memcpy(local_ip, pxe_mode->station_ip.v4.addr, 4);
    if (ipv4_is_zero(local_ip)) {
        memcpy(local_ip, dhcp_pkt->dhcpv4.bootp_yi_addr, 4);
    }

    uint8_t server_ip[4];
    if (!explicit_server && parse_load_options_server_ip(server_ip)) {
        // Bootargs serverip= takes precedence over DHCP next-server.
    } else {
        memcpy(server_ip, server_ip_in->v4.addr, 4);
    }
    if (ipv4_is_zero(server_ip)) {
        dhcp_server_ip(dhcp_pkt, server_ip);
    }

    if ((ipv4_is_zero(local_ip) || ipv4_is_zero(server_ip)) && !snp_dhcp_valid) {
        bool dhcp_ok = snp_dhcp(snp, local_mac, &snp_dhcp_ack);
        if (dhcp_ok) {
            snp_dhcp_valid = true;
            dhcp_pkt = &snp_dhcp_ack;
            tftp_cache_dhcp_ack(&snp_dhcp_ack);
            if (ipv4_is_zero(local_ip)) {
                memcpy(local_ip, snp_dhcp_ack.dhcpv4.bootp_yi_addr, 4);
            }
            if (ipv4_is_zero(server_ip)) {
                dhcp_server_ip(&snp_dhcp_ack, server_ip);
            }
        }
    }

    if (ipv4_is_zero(local_ip) || ipv4_is_zero(server_ip)) {
        printv("snp_tftp: missing IP (local=%u.%u.%u.%u server=%u.%u.%u.%u)\n",
               local_ip[0], local_ip[1], local_ip[2], local_ip[3],
               server_ip[0], server_ip[1], server_ip[2], server_ip[3]);
        goto fail;
    }

    uint8_t subnet_mask[4];
    memcpy(subnet_mask, pxe_mode->subnet_mask.v4.addr, 4);
    if (ipv4_is_zero(subnet_mask)) {
        const uint8_t *opt_mask = dhcp_find_opt(dhcp_pkt, 1, 4);
        if (opt_mask != NULL) {
            memcpy(subnet_mask, opt_mask, 4);
        }
    }

    uint8_t gateway_ip[4] = { 0, 0, 0, 0 };
    const uint8_t *opt_gw = dhcp_find_opt(dhcp_pkt, 3, 4);
    if (opt_gw != NULL) {
        memcpy(gateway_ip, opt_gw, 4);
    } else if (pxe_mode->started != 0 && pxe_mode->route_table_entries > 0) {
        // Pre-2024.04 U-Boot ends struct efi_pxe_mode at pxe_reply, so only
        // read route_table when firmware marked PXE started.
        memcpy(gateway_ip, pxe_mode->route_table[0].gw_addr.v4.addr, 4);
    }

    bool same_subnet = ipv4_is_zero(subnet_mask);
    if (!same_subnet) {
        same_subnet = true;
        for (size_t i = 0; i < 4; i++) {
            if ((local_ip[i] & subnet_mask[i]) != (server_ip[i] & subnet_mask[i])) {
                same_subnet = false;
                break;
            }
        }
    }

    const uint8_t *next_hop = (same_subnet || ipv4_is_zero(gateway_ip)) ? server_ip : gateway_ip;

    uint8_t dst_mac[6];
    bool arp_ok = snp_arp_resolve(snp, local_mac, local_ip, next_hop, dst_mac);
    if (!arp_ok) {
        printv("snp_tftp: ARP failed for %u.%u.%u.%u\n",
               next_hop[0], next_hop[1], next_hop[2], next_hop[3]);
        goto fail;
    }

    size_t req_blksize = TFTP_MAX_BLKSIZE;
    if (snp->mode->max_packet_size > IPV4_HDR_LEN + UDP_HDR_LEN + 4 + TFTP_DEFAULT_BLKSIZE) {
        size_t max_fit = snp->mode->max_packet_size - (IPV4_HDR_LEN + UDP_HDR_LEN + 4);
        if (max_fit < req_blksize) {
            req_blksize = max_fit;
        }
    } else {
        req_blksize = TFTP_DEFAULT_BLKSIZE;
    }

    const char *req_name = name;
    bool with_opts = true;
retry_rrq:;
    uint16_t local_port = (uint16_t)(49152 + (port_counter++ & 0x3fff));
    size_t rrq_len = tftp_build_rrq(rrq_buf, sizeof(rrq_buf), req_name, with_opts, req_blksize);
    if (rrq_len == 0) {
        goto fail;
    }

    size_t blksize = TFTP_DEFAULT_BLKSIZE;
    uint16_t server_tid = 0;
    uint16_t expected_block = 1;
    uint16_t last_acked_block = 0;
    bool tid_locked = false;
    bool done = false;

    for (size_t attempt = 0; attempt < SNP_RETRY_COUNT && !tid_locked; attempt++) {
        bool sent = snp_send_udp(
            snp, local_mac, dst_mac, local_ip, server_ip, local_port, TFTP_PORT,
            rrq_buf, rrq_len
        );
        if (!sent) {
            goto fail;
        }

        const uint8_t *tftp = NULL;
        size_t tftp_len = 0;
        bool received = snp_recv_udp(
            snp, local_mac, local_ip, server_ip, local_port, &server_tid, false, 2,
            &tftp, &tftp_len
        );
        if (!received) {
            continue;
        }

        uint16_t op = be16_read(&tftp[0]);
        if (op == TFTP_OP_ERROR) {
            uint16_t err_code = tftp_len >= 4 ? be16_read(&tftp[2]) : 0;
            if (with_opts && err_code == TFTP_ERR_OPTNEG) {
                with_opts = false;
                goto retry_rrq;
            }
            if (req_name[0] == '/') {
                req_name++;
                goto retry_rrq;
            }
            goto fail;
        }
        if (op == TFTP_OP_OACK) {
            tid_locked = true;
            size_t pos = 2;
            while (pos < tftp_len) {
                const char *key = (const char *)&tftp[pos];
                size_t klen = strnlen(key, tftp_len - pos);
                if (pos + klen >= tftp_len) {
                    break;
                }
                pos += klen + 1;
                const char *val = (const char *)&tftp[pos];
                size_t vlen = strnlen(val, tftp_len - pos);
                if (pos + vlen >= tftp_len) {
                    break;
                }
                pos += vlen + 1;

                if (strcasecmp(key, "blksize") == 0) {
                    uint64_t parsed = strtoui(val, NULL, 10);
                    if (parsed >= 8 && parsed <= req_blksize) {
                        blksize = (size_t)parsed;
                    }
                }
            }
            last_acked_block = 0;
            expected_block = 1;
            tftp_send_ack(
                snp, local_mac, dst_mac, local_ip, server_ip, local_port, server_tid, 0
            );
            break;
        }
        if (op == TFTP_OP_DATA && tftp_len >= 4 && be16_read(&tftp[2]) == 1) {
            tid_locked = true;
            blksize = TFTP_DEFAULT_BLKSIZE;
            size_t data_len = tftp_len - 4;
            if (data_len > blksize) {
                goto fail;
            }
            bool appended = tftp_append(&file_buf, &file_cap, &file_size, &tftp[4], data_len);
            if (!appended) {
                goto fail;
            }
            last_acked_block = 1;
            expected_block = 2;
            tftp_send_ack(
                snp, local_mac, dst_mac, local_ip, server_ip, local_port, server_tid, 1
            );
            if (data_len < blksize) {
                done = true;
            }
            break;
        }
    }

    if (!tid_locked) {
        printv("snp_tftp: no reply from %u.%u.%u.%u for %s\n",
               server_ip[0], server_ip[1], server_ip[2], server_ip[3], req_name);
        goto fail;
    }

    while (!done) {
        bool got_block = false;
        for (size_t attempt = 0; attempt < SNP_RETRY_COUNT && !got_block; attempt++) {
            const uint8_t *tftp = NULL;
            size_t tftp_len = 0;
            bool received = snp_recv_udp(
                snp, local_mac, local_ip, server_ip, local_port, &server_tid, true, 2,
                &tftp, &tftp_len
            );
            if (!received) {
                tftp_send_ack(
                    snp, local_mac, dst_mac, local_ip, server_ip, local_port, server_tid,
                    last_acked_block
                );
                continue;
            }

            uint16_t op = be16_read(&tftp[0]);
            if (op == TFTP_OP_ERROR) {
                goto fail;
            }
            if (op != TFTP_OP_DATA || tftp_len < 4) {
                continue;
            }

            uint16_t block = be16_read(&tftp[2]);
            size_t data_len = tftp_len - 4;
            if (block == expected_block) {
                if (data_len > blksize) {
                    goto fail;
                }
                bool appended = tftp_append(
                    &file_buf, &file_cap, &file_size, &tftp[4], data_len
                );
                if (!appended) {
                    goto fail;
                }
                last_acked_block = block;
                expected_block = (uint16_t)(expected_block + 1);
                tftp_send_ack(
                    snp, local_mac, dst_mac, local_ip, server_ip, local_port, server_tid, block
                );
                got_block = true;
                if (data_len < blksize) {
                    done = true;
                }
            } else if (block == last_acked_block) {
                tftp_send_ack(
                    snp, local_mac, dst_mac, local_ip, server_ip, local_port, server_tid,
                    last_acked_block
                );
            }
        }

        if (!got_block) {
            goto fail;
        }
    }

    if (file_size == 0) {
        if (file_buf != NULL) {
            pmm_free(file_buf, file_cap);
        }
        file_buf = ext_mem_alloc(0);
    } else {
        size_t used_pages = ALIGN_UP(file_size, (size_t)4096, goto fail);
        size_t cap_pages = ALIGN_UP(file_cap, (size_t)4096, goto fail);
        if (cap_pages > used_pages) {
            pmm_free(file_buf + used_pages, cap_pages - used_pages);
        }
    }

    handle = ext_mem_alloc(sizeof(struct file_handle));
    handle->efi_part_handle = part->efi_handle;
    handle->size = file_size;
    handle->is_memfile = true;
    handle->pxe = true;
    memcpy(handle->pxe_ip, server_ip, 4);
    handle->pxe_port = TFTP_PORT;

    size_t name_len = strlen(name);
    handle->path = ext_mem_alloc(1 + name_len + 1);
    handle->path[0] = '/';
    memcpy(&handle->path[1], name, name_len);
    handle->path_len = 1 + name_len + 1;
    handle->fd = file_buf;

    return handle;

fail:
    if (file_buf != NULL) {
        pmm_free(file_buf, file_cap);
    }
    return NULL;
}

#endif // defined(UEFI)
