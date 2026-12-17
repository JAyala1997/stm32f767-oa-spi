/**
 * @file    eth.h
 * @brief   Ethernet frame helpers for the CLI: argument parsing (numbers, MAC
 *          addresses, hex byte strings) and frame printing.
 *
 * Frames are handled as oa_tc6 stores them: destination MAC, source MAC,
 * EtherType/length, payload. No preamble, no FCS (the MAC-PHY appends and
 * checks the FCS unless CONFIG0.TXFCSVE is set).
 */
#ifndef ETH_H
#define ETH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ETH_ALEN        6U
#define ETH_HDR_LEN     14U      /* dst + src + EtherType */
#define ETH_MIN_LEN     60U      /* minimum frame without FCS: shorter frames are zero-padded */
#define ETH_MAX_LEN     1514U    /* largest frame sent, without FCS (no VLAN tag) */

/** Parse a decimal, 0x-hex or 0-octal number into *v. 0 on success, -1 on error. */
int eth_parse_u32(const char *s, uint32_t *v);

/** Parse "aa:bb:cc:dd:ee:ff", "aa-bb-...", "aabbccddeeff" or "bc"/"broadcast". 0 on success. */
int eth_parse_mac(const char *s, uint8_t mac[ETH_ALEN]);

/**
 * Parse hex bytes: "deadbeef", "de:ad:be:ef", "de-ad", "de.ad", optional "0x"
 * prefix. Appends at most max bytes to out.
 * @return number of bytes written, or -1 on a malformed string / overflow.
 */
int eth_parse_hex(const char *s, uint8_t *out, size_t max);

/** Format a MAC address as "aa:bb:cc:dd:ee:ff" into buf (at least 18 bytes). */
void eth_format_mac(char *buf, const uint8_t mac[ETH_ALEN]);

/** Print len bytes as a hex dump (16 bytes per line), at most max bytes (0 = all). */
void eth_hexdump(const uint8_t *data, uint32_t len, uint32_t max);

/** Print one-line frame summary: "len dst > src type 0x....". */
void eth_print_summary(const char *tag, const uint8_t *frame, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* ETH_H */
