#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "address.h"
#include "socket.h"
#include "utils.h"

#define MDNS_GROUP "224.0.0.251"
#define MDNS_PORT 5353

#define MDNS_MAX_IF 8
#define MDNS_WAIT_MS 800
#define MDNS_RESEND_MS 250

typedef struct DnsHeader {
  uint16_t id;
  uint16_t flags;
  uint16_t qestions;
  uint16_t answer_rrs;
  uint16_t authority_rrs;
  uint16_t additional_rrs;
} DnsHeader;

static int mdns_add_hostname(const char* hostname, uint8_t* buf, int size) {
  const char *label, *dot;
  int len, offset;

  offset = 0;
  label = hostname;
  while (*label) {
    dot = strchr(label, '.');
    if (!dot) {
      dot = label + strlen(label);
    }
    len = dot - label;
    buf[offset++] = len;
    memcpy(buf + offset, label, len);
    offset += len;
    label = *dot ? dot + 1 : dot;
  }
  buf[offset++] = 0x00;
  return offset;
}

/* the end of a name: labels, or a compression pointer */
static int mdns_skip_name(const uint8_t* buf, int size, int pos) {
  int len;

  while (pos < size && (len = buf[pos]) != 0) {
    if ((len & 0xC0) == 0xC0) {
      return pos < size - 1 ? pos + 2 : -1;
    }
    pos += len + 1;
  }
  return pos < size ? pos + 1 : -1;
}

/* the name at pos is `hostname`: labels compared without case, pointers
 * followed (an answer's name may point at an earlier answer) */
static int mdns_name_is(const uint8_t* buf, int size, int pos, const char* hostname) {
  const char* h = hostname;
  int jumps = 0;

  for (;;) {
    if (pos >= size) {
      return 0;
    }
    if ((buf[pos] & 0xC0) == 0xC0) {
      if (pos + 1 >= size || ++jumps > 4) {
        return 0;
      }
      pos = ((buf[pos] & 0x3F) << 8) | buf[pos + 1];
      continue;
    }
    int len = buf[pos];
    if (len == 0) {
      return *h == 0;
    }
    const char* dot = strchr(h, '.');
    size_t hl = dot ? (size_t)(dot - h) : strlen(h);
    if (hl != (size_t)len || pos + 1 + len > size || strncasecmp((const char*)buf + pos + 1, h, len)) {
      return 0;
    }
    h = dot ? dot + 1 : h + hl;
    pos += 1 + len;
  }
}

static uint16_t mdns_u16(const uint8_t* p) {
  return (uint16_t)((p[0] << 8) | p[1]);
}

/* 0: an A record of `hostname` was copied into addr; 1: the name is known
 * without an IPv4 address (stop asking); -1: not an answer to our query */
static int mdns_parse_answer(const uint8_t* buf, int size, Address* addr, const char* hostname) {
  int offset, questions, answers, other = 0;

  if (size < (int)sizeof(DnsHeader)) {
    return -1;
  }

  const DnsHeader* header = (const DnsHeader*)buf;
  if (!(ntohs(header->flags) & 0x8000)) {
    return -1;
  }
  offset = sizeof(DnsHeader);

  questions = ntohs(header->qestions);
  for (int q = 0; q < questions; q++) {
    /* a legacy response echoes the questions: the first one must be ours */
    if (q == 0 && !mdns_name_is(buf, size, offset, hostname)) {
      return -1;
    }
    offset = mdns_skip_name(buf, size, offset);
    if (offset < 0 || size - offset < 4) {
      return -1;
    }
    offset += 4;
  }

  answers = ntohs(header->answer_rrs);
  for (int a = 0; a < answers && size - offset >= 12; a++) {
    int mine = mdns_name_is(buf, size, offset, hostname);
    offset = mdns_skip_name(buf, size, offset);
    if (offset < 0 || size - offset < 10) {
      return -1;
    }
    uint16_t type = mdns_u16(buf + offset), rdlen = mdns_u16(buf + offset + 8);
    if (mine) {
      if (type == 1 && rdlen == 4) {
        memcpy(&addr->sin.sin_addr, buf + offset + 10, 4);
        return 0;
      }
      other = 1;
    }
    offset += 10 + rdlen;
  }

  return other ? 1 : -1;
}

