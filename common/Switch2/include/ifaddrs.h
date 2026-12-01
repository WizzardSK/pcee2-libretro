// libounce has no interface list: none are found, and DEV9 networking stays off.
#pragma once
#include <errno.h>
#include <sys/socket.h>
#define PCSX2_NO_IFADDRS 1
struct ifaddrs
{
	struct ifaddrs* ifa_next;
	char* ifa_name;
	unsigned int ifa_flags;
	struct sockaddr* ifa_addr;
	struct sockaddr* ifa_netmask;
	union
	{
		struct sockaddr* ifu_broadaddr;
		struct sockaddr* ifu_dstaddr;
	} ifa_ifu;
	void* ifa_data;
};
static inline int getifaddrs(struct ifaddrs** list)
{
	*list = 0;
	errno = ENOSYS;
	return -1;
}
static inline void freeifaddrs(struct ifaddrs* list)
{
	(void)list;
}
