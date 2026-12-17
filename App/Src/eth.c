/**
 * @file    eth.c
 * @brief   Ethernet frame helpers: parsing and printing.
 */
#include "eth.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int eth_parse_u32(const char *s, uint32_t *v)
{
    if (s == NULL || *s == '\0' || *s == '-' || *s == '+') {
        return -1;
    }
    char *end = NULL;
    errno = 0;
    const unsigned long val = strtoul(s, &end, 0);
    if (end == s || *end != '\0' || errno == ERANGE) {
        return -1;
    }
    *v = (uint32_t)val;
    return 0;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static int is_sep(char c)
{
    return c == ':' || c == '-' || c == '.' || c == '_';
}

int eth_parse_hex(const char *s, uint8_t *out, size_t max)
{
    size_t n = 0U;

    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    while (*s != '\0') {
        if (is_sep(*s)) {
            s++;
            continue;
        }
        const int hi = hex_nibble(s[0]);
        if (hi < 0) {
            return -1;
        }
        /* A lone digit before a separator or the end is one byte: "a:b" = 0a 0b. */
        int lo = -1;
        if (s[1] != '\0' && !is_sep(s[1])) {
            lo = hex_nibble(s[1]);
            if (lo < 0) {
                return -1;
            }
        }
        if (n >= max) {
            return -1;
        }
        out[n++] = (lo < 0) ? (uint8_t)hi : (uint8_t)((hi << 4) | lo);
        s += (lo < 0) ? 1 : 2;
    }
    return (int)n;
}

int eth_parse_mac(const char *s, uint8_t mac[ETH_ALEN])
{
    if (strcmp(s, "bc") == 0 || strcmp(s, "broadcast") == 0) {
        memset(mac, 0xFF, ETH_ALEN);
        return 0;
    }
    uint8_t tmp[ETH_ALEN];
    if (eth_parse_hex(s, tmp, sizeof(tmp)) != (int)ETH_ALEN) {
        return -1;
    }
    memcpy(mac, tmp, ETH_ALEN);
    return 0;
}

void eth_format_mac(char *buf, const uint8_t mac[ETH_ALEN])
{
    (void)snprintf(buf, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
                   mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void eth_hexdump(const uint8_t *data, uint32_t len, uint32_t max)
{
    const uint32_t n = (max != 0U && len > max) ? max : len;
    char line[16U * 3U + 1U];

    for (uint32_t off = 0U; off < n; off += 16U) {
        uint32_t pos = 0U;
        for (uint32_t i = off; i < n && i < off + 16U; i++) {
            static const char hex[] = "0123456789abcdef";
            line[pos++] = hex[data[i] >> 4];
            line[pos++] = hex[data[i] & 0x0FU];
            line[pos++] = ' ';
        }
        line[pos] = '\0';
        printf("  %04" PRIx32 ": %s\n", off, line);
    }
    if (n < len) {
        printf("  ... %" PRIu32 " more bytes\n", len - n);
    }
}

void eth_print_summary(const char *tag, const uint8_t *frame, uint32_t len)
{
    if (len < ETH_HDR_LEN) {
        printf("%s %" PRIu32 " bytes (runt)\n", tag, len);
        return;
    }
    char dst[18];
    char src[18];
    eth_format_mac(dst, &frame[0]);
    eth_format_mac(src, &frame[6]);
    const unsigned type = ((unsigned)frame[12] << 8) | frame[13];
    printf("%s %4" PRIu32 " bytes  %s > %s  %s 0x%04x\n", tag, len, src, dst,
           (type <= 1500U) ? "len" : "type", type);
}