/* one question per packet: a responder that only reads the first question
 * would drop the rest. `type` 1 = A, 28 = AAAA (asked too, so a name that only
 * has an IPv6 address answers at once) */
static int mdns_build_query(const char* hostname, uint8_t type, uint8_t* buf, int size) {
  int offset = (int)sizeof(DnsHeader);

  memset(buf, 0, size);
  if (size < offset + (int)strlen(hostname) + 16) {
    return -1;
  }
  DnsHeader* dns_header = (DnsHeader*)buf;
  dns_header->qestions = 0x0100;
  offset += mdns_add_hostname(hostname, buf + offset, size - offset);
  buf[offset++] = 0;
  buf[offset++] = type;
  buf[offset++] = 0;
  buf[offset++] = 1; /* class IN */
  return offset;
}

static long long mdns_now_ms(void) {
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Join the group on every running IPv4 interface and list them by index:
 * INADDR_ANY makes the kernel pick by the multicast route, which these links
 * do not have, and the USB and hotspot links share one address here, so an
 * address does not name an interface. */
static int mdns_join_all(UdpSocket* udp_socket, Address* mcast_addr, unsigned int* ifs, int max) {
  struct ifaddrs* list = NULL;
  int n = 0;

  if (getifaddrs(&list) != 0) {
    return 0;
  }
  for (struct ifaddrs* it = list; it && n < max; it = it->ifa_next) {
    struct sockaddr_in* sin = (struct sockaddr_in*)it->ifa_addr;
    struct ip_mreqn mreq;
    unsigned int index = if_nametoindex(it->ifa_name);
    if (!sin || sin->sin_family != AF_INET || !index || (it->ifa_flags & IFF_LOOPBACK) || !(it->ifa_flags & IFF_UP)) {
      continue;
    }
    memset(&mreq, 0, sizeof(mreq));
    mreq.imr_multiaddr = mcast_addr->sin.sin_addr;
    mreq.imr_address = sin->sin_addr;
    mreq.imr_ifindex = (int)index;
    if (setsockopt(udp_socket->fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) == 0) {
      ifs[n++] = index;
    }
  }
  freeifaddrs(list);
  return n;
}

static void mdns_send_query(UdpSocket* udp_socket, Address* mcast_addr, const unsigned int* ifs, int nif, const char* hostname) {
  uint8_t buf_a[256], buf_aaaa[256];
  int size_a = mdns_build_query(hostname, 1, buf_a, sizeof(buf_a));
  int size_aaaa = mdns_build_query(hostname, 28, buf_aaaa, sizeof(buf_aaaa));

  for (int i = 0; i < nif; i++) {
    struct ip_mreqn mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.imr_ifindex = (int)ifs[i];
    setsockopt(udp_socket->fd, IPPROTO_IP, IP_MULTICAST_IF, &mreq, sizeof(mreq));
    udp_socket_sendto(udp_socket, mcast_addr, buf_a, size_a);
    udp_socket_sendto(udp_socket, mcast_addr, buf_aaaa, size_aaaa);
  }
}

/* A responder repeats a multicast answer at most once a second (RFC 6762,
 * section 6.1): a browser puts the same name on both components of a
 * candidate pair and several peers ask together, so answers are kept. */
#define MDNS_CACHE_N 16
#define MDNS_CACHE_MS 60000

static struct {
  char name[80];
  struct in_addr addr;
  long long expires;
} mdns_cache[MDNS_CACHE_N];
static int mdns_cache_n;
static pthread_mutex_t mdns_cache_lock = PTHREAD_MUTEX_INITIALIZER;

static int mdns_cache_get(const char* hostname, struct in_addr* out, long long now) {
  int hit = 0;

  pthread_mutex_lock(&mdns_cache_lock);
  for (int i = 0; i < mdns_cache_n; i++) {
    if (strcmp(mdns_cache[i].name, hostname)) {
      continue;
    }
    if (now < mdns_cache[i].expires) {
      *out = mdns_cache[i].addr;
      hit = 1;
    } else {
      mdns_cache[i] = mdns_cache[--mdns_cache_n];
    }
    break;
  }
  pthread_mutex_unlock(&mdns_cache_lock);
  return hit;
}

static void mdns_cache_put(const char* hostname, struct in_addr addr, long long now) {
  int i;

  if (strlen(hostname) >= sizeof(mdns_cache[0].name)) {
    return;
  }
  pthread_mutex_lock(&mdns_cache_lock);
  for (i = 0; i < mdns_cache_n && strcmp(mdns_cache[i].name, hostname); i++) {
    ;
  }
  if (i == mdns_cache_n) {
    if (mdns_cache_n < MDNS_CACHE_N) {
      i = mdns_cache_n++;
    } else {
      for (int k = 1; k < MDNS_CACHE_N; k++) { /* full: the one closest to expiring goes */
        if (mdns_cache[k].expires < mdns_cache[i].expires) {
          i = k;
        }
      }
    }
  }
  snprintf(mdns_cache[i].name, sizeof(mdns_cache[i].name), "%s", hostname);
  mdns_cache[i].addr = addr;
  mdns_cache[i].expires = now + MDNS_CACHE_MS;
  pthread_mutex_unlock(&mdns_cache_lock);
}

/* 1 resolved, 0 not resolved (the caller drops the candidate) */
int mdns_resolve_addr(const char* hostname, Address* addr) {
  Address mcast_addr = {0};
  UdpSocket udp_socket;
  unsigned int ifs[MDNS_MAX_IF];
  uint8_t buf[256];
  char addr_string[ADDRSTRLEN];
  struct timeval tv;
  fd_set rfds;
  long long deadline, next_send = 0;
  int nif, ret;

  if (mdns_cache_get(hostname, &addr->sin.sin_addr, mdns_now_ms())) {
    addr_set_family(addr, AF_INET);
    LOGD("%s -> from the cache", hostname);
    return 1;
  }
  if (udp_socket_open(&udp_socket, AF_INET, MDNS_PORT) < 0) {
    LOGE("Failed to create socket");
    return 0;
  }

  addr_from_string(MDNS_GROUP, &mcast_addr);
  addr_set_port(&mcast_addr, MDNS_PORT);
  nif = mdns_join_all(&udp_socket, &mcast_addr, ifs, MDNS_MAX_IF);
  if (nif == 0) {
    LOGW("no running IPv4 interface joins the mDNS group: %s stays unresolved", hostname);
    udp_socket_close(&udp_socket);
    return 0;
  }

  deadline = mdns_now_ms() + MDNS_WAIT_MS;
  for (;;) {
    long long now = mdns_now_ms();
    long long wait;

    if (now >= deadline) {
      break;
    }
    if (now >= next_send) {
      mdns_send_query(&udp_socket, &mcast_addr, ifs, nif, hostname);
      next_send = now + MDNS_RESEND_MS;
    }
    wait = (next_send < deadline ? next_send : deadline) - now;
    tv.tv_sec = wait / 1000;
    tv.tv_usec = (wait % 1000) * 1000;
    FD_ZERO(&rfds);
    FD_SET(udp_socket.fd, &rfds);
    ret = select(udp_socket.fd + 1, &rfds, NULL, NULL, &tv);
    if (ret < 0) {
      if (errno == EINTR) {
        continue;
      }
      LOGE("select error");
      break;
    }
    if (ret == 0) {
      continue;
    }
    ret = udp_socket_recvfrom(&udp_socket, NULL, buf, sizeof(buf));
    if (ret <= 0) {
      continue;
    }
    ret = mdns_parse_answer(buf, ret, addr, hostname);
    if (ret == 0) {
      addr_to_string(addr, addr_string, sizeof(addr_string));
      addr_set_family(addr, AF_INET);
      LOGI("Resolved %s -> %s", hostname, addr_string);
      mdns_cache_put(hostname, addr->sin.sin_addr, mdns_now_ms());
      udp_socket_close(&udp_socket);
      return 1;
    }
    if (ret == 1) {
      LOGD("%s has no IPv4 address", hostname);
      break;
    }
  }

  LOGW("Failed to resolve hostname %s", hostname);
  udp_socket_close(&udp_socket);
  return 0;
}
