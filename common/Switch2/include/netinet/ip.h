// libounce has no IP header definitions; what the ICMP session reads of one.
#pragma once
#include <stdint.h>
#include <netinet/in.h>
struct ip
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	unsigned int ip_hl : 4, ip_v : 4;
#else
	unsigned int ip_v : 4, ip_hl : 4;
#endif
	uint8_t ip_tos;
	uint16_t ip_len, ip_id, ip_off;
	uint8_t ip_ttl, ip_p;
	uint16_t ip_sum;
	struct in_addr ip_src, ip_dst;
};
