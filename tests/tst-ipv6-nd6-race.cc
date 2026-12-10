/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Router Advertisement processing against the neighbor discovery timer.
//
// nd6_timer() runs once a second on the callout thread and removes expired
// default routers, prefixes and addresses, while nd6_ra_input() adds,
// updates and removes the same entries on the network receive path.  This
// test makes both sides busy at once: it sends a stream of Router
// Advertisements to ff02::1 on eth0 from a raw ICMPv6 socket with multicast
// loopback on, so each one comes back through icmp6_input() and
// nd6_ra_input() as if a router had sent it.  Every advertisement adds or
// withdraws the default router (lifetime 1 s or 0) and carries prefixes
// with the on-link and autonomous flags and a 2 s valid lifetime, so SLAAC
// forms addresses that the timer expires once the prefixes move on.  When the
// stream stops, every address formed from the test prefixes must expire.
//
// It needs a kernel built with IPv6 and an eth0 that accepts Router
// Advertisements (no static --ip); built without IPv6 it prints SKIP.  The first
// argument is the duration in seconds (default 60), the second the number of
// prefixes advertised at a time (default 8).

#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/icmp6.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>

// The test prefixes are 2001:db8:6:<n>::/64, n = 0 .. nprefixes - 1.
static const int nprefixes = 256;
static int prefixes_per_epoch = 8;
static const int prefixes_per_ra = 4;
static const unsigned ras_per_epoch = 2000;

static void set_test_prefix(struct in6_addr *a, int n)
{
    memset(a, 0, sizeof(*a));
    a->s6_addr[0] = 0x20;
    a->s6_addr[1] = 0x01;
    a->s6_addr[2] = 0x0d;
    a->s6_addr[3] = 0xb8;
    a->s6_addr[5] = 0x06;
    a->s6_addr[6] = (n >> 8) & 0xff;
    a->s6_addr[7] = n & 0xff;
}

static bool is_test_address(const struct in6_addr *a)
{
    static const unsigned char head[6] = {0x20, 0x01, 0x0d, 0xb8, 0x00, 0x06};
    return memcmp(a->s6_addr, head, sizeof(head)) == 0;
}

// Build Router Advertisement number seq into buf and return its length.
// Every eighth one withdraws the default router; the rest advertise it
// with a 1 s lifetime.  Each carries prefixes_per_ra prefixes with a
// valid lifetime of 2 s.  The prefixes move on every ras_per_epoch
// advertisements (about a second), so the prefixes of the previous
// epochs, and the addresses formed from them, expire in nd6_timer() while
// this epoch's are being added.
static size_t build_ra(unsigned char *buf, unsigned seq)
{
    struct nd_router_advert *ra = (struct nd_router_advert *)buf;
    memset(ra, 0, sizeof(*ra));
    ra->nd_ra_type = ND_ROUTER_ADVERT;
    ra->nd_ra_code = 0;
    ra->nd_ra_curhoplimit = 64;
    ra->nd_ra_router_lifetime = htons(seq % 8 == 7 ? 0 : 1);
    size_t len = sizeof(*ra);
    int base = (seq / ras_per_epoch) * prefixes_per_epoch;
    for (int i = 0; i < prefixes_per_ra; i++) {
        struct nd_opt_prefix_info *pi = (struct nd_opt_prefix_info *)(buf + len);
        memset(pi, 0, sizeof(*pi));
        pi->nd_opt_pi_type = ND_OPT_PREFIX_INFORMATION;
        pi->nd_opt_pi_len = 4;
        pi->nd_opt_pi_prefix_len = 64;
        pi->nd_opt_pi_flags_reserved = ND_OPT_PI_FLAG_ONLINK | ND_OPT_PI_FLAG_AUTO;
        pi->nd_opt_pi_valid_time = htonl(2);
        pi->nd_opt_pi_preferred_time = htonl(1);
        int n = base + (seq * prefixes_per_ra + i) % prefixes_per_epoch;
        set_test_prefix(&pi->nd_opt_pi_prefix, n % nprefixes);
        len += sizeof(*pi);
    }
    return len;
}

// Count the SLAAC addresses currently configured from the test prefixes:
// prefix n plus eth0's EUI-64 interface identifier binds only while the
// address exists (and has finished duplicate address detection).
static int count_test_addresses(const unsigned char *mac)
{
    int n = 0;
    for (int i = 0; i < nprefixes; i++) {
        struct sockaddr_in6 a;
        memset(&a, 0, sizeof(a));
        a.sin6_family = AF_INET6;
        set_test_prefix(&a.sin6_addr, i);
        a.sin6_addr.s6_addr[8] = mac[0] ^ 0x02;
        a.sin6_addr.s6_addr[9] = mac[1];
        a.sin6_addr.s6_addr[10] = mac[2];
        a.sin6_addr.s6_addr[11] = 0xff;
        a.sin6_addr.s6_addr[12] = 0xfe;
        a.sin6_addr.s6_addr[13] = mac[3];
        a.sin6_addr.s6_addr[14] = mac[4];
        a.sin6_addr.s6_addr[15] = mac[5];
        int s = socket(AF_INET6, SOCK_DGRAM, 0);
        if (s < 0) {
            return -1;
        }
        if (bind(s, (struct sockaddr *)&a, sizeof(a)) == 0) {
            n++;
        }
        close(s);
    }
    return n;
}

static double now()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 60;
    if (argc > 2) {
        prefixes_per_epoch = atoi(argv[2]);
    }
    printf("Running nd6 race test for %d s\n", seconds);

    int s = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
    if (s < 0 && errno == EAFNOSUPPORT) {
        printf("SKIP: the kernel is built without IPv6\n");
        return 0;
    }
    if (s < 0) {
        printf("FAIL: socket(AF_INET6, SOCK_RAW): %s\n", strerror(errno));
        return 1;
    }
    unsigned ifindex = if_nametoindex("eth0");
    if (ifindex == 0) {
        printf("SKIP: no eth0\n");
        close(s);
        return 0;
    }

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "eth0", IFNAMSIZ - 1);
    if (ioctl(s, SIOCGIFHWADDR, &ifr) != 0) {
        printf("FAIL: SIOCGIFHWADDR: %s\n", strerror(errno));
        return 1;
    }
    unsigned char mac[6];
    memcpy(mac, ifr.ifr_hwaddr.sa_data, sizeof(mac));

    // An RA must arrive with hop limit 255 from a link-local source; the
    // kernel picks eth0's link-local address as the source.
    int hops = 255;
    int loop = 1;
    if (setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_IF, &ifindex, sizeof(ifindex)) != 0 ||
        setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof(hops)) != 0 ||
        setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &loop, sizeof(loop)) != 0) {
        printf("FAIL: setsockopt: %s\n", strerror(errno));
        return 1;
    }
    struct sockaddr_in6 dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin6_family = AF_INET6;
    dst.sin6_scope_id = ifindex;
    inet_pton(AF_INET6, "ff02::1", &dst.sin6_addr);

    // Send the stream.  Each advertisement is processed on the network
    // receive path while nd6_timer() expires what the earlier ones added.
    unsigned char buf[sizeof(struct nd_router_advert) +
                      prefixes_per_ra * sizeof(struct nd_opt_prefix_info)];
    unsigned sent = 0;
    int most = 0;
    double start = now(), next_count = start;
    while (now() - start < seconds) {
        size_t len = build_ra(buf, sent);
        if (sendto(s, buf, len, 0, (struct sockaddr *)&dst, sizeof(dst)) != (ssize_t)len) {
            printf("FAIL: sendto: %s\n", strerror(errno));
            return 1;
        }
        sent++;
        usleep(sent % 2 ? 100 : 900);
        if (now() >= next_count) {
            int n = count_test_addresses(mac);
            if (n > most) {
                most = n;
            }
            next_count += 1;
        }
    }
    printf("  sent %u Router Advertisements, up to %d SLAAC addresses at once\n", sent, most);

    // Withdraw the router, then let the timer expire every test address.
    build_ra(buf, 7);
    sendto(s, buf, sizeof(struct nd_router_advert), 0, (struct sockaddr *)&dst, sizeof(dst));
    close(s);
    int left = -1;
    for (int i = 0; i < 10; i++) {
        sleep(1);
        left = count_test_addresses(mac);
        if (left == 0) {
            break;
        }
    }
    if (most == 0) {
        printf("FAIL: no SLAAC address was formed from the test prefixes\n");
        return 1;
    }
    if (left != 0) {
        printf("FAIL: %d addresses from the test prefixes did not expire\n", left);
        return 1;
    }
    printf("nd6 race test PASSED\n");
    return 0;
}
